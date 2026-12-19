// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "flat_render.hpp"
#include <ofxCore.h>
#include "ofx_module.hpp"
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

using namespace cineprint;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Call>
void rejects(Call call)
{
    try { call(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected rejection");
}

void bundle(const char* binary)
{
    OfxModule module(binary);
    const auto* plugin=module.plugin();
    require(plugin && std::string_view(plugin->pluginIdentifier) == "org.cineprint.flatfield"
            && std::string_view(plugin->pluginApi) == "OfxImageEffectPluginAPI"
            && plugin->mainEntry && plugin->setHost, "wrong Flat Field descriptor");
}

struct Frame {
    int w, h;
    int pitch;
    std::vector<float> data;
    Frame(int width, int height) : w(width), h(height), pitch(w*4+8), data(pitch*h) {}
    Buffer buffer() { return {data.data()+(h-1)*pitch, {0, 0, w, h}, -pitch*4}; }
    float* at(int x, int y) { return reinterpret_cast<float*>(buffer().address(x, y)); }
};

void analytic(const FlatProfile& p)
{
    const int w = 512, h = 256;
    require(p.config.geometry == Geometry{0,0,w,h}, "wrong profile geometry");
    require(p.flat.diagnostics().clippedFraction == 0, "holder clipping counted in reference");
    Frame reference(w,h), input(w,h), output(w,h), chunks(w,h);
    const double means[] = {-.25*.8, .75*.7, 2.5*.6};
    for (int y = 0; y < h; ++y) {
        const double v = (h-y-.5)/h - .5;
        for (int x = 0; x < w; ++x) {
            const double u = (x+.5)/w - .5;
            auto* in = input.at(x,y);
            in[0] = means[0]*(1+.35*u+.24*v);
            in[1] = means[1]*(1-.3*u+.25*v);
            in[2] = means[2]*(1+.1*u-.4*v);
            in[3] = float(x % 7)/8;
            auto* ref = reference.at(x,y);
            const bool film = x >= 16 && x < 496 && y >= 16 && y < 240;
            ref[0] = film ? .8*(1+.35*u+.24*v) : 1;
            ref[1] = film ? .7*(1-.3*u+.25*v) : 1;
            ref[2] = film ? .6*(1+.1*u-.4*v) : 1;
            ref[3] = 1;
        }
    }
    const auto full = input.buffer().bounds;
    const auto noAbort = [] { return false; };
    validateFlatGeometry(p.config.geometry, full, full, {1,1}, {1,1}, {1,1}, 1, 1);
    rejects([&] { validateFlatGeometry(p.config.geometry, full, full, {.5,.5}, {1,1}, {1,1}, 1, 1); });
    rejects([&] { validateFlatGeometry(p.config.geometry, {1,0,w,h}, full, {1,1}, {1,1}, {1,1}, 1, 1); });
    rejects([&] { validateFlatGeometry(p.config.geometry, full, full, {1,1}, {1,1}, {1,1}, 2, 1); });
    auto tile = input.buffer();
    tile.bounds.y2--;
    rejects([&] { renderFlat(p, FlatMode::FullRGB, tile, output.buffer(), {0,0,w,h-1}, noAbort); });

    renderFlat(p, FlatMode::FullRGB, input.buffer(), output.buffer(), full, noAbort);
    // Same pre-correction buffer route used by the button, then restore a new
    // instance snapshot from the exact string stored in the project's OFX parameter.
    const auto calibration = calibrateFlat(p.config, reference.buffer());
    const auto bytes = makeFlatProfile(p.config, calibration);
    const auto state = encodeFlatState(bytes);
    auto restored = parseFlatProfile(decodeFlatState(state));
    require(!restored.flat.diagnostics().clippedFraction, "host clipping evidence must remain unknown");
    renderFlat(restored, FlatMode::FullRGB, input.buffer(), chunks.buffer(), full, noAbort);
    require(output.data == chunks.data, "current-frame/reopened map differs from offline map");
    renderFlat(restored, FlatMode::FullRGB, reference.buffer(), chunks.buffer(), full, noAbort);
    renderFlat(restored, FlatMode::FullRGB, input.buffer(), chunks.buffer(), full, noAbort);
    require(output.data == chunks.data, "subsequent frame content changed the locked map");
    rejects([&] { parseFlatProfile(decodeFlatState(std::string_view(state).substr(0, state.size()-2))); });
    reference.at(0,0)[0] = std::numeric_limits<float>::quiet_NaN();
    rejects([&] { calibrateFlat(p.config, reference.buffer()); });
    auto bad = p.config;
    bad.region.right = bad.region.left;
    rejects([&] { calibrateFlat(bad, reference.buffer()); });
    renderFlat(p, FlatMode::FullRGB, input.buffer(), chunks.buffer(), {0,0,w,81}, noAbort);
    renderFlat(p, FlatMode::FullRGB, input.buffer(), chunks.buffer(), {0,81,w,h}, noAbort);
    require(output.data == chunks.data, "render window changes result");
    require(!renderFlat(p, FlatMode::FullRGB, input.buffer(), chunks.buffer(), full,
                        [] { return true; }), "abort not respected");
    double sum = 0, maximum = 0;
    for (int y = 16; y < h-16; ++y) {
        for (int x = 16; x < w-16; ++x) {
            const auto* out = output.at(x,y);
            require(out[0] < 0 && out[2] > 1 && out[3] == input.at(x,y)[3], "range or alpha changed");
            for (int c = 0; c < 3; ++c) {
                const double relative = std::abs(out[c]/means[c]-1);
                sum += relative*relative;
                maximum = std::max(maximum, relative);
            }
        }
    }
    const double rms = std::sqrt(sum/(480*224*3));
    std::cout << "independent analytic held-out flat relative RMS " << rms*100
              << "%; peak " << maximum*100 << "%\n";
    require(rms < .003 && maximum < .01, "analytic flat residual exceeds limit");
    renderFlat(p, FlatMode::BrightnessOnly, input.buffer(), output.buffer(), full, noAbort);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const auto* in = input.at(x,y);
            const auto* out = output.at(x,y);
            require(std::abs(double(out[0])/in[0]-double(out[2])/in[2]) < 3e-7
                    && out[3] == in[3], "brightness mode changed ratios or alpha");
        }
    }
    renderFlat(p, FlatMode::Bypass, input.buffer(), output.buffer(), full, noAbort);
    require(input.data == output.data, "identity spatial bypass changed samples");
    input.at(0,0)[0] = std::numeric_limits<float>::quiet_NaN();
    rejects([&] { renderFlat(p, FlatMode::Bypass, input.buffer(), output.buffer(), full, noAbort); });
}

void configured(const FlatProfile& p)
{
    // b=(.125,.25,.5), inverse=(2 -1 0; 0 1 0; 0 0 .5), scale=.5.
    // The test input reconstructs to (-.125, .375, 2) with unity spatial gains.
    Frame input(3,2), output(3,2);
    const auto full = input.buffer().bounds;
    for (int y = 0; y < 2; ++y) for (int x = 0; x < 3; ++x) {
        auto* v = input.at(x,y);
        v[0] = .375f; v[1] = 1; v[2] = 8.5f; v[3] = .5f;
    }
    for (auto mode : {FlatMode::FullRGB, FlatMode::BrightnessOnly, FlatMode::Bypass}) {
        renderFlat(p, mode, input.buffer(), output.buffer(), full, [] { return false; });
        for (int y = 0; y < 2; ++y) for (int x = 0; x < 3; ++x) {
            auto* v = output.at(x,y);
            require(v[0] == -.125f && v[1] == .375f && v[2] == 2 && v[3] == .5f,
                    "configured inverse, scale or black offset not applied exactly once");
        }
    }
    // A compatible base and negative both arrive from the same flat snapshot.
    auto source = [&](Pixel px) { return p.reconstruction.reconstruct(px, p.config.reconstruction.decodedSource); };
    auto base = p.flat.apply(source({{1,1,1},1}), p.config.geometry, 0,0, FlatMode::FullRGB);
    auto sample = p.flat.apply(source({{.75f,.75f,.75f},1}), p.config.geometry, 0,0, FlatMode::FullRGB);
    const ChannelCurve curve{1,1,1e-5f};
    const NegativeConversion neg(base, FilmCurve::StraightLine, {curve,curve,curve});
    for (int c = 0; c < 3; ++c) {
        require(std::abs(neg.invert(sample).rgb[c] - base.pixel().rgb[c]/sample.pixel().rgb[c]) < 1e-6,
                "negative handoff changed reconstruction");
    }
    rejects([&] { neg.invert(source({{.75f,.75f,.75f},1})); });
}

void scaledPreview(const FlatProfile& profile)
{
    const auto capture = profile.config.geometry;
    const OfxRectI region{0,0,184,92};
    const ImageGeometry image{region,{1,1},1};
    const OfxPointD scale{.359375,.359375};
    const auto raster = checkedRenderRaster(capture,image,image,scale);
    require(raster == Geometry{0,0,184,92},"unexpected scaled raster");
    requireCanonicalCapture(capture,{0,0,512,256},{512,256},{0,0});
    rejects([&] { requireCanonicalCapture(capture,{16,0,528,256},{512,256},{0,0}); });
    rejects([&] { requireCanonicalCapture(capture,{0,0,512,256},{184,92},{0,0}); });
    rejects([&] { checkedRenderRaster(capture,image,image,{1,1}); });
    rejects([&] { checkedRenderRaster(capture,image,image,{.359375,.36}); });
    rejects([&] { checkedRenderRaster(capture,image,{{1,0,184,92},{1,1},1},scale); });
    rejects([&] { checkedRenderRaster(capture,image,{{0,0,184,92},{.5,.5},1},scale); });
    rejects([&] { checkedRenderRaster(capture,image,{{0,0,184,92},{1,1},1.2},scale); });
    const ImageGeometry distorted{{0,0,576,324},{1,1},1};
    rejects([&] { checkedRenderRaster(capture,distorted,distorted,{1.125,1.265625}); });

    Frame input(raster.width,raster.height), output(raster.width,raster.height);
    const double mean[] = {-.25*.8,.75*.7,2.5*.6};
    for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x) {
        const double u = (x+.5)/raster.width-.5;
        const double v = (raster.height-y-.5)/raster.height-.5;
        auto* p = input.at(x,y);
        p[0] = mean[0]*(1+.35*u+.24*v);
        p[1] = mean[1]*(1-.30*u+.25*v);
        p[2] = mean[2]*(1+.10*u-.40*v);
        p[3] = float((x+y)%8)/8;
    }
    const auto map = mapForRenderRaster(profile,raster);
    renderFlat(profile,map,raster,FlatMode::FullRGB,input.buffer(),output.buffer(),region,[] { return false; });
    double sum = 0, peak = 0;
    int count = 0;
    for (int y=6;y<raster.height-6;++y) for (int x=6;x<raster.width-6;++x) {
        auto* p = output.at(x,y);
        require(p[3] == input.at(x,y)[3] && p[0] < 0 && p[2] > 1,"preview changed alpha or range");
        for (int c=0;c<3;++c) {
            const double error=std::abs(p[c]/mean[c]-1);
            sum+=error*error;
            peak=std::max(peak,error);
            ++count;
        }
    }
    const double rms=std::sqrt(sum/count);
    std::cout << "Analytic 184x92 preview flat relative RMS " << rms*100 << "%; peak " << peak*100 << "%\n";
    require(rms < .003 && peak < .01,"scaled preview flat moved off the original normalized grid");
}

void nativeRasters()
{
    for (const auto& g : {Geometry{0,0,2028,1520}, Geometry{0,0,4056,3040}}) {
        const Rectangle film{16,20,g.width-24,g.height-32};
        ScannerSignalReconstruction recon({"Native RGB fixture", {"constant", "RGB", "unit", "fixed"},
                                            BlackLevel::RemovedUpstream, {}, {}, 1});
        FlatProfileConfig config{"Native fixture", "Constant analytic sensor raster", "Verified synthetic",
                                 g, film, {"Native RGB fixture", recon.domain(),
                                           BlackLevel::RemovedUpstream, {}, {}, 1}};
        const auto read = [&](int x, int y) {
            if (x < film.left || x >= film.right || y < film.top || y >= film.bottom)
                return Pixel{{0,0,0},1};
            return Pixel{{.25f,.5f,.75f},1};
        };
        const auto flat = FlatField::calibrateDecoded(read, g, film, config.reconstruction, {}, true);
        const auto state = encodeFlatState(makeFlatProfile(config, flat));
        const auto profile = parseFlatProfile(decodeFlatState(state));
        const Pixel target{{-.125f,.5f,2},1};
        const auto sample = recon.reconstruct(target, config.reconstruction.decodedSource);
        const auto output = profile.flat.apply(sample, g, g.width-1, g.height-1, FlatMode::FullRGB);
        require(output.pixel().rgb == target.rgb, "native raster constant-field identity failed");
        std::cout << g.width << "x" << g.height << " constant-field calibration passed, state "
                  << state.size() << " ASCII bytes\n";
    }
}

} // namespace

int main(int argc, char** argv)
{
    try {
        require(argc == 4, "expected bundle binary and two profiles");
        bundle(argv[1]);
        const auto profile = loadFlatProfile(argv[2]);
        analytic(profile);
        scaledPreview(profile);
        configured(loadFlatProfile(argv[3]));
        nativeRasters();
        rejects([&] { loadFlatProfile(argv[2], std::string(64, '0')); });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
