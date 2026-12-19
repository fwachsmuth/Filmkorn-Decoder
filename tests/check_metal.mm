// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include "render.hpp"
#include "vector_types.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>
#include <stdexcept>
// Forward real work to Metal and inject a terminal error only when the
// originating action reads the status of the selected command buffer.
@interface FilmkornTestCommand : NSProxy {
@public
    id<MTLCommandBuffer> underlying;
    NSString* failureLabel;
}
@end
@implementation FilmkornTestCommand
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
    return [(id)underlying methodSignatureForSelector:selector];
}
- (void)forwardInvocation:(NSInvocation*)invocation { [invocation invokeWithTarget:underlying]; }
- (MTLCommandBufferStatus)status {
    return [underlying.label isEqualToString:failureLabel] ? MTLCommandBufferStatusError : underlying.status;
}
- (NSError*)error {
    return [NSError errorWithDomain:@"FilmkornTest" code:1
                            userInfo:@{NSLocalizedDescriptionKey:failureLabel ?: @"unexpected test error"}];
}
@end
@interface FilmkornTestQueue : NSProxy {
@public
    id<MTLCommandQueue> underlying;
    NSString* failureLabel;
}
@end
@implementation FilmkornTestQueue
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
    return [(id)underlying methodSignatureForSelector:selector];
}
- (void)forwardInvocation:(NSInvocation*)invocation { [invocation invokeWithTarget:underlying]; }
- (id)commandBuffer {
    FilmkornTestCommand* cmd=[FilmkornTestCommand alloc];
    cmd->underlying=[underlying commandBuffer];
    cmd->failureLabel=failureLabel;
    return cmd;
}
@end

using namespace cineprint;
using namespace filmkorn_test;
namespace {
#include "core_vectors.hpp"
void check(bool ok, const char* why) {
    if (!ok)
        throw std::runtime_error(why);
}
RGB rgb(const Triple& t) {
    return {float(t[0]), float(t[1]), float(t[2])};
}
const ReconstructionSettings native{
    "native", {"scanner", "basis", "units", "gain"}, BlackLevel::RemovedUpstream};
const auto keep = [] { return false; };
double maxFraction = 0;
void compare(float a, double b) {
    double f = std::abs(a - b) / (1e-6 + 1e-5 * std::abs(b));
    check(f <= 1, "GPU output outside independent tolerance");
    maxFraction = std::max(maxFraction, f);
}
struct Frame {
    int w, h, pitch;
    id<MTLBuffer> data;
    Frame(id<MTLDevice> d, int width, int height, int padding = 0)
        : w(width), h(height), pitch(w + padding),
          data([d newBufferWithLength:size_t(pitch) * h * 16 options:MTLResourceStorageModeShared]) {
        check(data != nil, "frame allocation failed");
    }
    metal::Image view() {
        return {(__bridge void*)data, {0, 0, w, h}, pitch * 16};
    }
    Pixel& pixel(int x, int y) {
        return static_cast<Pixel*>(data.contents)[size_t(y) * pitch + x];
    }
};
void drain(id<MTLCommandQueue> q) {
    auto cb = [q commandBuffer];
    [cb commit];
    [cb waitUntilCompleted];
    check(cb.status == MTLCommandBufferStatusCompleted, "GPU queue failed");
}
struct Trial {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [device newCommandQueue];
    void* queue = (__bridge void*)q;
    metal::Renderer renderer;
    Frame source, dest;
    Geometry g;
    Rectangle full;
    Trial(int w, int h) : source(device, w, h, 1), dest(device, w, h, 2), g{0, 0, w, h}, full{0, 0, w, h} {}
    void negative(RGB base, FilmCurve model, std::array<ChannelCurve, 3> curves,
                  std::optional<RGB> weights = {}, std::optional<Rectangle> window = {},
                  std::optional<Rectangle> picture = {}, bool waitForOutput = true) {
        ScannerSignalReconstruction recon(native);
        auto anchor = recon.reconstruct({base, 1}, "native");
        auto inverse = weights ? NegativeConversion(anchor, model, curves[0], *weights)
                               : NegativeConversion(anchor, model, curves);
        renderer.negative(
            queue, source.view(), dest.view(), window.value_or(full), g, picture.value_or(full), native, base,
            model, curves, weights,
            [&](Pixel p, int, int) { return inverse.invert(recon.reconstruct(p, "native")); }, keep);
        if (waitForOutput)
            drain(q);
    }
};
std::array<ChannelCurve, 3> color(float gamma = 1, float scale = 1) {
    ChannelCurve c{gamma, scale, 0};
    return {c, c, c};
}
void vectors() {
    Trial t(1, 1);
    for (auto v : negativeVectors) {
        auto c = color();
        for (int i = 0; i < 3; ++i)
            c[i] = {float(v.gamma[i]), float(v.scale[i]), 0};
        t.source.pixel(0, 0) = {rgb(v.signal), -0.f};
        t.negative(rgb(v.base), v.model, c);
        auto out = t.dest.pixel(0, 0);
        check(std::signbit(out.alpha), "alpha sign lost");
        for (int i = 0; i < 3; ++i)
            compare(out.rgb[i], v.quantizedExpected[i]);
    }
    for (const auto& sweep : toeSweeps) {
        int n = int(sweep.vectors.size());
        Trial line(n, 1);
        for (int i = 0; i < n; ++i)
            line.source.pixel(i, 0).rgb.fill(float(sweep.vectors[i].signal));
        RGB base;
        base.fill(float(sweep.base));
        line.negative(base, FilmCurve::CalibratedToe, color(float(sweep.gamma), .25f));
        for (int i = 0; i < n; ++i)
            check(line.dest.pixel(i, 0).rgb[0] == float(sweep.vectors[i].expected), "decimal toe sweep");
    }
    for (auto v : monoFixtures)
        for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
            t.source.pixel(0, 0) = {rgb(v.signal), 1};
            t.negative({1, 1, 1}, model, color(float(v.gamma)), rgb(v.weights));
            float e = float(model == FilmCurve::StraightLine ? v.straight : v.toe);
            check(t.dest.pixel(0, 0).rgb == RGB{e, e, e}, "decimal weighted cancellation");
        }
    const float max = std::numeric_limits<float>::max();
    for (bool mono : {false, true}) {
        auto weights = mono ? std::optional<RGB>({7, 0, 0}) : std::nullopt;
        t.source.pixel(0, 0) = {{1, 1, 1}, 1};
        t.negative({9, 1, 1}, FilmCurve::CalibratedToe, color(2, max / 2), weights);
        check(t.dest.pixel(0, 0).rgb[0] == max, "exact maximum rejected");
        bool overflow = false;
        try {
            t.negative({9, 1, 1}, FilmCurve::CalibratedToe, color(2, std::nextafter(max / 2, max)), weights);
        } catch (const std::overflow_error&) {
            overflow = true;
        }
        check(overflow, "overflow rounded down to maximum");
    }
}
FlatProfile profile(Geometry g, const ReconstructionSettings& settings,
                    const std::function<Pixel(int, int)>& read) {
    FlatProfileConfig config{"test", "fixture", "unclipped", g, {0, 0, g.width, g.height}, settings};
    auto map = FlatField::calibrateDecoded(read, g, config.region, settings, {}, true);
    return parseFlatProfile(makeFlatProfile(config, map));
}
void flatTests() {
    Trial t(11, 9);
    auto p =
        profile(t.g, native, [](int x, int y) { return Pixel{rgb(asymmetricReference[y * 11 + x]), 1}; });
    for (int y = 0; y < 9; ++y)
        for (int x = 0; x < 11; ++x)
            t.source.pixel(x, y) = {{1, 1, 1}, .75f};
    t.renderer.flat(t.queue, t.source.view(), t.dest.view(), t.full, t.g, p, p.flat, FlatMode::FullRGB, keep);
    for (int y = 0; y < 9; ++y)
        for (int x = 0; x < 11; ++x) {
            auto out = t.dest.pixel(x, y);
            for (int c = 0; c < 3; ++c)
                compare(out.rgb[c], asymmetricGains[(8 - y) * 11 + x][c]);
            check(out.alpha == .75f, "flat alpha");
        }
    // Change the immutable map on the same renderer and use a proportional
    // raster with the original normalized grid. Keep padding and alpha intact.
    auto replacement = profile({0, 0, 22, 18}, native, [](int x, int y) {
        return Pixel{{.4f + .002f * x, .5f + .003f * y, .6f + .001f * (x + y)}, 1};
    });
    auto scaled = FlatField::fromGainGrid(t.g, native.scannerDomain, {}, replacement.flat.diagnostics(),
                                          replacement.flat.gainGrid());
    for (auto mode : {FlatMode::FullRGB, FlatMode::BrightnessOnly, FlatMode::Bypass}) {
        t.renderer.flat(t.queue, t.source.view(), t.dest.view(), t.full, t.g, replacement, scaled, mode,
                        keep);
        drain(t.q);
        for (int y = 0; y < 9; ++y)
            for (int x = 0; x < 11; ++x) {
                auto sample = replacement.reconstruction.reconstruct(t.source.pixel(x, y), "native");
                auto expected = scaled.apply(sample, t.g, x, 8 - y, mode).pixel();
                for (int c = 0; c < 3; ++c)
                    compare(t.dest.pixel(x, y).rgb[c], expected.rgb[c]);
            }
    }

    auto settings = native;
    for (auto v : matrixFixtures) {
        settings.blackLevel = BlackLevel::SubtractDecodedOffset;
        settings.decodedBlack = rgb(v.black);
        settings.inverse = Matrix3{{rgb(v.row), {0, 1, 0}, {0, 0, 1}}};
        // Calibration is prepared independently. Spatial bypass only needs the
        // validated reconstruction. Use the same scanner domain for the map.
        FlatProfile custom = p;
        custom.config.reconstruction = settings;
        custom.reconstruction = ScannerSignalReconstruction(settings);
        for (int y = 0; y < 9; ++y)
            for (int x = 0; x < 11; ++x)
                t.source.pixel(x, y) = {rgb(v.signal), -.5f};
        t.renderer.flat(t.queue, t.source.view(), t.dest.view(), t.full, t.g, custom, p.flat,
                        FlatMode::Bypass, keep);
        drain(t.q);
        check(t.dest.pixel(5, 2).rgb[0] == float(v.red), "exact matrix reconstruction");
    }
}
void roundedFlatChain(const FlatProfile& p, Geometry g, const FlatField& map,
                      int x, int y, float reportedRed) {
    Trial t(g.width,g.height);
    const int row = g.height-1-y;
    Pixel raw{{.07f,.13f,.19f},1};
    for (int j=0;j<g.height;++j)
        for (int i=0;i<g.width;++i)
            t.source.pixel(i,j)=raw;
    auto reference = [&](Pixel v,int i,int top,FlatMode mode) {
        auto s=p.reconstruction.reconstruct(v,p.config.reconstruction.decodedSource);
        return map.apply(s,g,i,top,mode).pixel();
    };
    for (auto mode : {FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
        for (auto red : {std::nextafter(raw.rgb[0],0.f),raw.rgb[0],std::nextafter(raw.rgb[0],1.f)}) {
            t.source.pixel(x,row)=raw;
            t.source.pixel(x,row).rgb[0]=red;
            const auto expected=reference(t.source.pixel(x,row),x,y,mode).rgb;
            if (mode==FlatMode::FullRGB && red==raw.rgb[0] && reportedRed!=0)
                check(expected[0]==reportedRed,"review fixture CPU output drifted");
            t.renderer.flat(t.queue,t.source.view(),t.dest.view(),t.full,g,p,map,mode,keep);
            check(t.dest.pixel(x,row).rgb==expected,"flat rounding at transmission boundary");
            // Compare the entire synthetic raster. Cover all grid phases and edges.
            if (g.width<=509 && red==raw.rgb[0])
                for (int j=0;j<g.height;++j)
                    for (int i=0;i<g.width;++i)
                        check(t.dest.pixel(i,j).rgb==reference(t.source.pixel(i,j),i,g.height-1-j,mode).rgb,
                              "flat spatial rounding");
            RGB base{2*expected[0],expected[1],expected[2]};
            auto curves=color(.6f,.125f);
            ScannerSignalReconstruction recon(native);
            // Invalid pixel is outside the requested window. Only the single
            // picture pixel participates in inversion, including for tiled output.
            Rectangle window{0,0,1,1}, picture{x,y,x+1,y+1};
            for (float floor : {std::nextafter(.5f,0.f),.5f,std::nextafter(.5f,1.f)}) {
                for (auto& curve:curves) curve.minimumTransmission=floor;
                NegativeConversion inverse(recon.reconstruct({base,1},"native"),FilmCurve::CalibratedToe,curves);
                auto ref=[&](Pixel v,int,int) {return inverse.invert(recon.reconstruct(v,"native"));};
                bool failed=false;
                try {
                    t.renderer.negative(t.queue,t.dest.view(),t.source.view(),window,g,picture,native,base,
                                        FilmCurve::CalibratedToe,curves,{},ref,keep);
                } catch (const std::domain_error&) {failed=true;}
                check(failed==(floor>.5f),"partition-dependent transmission floor");
            }
            t.source.pixel(0,0)=raw;
        }
    }
}
void playbackHandoff() {
    // Measured frame 794 at (3444,455). A host can quantize the positive
    // Flat result between actions, even when it exposes RGBA float buffers.
    Trial t(1,1);
    RGB base{.0609921366f,.151960254f,.0748460144f};
    auto c=color(.6f,float(std::exp2(-3.5)));
    for (float blue : {3.43022037e-8f,2.77528827e-8f,0.f}) {
        t.source.pixel(0,0)={{.00175650977f,.00259278808f,blue},1};
        bool rejected=false;
        try { t.negative(base,FilmCurve::CalibratedToe,c); }
        catch (const std::domain_error&) {rejected=true;}
        check(rejected==(blue==0),"measured playback input validity");
        if (!rejected) {
            double expected=c[2].scale*std::expm1(std::log(double(base[2])/blue)/c[2].gamma);
            compare(t.dest.pixel(0,0).rgb[2],expected);
        }
    }
}
void chainTests() {
    Geometry g{0,0,509,383};
    auto p=profile(g,native,[](int x,int y) {
        return Pixel{{.4f+.002f*x,.5f+.003f*y,.6f+.001f*(x+y)},1};
    });
    roundedFlatChain(p,g,p.flat,172,127,0x1.5debc4p-4f);
    Geometry larger{0,0,g.width*2,g.height*2};
    auto source=profile(larger,native,[](int x,int y) {
        return Pixel{{.75f+.0002f*x,.875f+.0003f*y,.625f+.0001f*(x+y)},1};
    });
    auto scaled=FlatField::fromGainGrid(g,native.scannerDomain,{},source.flat.diagnostics(),source.flat.gainGrid());
    roundedFlatChain(source,g,scaled,172,127,0);
    // Private reviewed profile stays outside source control. The synthetic
    // case above is unconditional and uses the same public action boundary.
    if (const char* path=std::getenv("FILMKORN_TEST_REVIEW_PROFILE")) {
        auto actual=loadFlatProfile(path,"81cf4730375ca7907b2ca740749c3426a6c910e7e2eba8d212bc55da55088589");
        check(actual.config.geometry==Geometry{0,0,4056,3040},"private review geometry");
        roundedFlatChain(actual,actual.config.geometry,actual.flat,1353,1013,0x1.1f4146p-4f);
    }
}

void photographicParity() {
    Trial t(509, 97);
    // Reproducible, nonuniform signals around the base, including mixed
    // density signs, gamma extremes and both sides of the short toe interval.
    uint32_t rng = 41;
    auto random = [&] {
        rng = rng * 1664525u + 1013904223u;
        return float(rng >> 8) * 0x1p-24f;
    };
    RGB base{.125f, .25f, .0625f};
    for (int y = 0; y < t.g.height; ++y)
        for (int x = 0; x < t.g.width; ++x) {
            Pixel p{};
            for (int c = 0; c < 3; ++c)
                p.rgb[c] = base[c] * std::exp2((random() - .5f) * (x % 3 == 0 ? .08f : 5.f));
            t.source.pixel(x, y) = p;
        }
    ScannerSignalReconstruction recon(native);
    auto anchor = recon.reconstruct({base, 1}, "native");
    for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe})
        for (bool mono : {false, true}) {
            for (auto gamma : {.25f, .6f, 8.f}) {
                auto c = color(gamma, 4.f);
                RGB weights{.23f, .69f, .08f};
                auto inverse = mono ? NegativeConversion(anchor, model, c[0], weights)
                                    : NegativeConversion(anchor, model, c);
                t.negative(base, model, c, mono ? std::optional<RGB>(weights) : std::nullopt);
                for (int y = 0; y < t.g.height; ++y)
                    for (int x = 0; x < t.g.width; ++x) {
                        auto p = t.source.pixel(x, y);
                        auto expected = inverse.invert(recon.reconstruct(p, "native"));
                        for (int j = 0; j < 3; ++j) {
                            compare(t.dest.pixel(x, y).rgb[j], expected.rgb[j]);
                            check(std::signbit(t.dest.pixel(x, y).rgb[j]) == std::signbit(expected.rgb[j]),
                                  "lost inverse sign");
                        }
                    }
            }
        }
}
void boundaries() {
    Trial t(1, 1);
    auto tiny = std::numeric_limits<float>::denorm_min();
    t.source.pixel(0, 0) = {{1, 2, 4}, -0.f};
    t.negative({1, 1, 1}, FilmCurve::StraightLine, color(1, tiny));
    check(t.dest.pixel(0, 0).rgb == RGB{tiny, 0, 0}, "gradual underflow");
    t.source.pixel(0, 0) = {{std::nextafter(1.f, 2.f), 1, 1}, 1};
    t.negative({1, 1, 1}, FilmCurve::CalibratedToe, color(1, tiny));
    check(t.dest.pixel(0, 0).rgb[0] == 0 && std::signbit(t.dest.pixel(0, 0).rgb[0]), "signed toe underflow");
    auto c = color();
    c[0].minimumTransmission = .3f;
    float base = .7f;
    double boundary = double(base) * c[0].minimumTransmission;
    float first = float(boundary);
    if (first < boundary)
        first = std::nextafter(first, INFINITY);
    t.source.pixel(0, 0) = {{first, 1, 1}, 1};
    t.negative({base, 1, 1}, FilmCurve::StraightLine, c);
    t.source.pixel(0, 0).rgb[0] = std::nextafter(first, 0.f);
    bool rejected = false;
    try {
        t.negative({base, 1, 1}, FilmCurve::StraightLine, c);
    } catch (const std::domain_error&) {
        rejected = true;
    }
    check(rejected, "transmission floor");
}

void windows() {
    Trial t(300, 80);
    for (int y = 0; y < 80; ++y)
        for (int x = 0; x < 300; ++x) {
            t.source.pixel(x, y) = {{.5f, .5f, .5f}, .375f};
            t.dest.pixel(x, y) = {{9, 9, 9}, 9};
        }
    auto w = Rectangle{2, 3, 200, 50};
    // More exceptions than the compact list can hold. The original operands
    // are still available in every replay and outside-window writes stay masked.
    t.negative({1, 1, 1}, FilmCurve::StraightLine, color(9), {}, w);
    check(t.dest.pixel(0, 0).alpha == 9 && t.dest.pixel(3, 4).alpha == .375f,
          "window guards or repair alpha");
    // Reuse a healthy replacement queue after a completed repair.
    auto next = [t.device newCommandQueue];
    t.negative({1, 1, 1}, FilmCurve::StraightLine, color(9), {}, w, {}, false);
    t.q = next;
    t.queue = (__bridge void*)next;
    t.negative({1, 1, 1}, FilmCurve::StraightLine, color(9), {}, w);
    t.source.pixel(299, 79).rgb[1] = NAN;
    bool failed = false;
    try {
        t.negative({1, 1, 1}, FilmCurve::StraightLine, color(), {}, w);
    } catch (const std::domain_error&) {
        failed = true;
    }
    check(failed, "last invalid pixel escaped first window");
    {
        metal::Renderer shortLived;
        shortLived.warning(t.queue, t.dest.view(), w, keep);
    }
    drain(t.q);
    for (int y = w.top; y < w.bottom; ++y)
        for (int x = w.left; x < w.right; ++x) {
            float v = ((x + y) * 12 / 300) % 2 == 0;
            check(t.dest.pixel(x, y).rgb == RGB{v, 0, v} && t.dest.pixel(x, y).alpha == 1, "warning stripe");
        }
    check(!t.renderer.copy(t.queue, t.source.view(), t.dest.view(), w, [] { return true; }),
          "cancelled copy");
}
void completionTests() {
    Trial t(7,3);
    for (int y=0;y<3;++y)
        for (int x=0;x<7;++x) t.source.pixel(x,y)={{.5f,.5f,.5f},.375f};
    FilmkornTestQueue* proxy=[FilmkornTestQueue alloc];
    proxy->underlying=t.q;
    auto injected=(__bridge void*)proxy;
    auto replacement=[t.device newCommandQueue];
    for (NSString* label in @[@"Filmkorn render",@"Filmkorn reference repairs",@"Filmkorn copy",@"Filmkorn diagnostic"]) {
        for (bool changeQueue : {false,true}) {
            t.queue=injected;
            proxy->failureLabel=label;
            bool failed=false;
            try {
                if ([label isEqualToString:@"Filmkorn copy"])
                    t.renderer.copy(t.queue,t.source.view(),t.dest.view(),t.full,keep);
                else if ([label isEqualToString:@"Filmkorn diagnostic"])
                    t.renderer.warning(t.queue,t.dest.view(),t.full,keep);
                else
                    t.negative({1,1,1},FilmCurve::StraightLine,color(9),{}, {}, {},false);
            } catch (const std::runtime_error& e) {failed=e.what()==std::string(label.UTF8String);}
            check(failed,"originating action ignored its command failure");
            proxy->failureLabel=nil;
            t.queue=changeQueue ? (__bridge void*)replacement : injected;
            t.negative({1,1,1},FilmCurve::StraightLine,color(),{}, {}, {},false);
            check(t.dest.pixel(0,0).rgb[0]==2 && t.dest.pixel(0,0).alpha==.375f,"stale error after retry");
        }
    }
    // Place a real queue dependency between processing and the last repair.
    // Success must imply that the repair itself finished, even without a fence
    // in the caller. The signalling worker owns no host images or OFX suites.
    auto event=[t.device newSharedEvent];
    std::future<void> signal;
    bool scheduled=false;
    t.queue=(__bridge void*)t.q;
    check(t.renderer.negative(t.queue,t.source.view(),t.dest.view(),t.full,t.g,t.full,native,
        {1,1,1},FilmCurve::StraightLine,color(9),{},[&](Pixel p,int,int) {
            if (!scheduled) {
                auto barrier=[t.q commandBuffer];
                [barrier encodeWaitForEvent:event value:1];
                [barrier commit];
                scheduled=true;
                signal=std::async(std::launch::async,[event] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    event.signaledValue=1;
                });
            }
            return Pixel{{3,4,5},p.alpha};
        },keep),"gated repair failed");
    check(event.signaledValue==1,"action returned before its gated repair");
    signal.get();
    check(t.dest.pixel(0,0).rgb==RGB{3,4,5},"gated repair not visible on return");
    // Cancel after the process pass and after reference work respectively.
    // The following healthy action must see no outstanding readers or errors.
    for (bool cancelAfterReference : {false,true}) {
        int polls=0, repairs=0;
        bool done=t.renderer.negative(t.queue,t.source.view(),t.dest.view(),t.full,t.g,t.full,native,
            {1,1,1},FilmCurve::StraightLine,color(9),{},
            [&](Pixel p,int,int){++repairs;return p;},
            [&]{++polls;return cancelAfterReference ? repairs>0 : polls>=3;});
        check(!done && (cancelAfterReference ? repairs==21 : repairs==0),"mid-action cancellation");
        t.negative({1,1,1},FilmCurve::StraightLine,color(),{}, {}, {},false);
    }
    {
        metal::Renderer temporary;
        proxy->failureLabel=@"Filmkorn diagnostic";
        bool failed=false;
        try { temporary.warning(injected,t.dest.view(),t.full,keep); }
        catch (const std::runtime_error&) {failed=true;}
        check(failed,"destroyed renderer missed diagnostic failure");
    }
    proxy->failureLabel=nil;
    t.renderer.warning(injected,t.dest.view(),t.full,keep);
    check(t.dest.pixel(0,0).rgb==RGB{1,0,1},"successful diagnostic not visible on return");
}

void combinedCompletion() {
    Trial t(509,383);
    DecoderSettings s;
    s.input=DecoderInput{t.g,native,Acquisition::Other,"synthetic"};
    s.picture=t.full; s.negative=true; s.policy=InversionPolicy::Strict;
    s.color=color(9); // Outside the ordinary shader lane, forcing CPU repairs.
    auto state=DecoderState{}.configure(s).supplyBase({1,1,1},"known reference");
    auto host=PreviewRequest::native(t.g);
    DecoderPlan plan(state,host);
    for (int y=0;y<t.g.height;++y) for (int x=0;x<t.g.width;++x)
        t.source.pixel(x,y)={{.5f,.5f,.5f},.375f};
    const Rectangle partial{1,1,18,4};
    const auto run=[&](void* q,const metal::Abort& abort) {
        return t.renderer.combined(q,t.source.view(),t.dest.view(),partial,host,plan,abort);
    };
    FilmkornTestQueue* proxy=[FilmkornTestQueue alloc];
    proxy->underlying=t.q;
    for (NSString* label in @[@"Filmkorn render",@"Filmkorn reference repairs",@"Filmkorn copy"]) {
        proxy->failureLabel=label;
        bool failed=false;
        try { run((__bridge void*)proxy,keep); }
        catch (const std::runtime_error& e) { failed=e.what()==std::string(label.UTF8String); }
        check(failed,"combined action missed terminal command failure");
    }
    t.dest.pixel(1,1)={{-9,-9,-9},-9};
    int polls=0;
    check(!run(t.queue,[&]{return ++polls==4;}),"combined action failed to abort");
    check(t.dest.pixel(1,1).alpha==-9,"combined abort published provisional pixels");
    t.source.pixel(508,382).rgb[0]=0;
    bool rejected=false;
    try { run(t.queue,keep); } catch (const std::domain_error&) { rejected=true; }
    check(rejected && t.dest.pixel(1,1).alpha==-9,"invalid pixel outside combined output window");
    t.source.pixel(508,382).rgb[0]=.5f;
    check(run(t.queue,keep),"combined retry failed");
    auto want=plan.pixel(t.source.pixel(1,1),1,381);
    check(t.dest.pixel(1,1).rgb==want.rgb && t.dest.pixel(1,1).alpha==want.alpha,"combined repair visibility");
}

void partitionsAndPreview() {
    Trial t(13, 7);
    auto a = t.source.view(), b = t.dest.view();
    a.bounds = b.bounds = {-4, 20, 9, 27};
    for (int y = 0; y < 7; ++y) {
        for (int x = 0; x < 13; ++x)
            t.source.pixel(x, y) = {{.5f, .25f, .125f}, -0.f};
        for (int x = 0; x < t.dest.pitch; ++x)
            t.dest.pixel(x, y) = {{-3, -3, -3}, -3};
    }
    check(t.renderer.copy(t.queue, a, b, {-2, 21, 7, 26}, keep), "offset preview");
    drain(t.q);
    for (int y = 0; y < 7; ++y)
        for (int x = 0; x < t.dest.pitch; ++x) {
            const bool inside = x >= 2 && x < 11 && y >= 1 && y < 6;
            auto pixel = t.dest.pixel(x, y);
            if (inside)
                check(std::memcmp(&pixel, &t.source.pixel(x, y), sizeof pixel) == 0, "preview bit copy");
            else
                check(pixel.alpha == -3, "preview wrote outside window or into padding");
        }
    Rectangle parts[] = {{0, 0, 13, 3}, {0, 3, 13, 7}};
    for (bool invalid : {false, true}) {
        if (invalid)
            t.source.pixel(12, 6).rgb[0] = NAN;
        for (int order = 0; order < 2; ++order) {
            for (int j = 0; j < 2; ++j) {
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < 13; ++x)
                        t.dest.pixel(x, y).alpha = -3;
                auto w = parts[j ^ order];
                bool rejected = false;
                try {
                    t.negative({1, 1, 1}, FilmCurve::StraightLine, color(), {}, w);
                } catch (const std::domain_error&) {
                    rejected = true;
                    t.renderer.warning(t.queue, t.dest.view(), w, keep);
                    drain(t.q);
                }
                check(rejected == invalid, "window-dependent frame validity");
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < t.dest.pitch; ++x) {
                        auto pixel = t.dest.pixel(x, y);
                        if (x >= 13 || y < w.top || y >= w.bottom) {
                            check(pixel.alpha == -3, "partition wrote outside its window");
                        } else if (invalid) {
                            float on = ((x + y) * 12 / 13) % 2 == 0;
                            check(pixel.rgb == RGB{on, 0, on} && pixel.alpha == 1, "partition warning");
                        } else {
                            for (int c = 0; c < 3; ++c)
                                compare(pixel.rgb[c], float(2 << c));
                            check(pixel.alpha == 0 && std::signbit(pixel.alpha), "partition alpha");
                        }
                    }
            }
        }
    }
}
} // namespace
int main() {
    @autoreleasepool {
        if (!MTLCreateSystemDefaultDevice()) {
            std::fprintf(stderr, "Metal device unavailable\n");
            return 1;
        }
        try {
            auto concurrent = std::async(std::launch::async, [] {
                @autoreleasepool {
                    windows();
                }
            });
            vectors();
            flatTests();
            chainTests();
            playbackHandoff();
            partitionsAndPreview();
            photographicParity();
            boundaries();
            completionTests();
            combinedCompletion();
            concurrent.get();
            std::printf("GPU oracle max tolerance fraction %.8g\n", maxFraction);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
    }
    return 0;
}
