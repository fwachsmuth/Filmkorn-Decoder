// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include "render.hpp"
#include "calibration_record.hpp"
#include "managed.hpp"
#include "reversal_fixture.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

using namespace cineprint;
namespace {
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
struct Frame {
    Geometry geometry;
    id<MTLBuffer> data;
    Frame(id<MTLDevice> device,Geometry g) : geometry(g),
        data([device newBufferWithLength:size_t(g.width)*g.height*sizeof(Pixel) options:MTLResourceStorageModeShared])
    { require(data!=nil,"Metal fixture allocation"); }
    Pixel& at(int x,int y) { return static_cast<Pixel*>(data.contents)[size_t(geometry.height-1-y)*geometry.width+x]; }
    metal::Image view() { return {(__bridge void*)data,{0,0,geometry.width,geometry.height},geometry.width*16}; }
};
struct Vector {
    int x,y,invalid;
    Pixel input{{},-.0f};
    RGB expected{};
};
struct Test {
    id<MTLDevice> device=MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue=[device newCommandQueue];
    metal::Renderer renderer;
    double worst=0;
    void compare(Pixel got,Pixel want,bool exact) {
        require(!std::memcmp(&got.alpha,&want.alpha,4),"alpha changed");
        for (int c=0;c<3;++c) {
            double e=std::abs(double(got.rgb[c])-want.rgb[c])/(1e-6+1e-5*std::abs(double(want.rgb[c])));
            require(e<=1 && (!exact || !std::memcmp(&got.rgb[c],&want.rgb[c],4)),"combined GPU oracle mismatch");
            worst=std::max(worst,e);
        }
    }
    template<class State> void run(const State& state,const PreviewRequest& host,Frame& src,Frame& dst,Rectangle window) {
        const DecoderPlan plan(state,host);
        require(renderer.combined((__bridge void*)queue,src.view(),dst.view(),window,host,plan,[]{return false;}),
                "unexpected cancellation");
    }
    void brightness(const DecoderState& initial) {
        auto settings=initial.settings();
        const auto g=settings.input->capture;
        settings.picture.reset();
        settings.negative=true;
        settings.flat=FlatMode::Bypass;
        auto host=PreviewRequest::native(g);
        host.verifiedFullQuality=true;
        auto pending=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V6).configure(settings)
            .supplyBase(initial.base()->value.rgb,"native test base").withAnalysisArea({64,64,1000,800});
        NativeReference ref{[](int x,int){const float v=x%23<10?.001f:.1f;return Pixel{{v,v,v},1};},{},true};
        auto state=pending.initializeBrightness(host,ref);
        require(state.brightnessOrigin()==DecoderState::BrightnessOrigin::RepresentativeFrame,"missing brightness anchor");
        Frame src(device,g), dst(device,g);
        for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
            src.at(x,y)=ref.read(x,y);
        for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
            auto s=state.settings();
            s.output=transfer;
            const auto saved=state.configure(s);
            run(saved,host,src,dst,{0,0,g.width,g.height});
            const DecoderPlan cpu(saved,host);
            const auto dark=cpu.pixel(ref.read(0,0),0,0), light=cpu.pixel(ref.read(10,0),10,0);
            for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
                compare(dst.at(x,y),x%23<10?dark:light,false);
        }
    }
    void reversal() {
        using namespace reversal_test;
        const auto h=host();
        Frame src(device,g),dst(device,g);
        for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x) src.at(x,y)=source(x,y);
        Frame baseline(device,g);
        for (auto v:{initial(),flat(initial())}) for (bool encode:{false,true}) {
            auto cfg=v.settings();
            cfg.output=encode?PositiveOutput::Intermediate:PositiveOutput::Linear;
            run(v.configure(cfg),h,src,dst,dst.view().bounds);
            cfg.reversal=false;
            run(v.configure(cfg),h,src,baseline,baseline.view().bounds);
            for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
                compare(dst.at(x,y),baseline.at(x,y),true);
        }
        const auto s=points(initial());
        for (bool mono:{false,true}) for (bool encode:{false,true}) {
            auto cfg=s.settings();
            cfg.reversalMono=mono;
            cfg.output=encode?PositiveOutput::Intermediate:PositiveOutput::Linear;
            cfg.reversalStops=1;
            const auto v=s.configure(cfg);
            const DecoderPlan cpu(v,h);
            run(v,h,src,dst,dst.view().bounds);
            for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x) {
                compare(dst.at(x,y),oracle(src.at(x,y),mono,encode),false);
                compare(dst.at(x,y),cpu.pixel(src.at(x,y),x,y),false);
            }
        }
        auto wb=balanced(initial());
        run(wb,h,src,dst,dst.view().bounds);
        for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
            compare(dst.at(x,y),whiteOracle(src.at(x,y)),false);
        for (auto v:{balanced(s),flat(balanced(s)),flat(balanced(s)).editLevels(DecoderState::LevelEdit::MatchGate)}) {
            const DecoderPlan reference(v,h);
            run(v,h,src,dst,dst.view().bounds);
            for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
                compare(dst.at(x,y),reference.pixel(src.at(x,y),x,y),false);
        }
        const auto gateState=flat(initial()).editLevels(DecoderState::LevelEdit::MatchGate);
        const DecoderPlan cpu(gateState,h);
        run(gateState,h,src,dst,dst.view().bounds);
        for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x)
            compare(dst.at(x,y),cpu.pixel(src.at(x,y),x,y),false);
    }
    void workingGate() {
        const Geometry g{0,0,720,540};
        NativeReference ref{[](int x,int y) {
            return Pixel{{.2f+.0001f*x,.25f+.00005f*y,.23f-.00002f*x},1};
        },{},true};
        auto setup=CalibrationRecord::select({ScannerKind::Filmkorn,"",{}});
        setup=setup.acquireGate(PreviewRequest::native(g),ref,{},7,contentDigest("rounded gate"),
                                Rectangle{18,22,702,518});
        setup.reversal=true;
        setup.matchedGate=setup.gate()->profile.identity;
        for (auto size:{Geometry{0,0,576,324},Geometry{0,0,317,437},g,Geometry{0,0,1014,760}}) {
            const auto h=PreviewRequest::native(size);
            Frame src(device,size),dst(device,size);
            for (int y=0;y<size.height;++y) for (int x=0;x<size.width;++x)
                src.at(x,y)={{float(x%17-5)*.02f,.0001f,.6f},-.0f};
            for (auto mode:{FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
                setup.mode=mode;
                for (auto output:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
                    setup.output=output;
                    DecoderPlan cpu(setup,h);
                    run(setup,h,src,dst,dst.view().bounds);
                    for (int y=0;y<size.height;++y) for (int x=0;x<size.width;++x)
                        compare(dst.at(x,y),cpu.pixel(src.at(x,y),x,y),false);
                }
            }
        }
        workingFilm(setup);
    }
    void workingFilm(CalibrationRecord setup) {
        const auto h=PreviewRequest::native({0,0,507,380});
        const auto sample=[&](FilmAction action,float code,double time) {
            NativeReference ref{[=](int,int){return Pixel{{code,code,code},1};},{},true};
            setup=setup.measureFilm(action,{h,ref,{},time,contentDigest(std::to_string(time))},
                                    Rectangle{40,60,117,131});
        };
        setup.mode=FlatMode::FullRGB;
        sample(FilmAction::Black,.03f,10);
        sample(FilmAction::White,.51f,17);
        setup.reversal=false;
        sample(FilmAction::MarkedBase,.45f,18);
        NativeReference scene{[](int x,int) {
            float v=x<240 ? .19f : .38f;
            return Pixel{{v,v,v},1};
        }};
        setup.film->statistics=StatisticsArea{h.source,{30,30,480,350}};
        setup=setup.measureFilm(FilmAction::Initialize,{h,scene,{},20,contentDigest("scene")});
        const auto frozen=setup.serialize();
        for (auto mode:{FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
            auto state=CalibrationRecord::deserialize(frozen);
            state.mode=mode;
            state.refreshFilm();
            for (auto size:{Geometry{0,0,317,437},Geometry{0,0,576,324},Geometry{0,0,720,540}}) {
                auto host=PreviewRequest::native(size);
                if (size.width==576) {
                    host.thumbnail=true;
                    host.project=host.canonical={0,0,2882,2160};
                    host.actionScale={double(float(576./2882)),double(float(324./2160))};
                }
                Frame src(device,size),dst(device,size);
                for (int y=0;y<size.height;++y) for (int x=0;x<size.width;++x)
                    src.at(x,y)={{float(x%17-5)*.02f,float(y%23)*.025f,.6f},x%2 ? .5f : -0.f};
                for (bool rev:{false,true}) for (auto output:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
                    state.reversal=rev;
                    state.film->negative=!rev;
                    state.output=output;
                    const auto saved=state.serialize();
                    const auto opened=CalibrationRecord::deserialize(saved);
                    const DecoderPlan cpu(opened,host);
                    run(opened,host,src,dst,dst.view().bounds);
                    for (int y=0;y<size.height;++y) for (int x=0;x<size.width;++x)
                        compare(dst.at(x,y),cpu.pixel(src.at(x,y),x,y),false);
                    require(opened.serialize()==saved,"Metal changed a film lock");
                }
            }
        }
    }
    void managed() {
        auto state=managed_test::scanner(true);
        const auto g=state.settings().input->capture;
        auto host=PreviewRequest::native(g);
        Frame src(device,g), dst(device,g);
        for (int y=0;y<g.height;++y) for(int x=0;x<g.width;++x) src.at(x,y)=managed_test::fixture(x,y);
        run(state,host,src,dst,dst.view().bounds);
        for (int y=0;y<g.height;++y) for(int x=0;x<g.width;++x)
            compare(dst.at(x,y),managed_test::reference(src.at(x,y)),true);
        for (float v:{10.f,INFINITY,NAN}) {
            src.at(31,2).rgb[0]=v;
            bool failed=false;
            try {run(state,host,src,dst,{0,0,10,1});} catch(const std::exception&) {failed=true;}
            require(failed,"managed invalid sample outside window");
        }
        src.at(31,2)=managed_test::fixture(31,2);
        auto base=state.supplyBase({.3f,.23f,.18f},"test");
        auto s=base.settings();s.negative=true;s.output=PositiveOutput::Intermediate;
        auto neg=base.configure(s);
        const DecoderPlan plan(neg,host);
        run(neg,host,src,dst,dst.view().bounds);
        for(int y=0;y<g.height;y+=5)for(int x=0;x<g.width;x+=3)
            compare(dst.at(x,y),plan.pixel(src.at(x,y),x,y),false);
    }
    void referenceView() {
        const Geometry g{0,0,32,16};
        Frame src(device,g),dst(device,g);
        const Pixel scan{{-.125f,.002f,2.f},-.0f},untouched{{9,8,7},1};
        const Rectangle window{3,1,29,15};
        std::fill_n(static_cast<Pixel*>(src.data.contents),g.width*g.height,scan);
        for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
            std::fill_n(static_cast<Pixel*>(dst.data.contents),g.width*g.height,untouched);
            require(renderer.referenceView((__bridge void*)queue,src.view(),dst.view(),window,g,transfer,
                                           []{return false;}),"reference view cancelled");
            for (int y=0;y<g.height;++y) for (int x=0;x<g.width;++x) {
                if (x<window.left || x>=window.right || y<1 || y>=15) {
                    compare(dst.at(x,y),untouched,true);
                    continue;
                }
                auto expected=scan;
                if (y<2 || y>=14) expected.rgb=x/2%2 ? RGB{1,.65f,.04f} : RGB{.02f,.02f,.02f};
                if (transfer==PositiveOutput::Intermediate)
                    for (auto& v:expected.rgb) v=encodeIntermediate(v);
                compare(dst.at(x,y),expected,transfer==PositiveOutput::Linear);
            }
        }
    }
    void vectors(const std::filesystem::path& dir,DecoderState initial) {
        std::ifstream in(dir/"vectors");
        using Key=std::array<int,6>;
        std::map<Key,std::vector<Vector>> groups;
        Key k; Vector v;
        while (in>>k[0]>>k[1]>>k[2]>>k[3]>>k[4]>>k[5]>>v.x>>v.y
                 >>v.input.rgb[0]>>v.input.rgb[1]>>v.input.rgb[2]>>v.invalid
                 >>v.expected[0]>>v.expected[1]>>v.expected[2]) groups[k].push_back(v);
        const auto host=PreviewRequest::native(initial.settings().input->capture);
        Frame src(device,host.source),dst(device,host.output);
        const Pixel neutral{{.5f,.5f,.5f},1};
        std::fill_n(static_cast<Pixel*>(src.data.contents),size_t(host.source.width)*host.source.height,neutral);
        int n=0;
        for (auto& [key,rows]:groups) {
            auto s=initial.settings();
            s.flat=static_cast<FlatMode>(key[0]); s.negative=key[1];
            s.policy=key[2] ? InversionPolicy::Photographic : InversionPolicy::Strict;
            s.model=key[3] ? FilmCurve::CalibratedToe : FilmCurve::StraightLine;
            if (key[4]) s.monochrome=ChannelCurve{.8f,.125f,0};
            s.output=key[5] ? PositiveOutput::Intermediate : PositiveOutput::Linear;
            auto state=initial.configure(s).supplyBase({.125f,.25f,.375f},"fixture");
            // Four spatially distinct samples per action, one source recipe per
            // position. Test a valid cohort separately from a rejected one.
            require(rows.size()==12,"unexpected independent fixture layout");
            for (int sample=0;sample<3;++sample) {
                for (int i=sample;i<12;i+=3) src.at(rows[i].x,rows[i].y)=rows[i].input;
                bool rejected=false;
                @autoreleasepool {
                    try { run(state,host,src,dst,dst.view().bounds); }
                    catch (const std::domain_error&) { rejected=true; }
                }
                for (int i=sample;i<12;i+=3) {
                    const auto& r=rows[i];
                    require(rejected==bool(r.invalid),"wrong GPU validity decision");
                    if (!rejected) compare(dst.at(r.x,r.y),{r.expected,r.input.alpha},!s.negative);
                    ++n;
                }
            }
        }
        require(n==1152,"missing Metal vectors");
    }
    void fullCapture(const DecoderState& historical,Geometry raster,bool thumbnail) {
        auto s=historical.settings();
        s.picture.reset();
        s.negative=true;
        s.model=FilmCurve::CalibratedToe;
        s.policy=InversionPolicy::Photographic;
        auto native=s.input->capture;
        auto host=PreviewRequest::native(native);
        host.source=host.output=raster;
        host.thumbnail=thumbnail;
        if (thumbnail) host.actionScale={double(raster.width)/native.width,double(raster.height)/native.height};
        else host.canonical=host.project=raster;
        Frame src(device,raster),dst(device,raster),edited(device,raster);
        const Pixel samples[]{
            {{0,0,0},1}, {{1,1,1},1}, {{-1,-1,-1},1}, {{.125f,.25f,.375f},.875f},
            {{0,.25f,1.f},-.0f}
        };
        for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x)
            src.at(x,y)=samples[(x+y)%5];
        for (auto mode:{FlatMode::Bypass,FlatMode::FullRGB}) {
            s.flat=mode;
            for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
                s.output=transfer;
                auto state=DecoderState::fullCapture().configure(s).withFlat(historical.flat()->bytes)
                    .supplyBase({.125f,.25f,.375f},"full-capture fixture");
                const DecoderPlan plan(state,host);
                run(state,host,src,dst,dst.view().bounds);
                run(state.withAnalysisArea({5,7,23,29}),host,src,edited,edited.view().bounds);
                require(!std::memcmp(dst.data.contents,edited.data.contents,dst.data.length),
                        "statistical rectangle changed full-capture pixels");
                // Include every reachable sample center, even at the spatial
                // gain extrema and on either side of fractional fit padding.
                for (int y=0;y<raster.height;++y)
                    for (int x=0;x<raster.width;++x)
                        compare(dst.at(x,y),plan.pixel(src.at(x,y),x,y),false);
                if (transfer==PositiveOutput::Linear && mode==FlatMode::FullRGB) {
                    // Black in all channels reaches the photographic endpoint
                    // at every captured center, including exterior holder.
                    const Pixel holder{{0,0,0},1};
                    std::fill_n(static_cast<Pixel*>(edited.data.contents),
                                size_t(raster.width)*raster.height,holder);
                    run(state,host,edited,dst,dst.view().bounds);
                    for (int y=0;y<raster.height;++y)
                        for (int x=0;x<raster.width;++x)
                            compare(dst.at(x,y),plan.pixel(holder,x,y),false);
                }
            }
        }
        // The holder can produce a negative sample at native resolution.
        // On the same frame both thumbnail Sources were positive within
        // their capture centers and contained black in the host-added bars.
        s.flat=FlatMode::FullRGB; s.output=PositiveOutput::Intermediate; s.policy=InversionPolicy::Strict;
        auto strict=DecoderState::fullCapture().configure(s).withFlat(historical.flat()->bytes)
            .supplyBase({.0619531f,.1556382f,.0786854f},"paired-action fixture");
        const auto support=CaptureMapping(native,host,s.input->acquisition).capturedCenters();
        for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x) {
            const bool captured=x>=support.left && x<support.right && y>=support.top && y<support.bottom;
            src.at(x,y)=captured ? Pixel{{.00014f,.0002f,.0003f},1} : Pixel{{0,0,0},1};
        }
        if (!thumbnail) src.at(54,0)={{-1.834987233e-5f,-4.780001728e-9f,-.0001455326128f},1};
        bool rejected=false;
        try { run(strict,host,src,dst,dst.view().bounds); }
        catch (const std::domain_error& e) { rejected=std::string(e.what()).find("invalid negative transmission")!=std::string::npos; if (!rejected) throw; }
        require(rejected==!thumbnail,"Strict viewer/thumbnail validity mismatch");
        s.policy=InversionPolicy::Photographic;
        auto photo=strict.configure(s);
        run(photo,host,src,dst,dst.view().bounds);
        compare(dst.at(54,0),DecoderPlan(photo,host).pixel(src.at(54,0),54,0),false);
        for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x)
            src.at(x,y)=samples[(x+y)%5];
        // A historical plan supplies the independently qualified spatial
        // operand. Apply the specified transfer separately at capture centers.
        s.negative=false;
        for (auto mode:{FlatMode::Bypass,FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
            s.flat=mode;
            for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
                s.output=transfer;
                const DecoderPlan linear(historical.configure(s),host);
                const auto state=DecoderState::fullCapture().configure(s).withFlat(historical.flat()->bytes);
                const DecoderPlan plan(state,host);
                run(state,host,src,dst,dst.view().bounds);
                const double scale=std::min(double(raster.width)/native.width,double(raster.height)/native.height);
                const double padX=(raster.width-native.width*scale)*.5;
                const double padY=(raster.height-native.height*scale)*.5;
                for (int y=0;y<raster.height;y+=3) for (int x=0;x<raster.width;x+=3) {
                    const auto input=src.at(x,y);
                    auto expected=linear.pixel(input,x,y);
                    const bool captured=x+.5>=padX && x+.5<raster.width-padX &&
                                        y+.5>=padY && y+.5<raster.height-padY;
                    if (captured && mode==FlatMode::Bypass)
                        for (auto& v:expected.rgb) v=float(double(v)*s.input->reconstruction.scale);
                    const bool encode=captured && transfer==PositiveOutput::Intermediate;
                    if (encode) for (auto& v:expected.rgb)
                        v=float(v<=.00262409 ? double(v)*10.44426855 : (std::log2(double(v)+.0075)+7)*.07329248);
                    compare(plan.pixel(input,x,y),expected,true);
                    compare(dst.at(x,y),expected,!encode);
                }
            }
        }
    }
    void preview(DecoderState initial,Geometry raster,bool thumb) {
        auto s=initial.settings(); auto host=PreviewRequest::native(s.input->capture);
        host.source=host.output=raster; host.thumbnail=thumb;
        if (thumb) host.actionScale={double(raster.width)/host.canonical.width,double(raster.height)/host.canonical.height};
        else host.canonical=host.project=raster;
        s.output=PositiveOutput::Linear; s.model=FilmCurve::CalibratedToe;
        auto state=initial.configure(s);
        Frame src(device,raster),dst(device,raster);
        for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x)
            src.at(x,y)={{float((x%15)-6)*.001f,.25f,1},.75f};
        for (bool negative:{false,true}) {
            s.negative=negative; state=state.configure(s);
            const DecoderPlan plan(state,host);
            run(state,host,src,dst,dst.view().bounds);
            for (int y=0;y<raster.height;y+=3) for (int x=0;x<raster.width;x+=3)
                compare(dst.at(x,y),plan.pixel(src.at(x,y),x,y),!negative);
        }
    }
};
}
int main(int argc,char** argv) {
    @autoreleasepool {
        try {
            require(argc==2,"expected fixture directory");
            std::filesystem::path dir(argv[1]);
            std::ifstream f(dir/"measured.bin",std::ios::binary);
            DecoderState initial=DecoderState::deserialize(std::string(std::istreambuf_iterator<char>(f),{}));
            Test test;
            require(test.queue!=nil,"physical Metal device unavailable");
            test.workingGate();
            test.managed();
            test.reversal();
            test.referenceView();
            test.brightness(initial);
            test.vectors(dir,initial);
            for (auto raster:{initial.settings().input->capture,Geometry{0,0,1014,760},Geometry{0,0,507,380}})
                test.fullCapture(initial,raster,false);
            test.fullCapture(initial,{0,0,576,324},true);
            test.fullCapture(initial,{0,0,208,117},true);
            test.fullCapture(initial,{0,0,127,127},true);
            test.preview(initial,{0,0,576,324},true);
            test.preview(initial,{0,0,1014,760},false);
            test.preview(initial,{0,0,507,380},false);
            std::cout << test.device.name.UTF8String << " combined GPU maximum tolerance fraction " << test.worst << '\n';
            return 0;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
}
