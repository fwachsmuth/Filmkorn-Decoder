// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include <atomic>
#include <future>
#include <thread>
#include "scanner_input.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>

using namespace cineprint;
namespace {
void check(bool pass,const char* why) { if (!pass) throw std::runtime_error(why); }
template<class Error, class F> void rejects(F action) {
    try { action(); } catch (const Error&) { return; }
    throw std::runtime_error("Expected rejection");
}
bool same(float a,float b) { return std::memcmp(&a,&b,sizeof(a))==0; }
bool near(float a,float b) { return std::abs(double(a)-b)<=1e-6+1e-5*std::abs(double(b)); }
std::string read(const std::filesystem::path& p) {
    std::ifstream in(p,std::ios::binary);
    if (!in) throw std::runtime_error("Missing fixture");
    return {std::istreambuf_iterator<char>(in),{}};
}
const Geometry two{0,0,2028,1520}, four{0,0,4056,3040};
const Rectangle picture{93,160,1699,1400};
const RGB base{.125f,.25f,.375f};
PreviewRequest reference(Geometry g) {
    auto host=PreviewRequest::native(g);
    host.verifiedFullQuality=true;
    return host;
}
DecoderSettings setup(Geometry g=two) {
    DecoderSettings s;
    s.input=DecoderInput{g,scannerInput(ScannerInputPreset::FilmkornTechnicalV1,"test"),
                         g==four ? Acquisition::Filmkorn4K12 : Acquisition::Filmkorn2K12,"roll A"};
    s.picture=picture; s.negative=true;
    s.color={ChannelCurve{.6f,.125f,0},ChannelCurve{.8f,.125f,0},ChannelCurve{1.1f,.125f,0}};
    s.weights={1,0,3};
    return s;
}

void matrix(const std::filesystem::path& dir,DecoderState initial)
{
    std::ifstream rows(dir/"vectors");
    int mode,inv,photo,toe,mono,encoded,x,y,fail,count=0;
    Pixel p{{},.3125f}; RGB expected{};
    std::array<int,6> last{-1,-1,-1,-1,-1,-1};
    std::optional<DecoderPlan> plan;
    while (rows>>mode>>inv>>photo>>toe>>mono>>encoded>>x>>y>>p.rgb[0]>>p.rgb[1]>>p.rgb[2]
               >>fail>>expected[0]>>expected[1]>>expected[2]) {
        const std::array<int,6> key{mode,inv,photo,toe,mono,encoded};
        if (key!=last) {
            auto s=setup(); s.flat=static_cast<FlatMode>(mode); s.negative=inv;
            s.policy=photo ? InversionPolicy::Photographic : InversionPolicy::Strict;
            s.model=toe ? FilmCurve::CalibratedToe : FilmCurve::StraightLine;
            if (mono) s.monochrome=ChannelCurve{.8f,.125f,0};
            s.output=encoded ? PositiveOutput::Intermediate : PositiveOutput::Linear;
            auto locked=initial.configure(s).supplyBase(base,"fixture");
            plan.emplace(locked,PreviewRequest::native(two));
            last=key;
        }
        if (fail) rejects<std::domain_error>([&]{plan->pixel(p,x,y);});
        else {
            auto result=plan->pixel(p,x,y);
            for (int c=0;c<3;++c) check(inv ? near(result.rgb[c],expected[c]) : same(result.rgb[c],expected[c]),"independent combined vector");
            check(same(result.alpha,p.alpha),"alpha");
        }
        ++count;
    }
    check(count==1152,"vector count");
}

void boundaries()
{
    auto s=setup(); s.input->reconstruction=scannerInput(ScannerInputPreset::Native,"test");
    s.color.fill({1,1,0}); s.output=PositiveOutput::Linear;
    const auto initial=DecoderState{}.configure(s).supplyBase({1,1,1},"native");
    const auto native=PreviewRequest::native(two);
    const float floor=float(1./3839);
    const DecoderPlan p(initial,native);
    const float below=std::nextafter(floor,0.f), above=std::nextafter(floor,1.f);
    auto value=p.pixel({{below,floor,above},-.0f},100,170);
    check(value.rgb[0]==float(1./floor) && value.rgb[1]==value.rgb[0] && value.rgb[2]==float(1./above)
          && value.rgb[2]<value.rgb[1] && std::signbit(value.alpha),"adjacent floor");
    check(p.pixel({{-10,-0.f,0.f},1},100,170).rgb==RGB{value.rgb[0],value.rgb[0],value.rgb[0]},"opaque patch");
    check(p.pixel({{1,1,1},1},100,170).rgb==RGB{1,1,1},"straight anchor");
    s.model=FilmCurve::CalibratedToe;
    auto toe=DecoderPlan(initial.configure(s),native);
    check(toe.pixel({{1,2,4},1},100,170).rgb==RGB{0,-.5f,-.75f},"signed toe and zero anchor");
    s.color.fill({.01f,1,0});
    rejects<std::overflow_error>([&]{DecoderPlan invalid(initial.configure(s),native);});
    s.policy=InversionPolicy::Strict;
    auto strict=DecoderPlan(initial.configure(s),native);
    rejects<std::overflow_error>([&]{strict.pixel({{floor,1,1},1},100,170);});
    rejects<std::domain_error>([&]{strict.pixel({{-1,1,1},1},100,170);});
    for (const auto* plan : {&p,static_cast<const DecoderPlan*>(&strict)})
        rejects<std::domain_error>([&]{plan->pixel({{1,1,1},1},100,170,{false,true,false});});
    s.color.fill({1,1,.25f});
    s.monochrome=ChannelCurve{1,1,.25f}; s.weights={1,0,1};
    auto mono=DecoderPlan(initial.configure(s),native);
    check(near(mono.pixel({{.25f,-1,.25f},1},100,170).rgb[0],3),"ignored zero weight");
    rejects<std::domain_error>([&]{mono.pixel({{std::nextafter(.25f,0.f),1,.25f},1},100,170);});
    s.policy=InversionPolicy::Photographic; s.monochrome.reset(); s.color.fill({1,32,0});
    check(DecoderPlan(initial.configure(s),native).monitoringAdvice().find("overflow")!=std::string::npos,"range advice");
    rejects<std::domain_error>([&]{p.pixel({{NAN,0,0},1},100,170);});
    rejects<std::domain_error>([&]{p.pixel({{1,INFINITY,1},1},100,170);});
    rejects<std::domain_error>([&]{initial.supplyBase({floor,1,1},"unmeasurable");});
    // A thumbnail of an entirely opaque picture has the same endpoint at every picture pixel.
    PreviewRequest thumb=PreviewRequest::native(two);
    thumb.thumbnail=true; thumb.source=thumb.output={0,0,184,92}; thumb.actionScale={184./2028,92./1520};
    DecoderPlan reduced(initial,thumb);
    std::vector<Pixel> frame(184*92,Pixel{{-1,0,-0.f},.5f});
    auto positive=reduced.render(frame);
    for (int y=0;y<92;++y) for (int x=0;x<184;++x) {
        const bool inside=x>=37 && x<133 && y>=10 && y<84;
        check(positive[y*184+x].rgb[0]==(inside?value.rgb[0]:0.f),"all-saturated thumbnail");
    }
    frame[83*184+132].rgb[2]=NAN;
    rejects<std::domain_error>([&]{reduced.render(frame);});
    auto bypass=DecoderPlan(DecoderState{},thumb).render(frame);
    check(std::memcmp(bypass.data(),frame.data(),frame.size()*sizeof(Pixel))==0,"neutral bypass");
    rejects<std::invalid_argument>([&]{reduced.render({});});
}

void geometry()
{
    const Rectangle native{419,220,3869,2963};
    struct Witness { int w,h; Rectangle expected; };
    for (auto v: {Witness{184,92,{44,7,147,89}},Witness{416,234,{85,17,349,228}},
                  Witness{576,324,{117,24,484,315}},Witness{2028,1520,{210,110,1934,1481}}}) {
        auto host=PreviewRequest::native(four);
        host.source=host.output={0,0,v.w,v.h};
        host.thumbnail=v.w<1000;
        if (host.thumbnail) host.actionScale={v.w/4056.,v.h/3040.};
        else host.canonical=host.project=two;
        CaptureMapping map(four,host,Acquisition::Filmkorn4K12);
        const auto r=map.inward(native);
        check(r.left==v.expected.left && r.top==v.expected.top && r.right==v.expected.right
              && r.bottom==v.expected.bottom,"asymmetric picture mapping");
        const auto center=map.center(v.w/2,v.h/2);
        check(std::abs(center[0]-(2028+1520./v.h))<1e-10
              && std::abs(center[1]-(1520+1520./v.h))<1e-10,"preview center phase");
    }
    auto host=PreviewRequest::native(two);
    check(CaptureMapping(two,host).center(93,160)[0]==93.5,"native 2K center");
    check(CaptureMapping(four,host,Acquisition::Filmkorn4K12).center(93,160)[0]==187,"4K Half center");
    auto node=host;
    node.thumbnail=true;
    node.source=node.output={0,0,92,46};
    node.actionScale={float(92./2028),float(46./1520)};
    const CaptureMapping small(two,node,Acquisition::Filmkorn2K12);
    const auto area=small.capturedCenters();
    check(area.left==15 && area.right==77 && area.top==0 && area.bottom==46,"2K node padding");
    const auto center=small.center(46,23);
    check(std::abs(center[0]-(1014+760./46))<1e-10 &&
          std::abs(center[1]-(760+760./46))<1e-10,"2K node center");
    check(CaptureMapping(two,node).center(46,23)==center,"custom node center");
    const auto halfNode=CaptureMapping(four,node,Acquisition::Filmkorn4K12).center(46,23);
    check(halfNode[0]==2*center[0] && halfNode[1]==2*center[1],"4K Half node center");
    node.thumbnail=false;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,node,Acquisition::Filmkorn2K12);});
    host.source=host.output={0,0,1014,760};
    host.canonical=host.project=host.source;
    auto half=CaptureMapping(two,host,Acquisition::Filmkorn2K12).inward(picture);
    check(half.left==47 && half.top==80 && half.right==849 && half.bottom==700,"2K Half matte");
    for (auto capture:{two,four}) {
        const auto acquisition=capture==two ? Acquisition::Filmkorn2K12 : Acquisition::Filmkorn4K12;
        auto quarter=PreviewRequest::native({0,0,capture.width/4,capture.height/4});
        CaptureMapping map(capture,quarter,acquisition);
        check(map.center(3,8)==std::array<double,2>{14,34},"Quarter native center");
        auto edges=map.inward({13,17,101,109});
        check(edges.left==4 && edges.top==5 && edges.right==25 && edges.bottom==27,"Quarter inward edges");
        rejects<std::invalid_argument>([&]{CaptureMapping wrong(capture,quarter);});
        quarter.thumbnail=true;
        quarter.source=quarter.output={0,0,576,324};
        quarter.actionScale={float(576./quarter.canonical.width),float(324./quarter.canonical.height)};
        (void)CaptureMapping(capture,quarter,acquisition);
    }
    host=PreviewRequest::native(four);
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
    host=PreviewRequest::native(two); host.transformed=true;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
    host.transformed=false; host.progressive=false;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
    host.progressive=true; host.sourcePAR=1.5;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
    host.sourcePAR=1; host.project.left=2;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
    host.project.left=0; host.actionScale[0]=NAN;
    rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,host);});
}

void thumbnailGeometry()
{
    for (auto capture:{two,four,Geometry{0,0,5001,3333},Geometry{0,0,3000,4000}}) {
        const auto acquisition=capture==two ? Acquisition::Filmkorn2K12 :
                               capture==four ? Acquisition::Filmkorn4K12 : Acquisition::Other;
        for (int divisor:{1,2,4}) {
            if (divisor!=1 && acquisition==Acquisition::Other) continue;
            const Geometry c{0,0,capture.width/divisor,capture.height/divisor};
            for (auto r:{Geometry{0,0,208,117},Geometry{0,0,143,96},Geometry{0,0,127,127},
                         Geometry{0,0,97,153},Geometry{0,0,768,432}}) {
                auto h=PreviewRequest::native(c);
                h.thumbnail=true;
                h.source=h.output=r;
                h.actionScale={double(float(r.width)/c.width),double(float(r.height)/c.height)};
                const CaptureMapping map(capture,h,acquisition);
                const auto area=map.capturedCenters();
                const double scale=std::min(double(r.width)/capture.width,double(r.height)/capture.height);
                for (int axis:{0,1}) {
                    const int pixels=axis ? r.height : r.width, native=axis ? capture.height : capture.width;
                    const int begin=axis ? area.top : area.left, end=axis ? area.bottom : area.right;
                    for (int i=0;i<pixels;++i) {
                        const double expected=native*.5+(i+.5-pixels*.5)/scale;
                        check(std::abs(map.center(axis ? 0 : i,axis ? i : 0)[axis]-expected)<1e-9,"thumbnail sample position");
                        check((begin<=i && i<end)==(expected>=0 && expected<native),"thumbnail support");
                    }
                }
                rejects<std::invalid_argument>([&]{requireSetupGeometry(capture,h);});
                h.thumbnail=false;
                rejects<std::invalid_argument>([&]{CaptureMapping wrong(capture,h,acquisition);});
            }
        }
    }
    auto h=reference(two);
    h.thumbnail=true;
    rejects<std::invalid_argument>([&]{requireNativeReference(two,h);});
    h.source=h.output={0,0,208,117};
    h.actionScale={208./2028,117./1520};
    const auto invalid=[](PreviewRequest request) {
        rejects<std::invalid_argument>([&]{CaptureMapping wrong(two,request,Acquisition::Filmkorn2K12);});
    };
    auto bad=h; bad.output.width++; invalid(bad);
    bad=h; bad.source.left=bad.output.left=1; invalid(bad);
    bad=h; bad.project.height++; invalid(bad);
    bad=h; bad.canonical.width=bad.project.width=1920; bad.actionScale[0]=208./1920; invalid(bad);
    bad=h; bad.actionScale[0]=1; invalid(bad);
    bad=h; bad.sourceScale[1]=.5; invalid(bad);
    bad=h; bad.outputPAR=2; invalid(bad);
    bad=h; bad.progressive=false; invalid(bad);
    bad=h; bad.transformed=true; invalid(bad);
}

void acquisitionPreviews()
{
    for (auto capture : {two,four}) {
        auto qualified=setup(capture);
        qualified.input->reconstruction=scannerInput(ScannerInputPreset::Native,"audit");
        qualified.picture=Rectangle{0,0,capture.width,capture.height};
        qualified.color.fill({1,1,0});
        qualified.policy=InversionPolicy::Strict;
        qualified.output=PositiveOutput::Linear;
        auto custom=qualified;
        custom.input->acquisition=Acquisition::Other;
        custom.input->reconstruction=scannerInput(ScannerInputPreset::Custom,"other scanner","1 upstream 0 0 0 identity");
        auto declared=DecoderState{}.configure(qualified).supplyBase({1,1,1},"manual");
        auto generic=DecoderState{}.configure(custom).supplyBase({1,1,1},"manual");
        auto native=PreviewRequest::native(capture);
        auto half=PreviewRequest::native({0,0,capture.width/2,capture.height/2});
        auto proportional=native;
        proportional.source=proportional.output=half.source;
        proportional.actionScale={.5,.5};
        auto thumb=native;
        thumb.thumbnail=true;
        thumb.source=thumb.output={0,0,416,234};
        thumb.actionScale={416./capture.width,234./capture.height};
        for (auto request : {native,proportional,thumb,half}) {
            const int x=request.source.width/2,y=request.source.height/2;
            auto sample=[&](const DecoderState& state) {
                return DecoderPlan(state,request).pixel({{.5f,.5f,.5f},1},x,y).rgb[0];
            };
            check(sample(declared)==2,"qualified native, proportional, thumbnail and Half");
            if (request.canonical==half.canonical)
                rejects<std::invalid_argument>([&]{sample(generic);});
            else check(sample(generic)==2,"custom frame or thumbnail with native canonical geometry");
        }
        thumb.transformed=true;
        rejects<std::invalid_argument>([&]{DecoderPlan invalid(declared,thumb);});
        const auto wrong=capture==two ? Acquisition::Filmkorn4K12 : Acquisition::Filmkorn2K12;
        rejects<std::invalid_argument>([&]{CaptureMapping invalid(capture,native,wrong);});
    }
}

void baseReplacement()
{
    auto s=setup();
    s.input->reconstruction=scannerInput(ScannerInputPreset::Native,"audit");
    s.color.fill({1,1,0});
    s.output=PositiveOutput::Linear;
    s.picture=Rectangle{0,0,two.width,two.height};
    const auto host=reference(two);
    const auto unit=[](int,int){ return Pixel{{1,1,1},1}; };
    const auto good=DecoderState{}.configure(s).measureBase(host,{0,0,1,1},17,"audit",unit,true);
    const float f=float(1./3839);
    auto off=s;
    off.negative=false;
    DecoderInstance node;
    node.publish(node.snapshot(),good.configure(off));
    auto prior=node.snapshot();
    rejects<std::domain_error>([&]{node.publish(prior,prior->supplyBase({f,f,f},"replacement"));});
    check(node.snapshot()==prior && prior->base()->provenance=="audit","failed off-stage replacement");
    auto reopened=DecoderState::deserialize(prior->serialize());
    check(reopened.serialize()==prior->serialize() && DecoderPlan(reopened.configure(s),host).pixel(unit(0,0),0,0).rgb==RGB{1,1,1},
          "exact working lock survives re-enable and reopen");

    for (bool enabled : {false,true}) {
        auto noPicture=off;
        noPicture.negative=enabled;
        noPicture.picture.reset();
        auto setupState=good.configure(noPicture);
        rejects<std::domain_error>([&]{setupState.supplyBase({f,f,f},"bad before picture");});
        auto above=std::nextafter(f,1.f);
        auto adjacent=setupState.supplyBase({above,above,above},"threshold neighbor");
        check(!adjacent.settings().picture && adjacent.settings().negative==enabled,"validation leaves selections intact");
        (void)DecoderPlan(adjacent.configure(s),host);
        noPicture.color.fill({.01f,1,0});
        auto response=setupState.configure(noPicture);
        rejects<std::overflow_error>([&]{response.measureBase(host,{0,0,1,1},1,"finite patch with overflowing endpoint",unit,true);});
        auto clipped=setupState;
        rejects<std::domain_error>([&]{clipped.measureBase(host,{0,0,1,1},1,"at limit",
            [f](int,int){return Pixel{{f,f,f},1};},true);});
    }
    // A parseable historical Strict lock is unsuitable as a new Photographic replacement.
    auto strict=off;
    strict.policy=InversionPolicy::Strict;
    auto different=prior->configure(strict).supplyBase({f,f,f},"strict reference");
    auto imported=DecoderState::deserialize(different.configure(off).serialize());
    rejects<std::domain_error>([&]{node.publish(prior,imported);});
    check(node.snapshot()==prior,"incompatible imported replacement preserved prior snapshot");

    std::promise<void> entered,resume;
    auto release=resume.get_future();
    auto pending=std::async(std::launch::async,[&] {
        auto delayed=prior->measureBase(host,{0,0,1,1},18,"delayed",[&](int,int){
            entered.set_value(); release.wait(); return Pixel{{.5f,.5f,.5f},1};
        },true);
        rejects<std::runtime_error>([&]{node.publish(prior,delayed);});
    });
    entered.get_future().wait();
    auto replacement=prior->supplyBase({.75f,.75f,.75f},"winner");
    node.publish(prior,replacement);
    resume.set_value();
    pending.get();
    auto saved=DecoderState::deserialize(node.snapshot()->serialize());
    check(saved.base()->provenance=="winner" && prior->base()->provenance=="audit","concurrent replacement while disabled");
    auto other=off;
    other.input->acquisition=Acquisition::Filmkorn4K12;
    other.input->capture=four;
    auto dormant=DecoderState::deserialize(saved.configure(other).serialize());
    check(dormant.base()->value.geometry==two,"inactive lock retains its original capture");
    check(DecoderPlan(dormant.configure(s),host).pixel(unit(0,0),0,0).rgb==RGB{.75f,.75f,.75f},
          "restoring compatible setup reactivates saved replacement");
}

void roundedFloorBounds()
{
    const Rectangle region{1014,0,2028,1520}, picture{1500,100,1502,102};
    const auto rec=scannerInput(ScannerInputPreset::Native,"audit");
    const auto layout=flatLayout(two,region);
    FlatDiagnostics diagnostics{};
    diagnostics.validRegion=layout.normalizedRegion;
    diagnostics.fullMean=diagnostics.gridMean={1,1,1};
    FlatGainGrid grid{layout.gridWidth,layout.gridHeight,{}};
    grid.gains.assign(grid.width*grid.height,FlatGain{{1,1,1},1});

    DecoderSettings settings;
    settings.input=DecoderInput{two,rec,Acquisition::Filmkorn2K12,"audit roll"};
    settings.picture=picture;
    settings.negative=true;
    settings.flat=FlatMode::FullRGB;
    settings.output=PositiveOutput::Linear;
    settings.color.fill({1,1,0});
    const auto stage=[&] {
        auto flat=FlatField::fromGainGrid(two,rec.scannerDomain,{},diagnostics,grid);
        return DecoderState{}.configure(settings).withFlat(
            makeFlatProfile({"gain audit","synthetic","unclipped",two,region,rec},flat));
    };
    const auto full=reference(two);
    const auto half=PreviewRequest::native({0,0,two.width/2,two.height/2});
    const auto unit=[](int,int){return Pixel{{1,1,1},1};};
    const Pixel sample{{.5f,.5f,.5f},1};
    for (const float gain : {0x1p-140f,0x1p-138f}) {
        grid.gains.front()={{gain,gain,gain},gain};
        const auto initial=stage();
        for (bool picked : {true,false}) for (bool measured : {false,true}) {
            auto setup=settings;
            if (!picked) setup.picture.reset();
            const auto draft=initial.configure(setup);
            auto locked=measured ? draft.measureBase(full,picture,17,"source",unit,true)
                                 : draft.supplyBase({1,1,1},"manual");
            auto bytes=locked.serialize();
            if (gain==0x1p-140f && picked && !measured)
                check(contentDigest(bytes)=="35feb6cd94e14ed5599a1900fa89815e2d3dc8e9a11905d2c2ed7d1dea7ed387",
                      "matches the reviewer's pre-remediation v1 record");
            auto reopened=DecoderState::deserialize(bytes);
            check(reopened.serialize()==bytes && reopened.settings().picture.has_value()==picked,"reopen before picture selection");
            auto ready=reopened.configure(settings);
            const RGB expected{2,2,2};
            check(DecoderPlan(ready,full).pixel(sample,1500,100).rgb==expected,"usable picture beyond grid minimum");
            check(DecoderPlan(ready,half).pixel(sample,750,50).rgb==expected,"usable Half center beyond grid minimum");
        }

        auto corner=settings;
        corner.picture=Rectangle{0,0,1,1};
        // Make even the smallest positive binary32 floor yield a representable endpoint.
        corner.color.fill({1,0x1p-100f,0});
        if (gain==0x1p-138f) {
            auto locked=initial.configure(corner).supplyBase({1,1,1},"positive subnormal");
            check(DecoderPlan(locked,full).pixel({{0,0,0},1},0,0).rgb[0]==0x1p49f,"positive subnormal floor in picture");
        } else {
            auto fullSettings=corner;
            fullSettings.picture.reset();
            auto entire=DecoderState::fullCapture().configure(fullSettings)
                .withFlat(initial.flat()->bytes).withAnalysisArea(picture);
            rejects<std::domain_error>([&]{entire.supplyBase({1,1,1},"invalid optical exterior");});
            DecoderInstance instance;
            instance.publish(instance.snapshot(),initial.supplyBase({1,1,1},"working"));
            auto prior=instance.snapshot();
            auto candidate=prior->configure(corner);
            rejects<std::domain_error>([&]{DecoderPlan invalid(candidate,full);});
            rejects<std::domain_error>([&]{instance.publish(prior,candidate.supplyBase({1,1,1},"replacement"));});
            rejects<std::domain_error>([&]{instance.publish(prior,candidate.measureBase(full,picture,17,"replacement",unit,true));});
            check(instance.snapshot()==prior && DecoderPlan(*prior,full).pixel(sample,1500,100).rgb[0]==2,
                  "in-picture zero preserves the working calibration");
        }
    }

    // Column 38 is centered at native x=304.9921875. Both native centers in the
    // picture clear zero. The intervening Half center at x=305 rounds to zero.
    for (int y=0;y<grid.height;++y) for (int x=37;x<=39;++x) {
        const float gain=x==38 ? 0x1p-140f : 0x1p-133f;
        grid.gains[y*grid.width+x]={{gain,gain,gain},gain};
    }
    settings.picture=Rectangle{304,100,306,102};
    settings.color.fill({1,0x1p-100f,0});
    auto nativeOnly=stage().supplyBase({1,1,1},"native centers");
    (void)DecoderPlan(nativeOnly,full);
    auto entireSettings=settings;
    entireSettings.picture.reset();
    auto entire=DecoderState::fullCapture().configure(entireSettings).withFlat(nativeOnly.flat()->bytes);
    rejects<std::domain_error>([&]{entire.supplyBase({1,1,1},"invalid reduced-preview center");});
    rejects<std::domain_error>([&]{DecoderPlan invalid(nativeOnly,half);});
}

void thumbnailFloor()
{
    // At 256 × 192 one thumbnail center lands closer to the gain peak
    // than any native center. Only that preview reaches the film base.
    auto s=setup();
    s.picture.reset();
    const auto rec=s.input->reconstruction=scannerInput(ScannerInputPreset::Native,"peak");
    s.flat=FlatMode::FullRGB;
    s.output=PositiveOutput::Linear;
    s.model=FilmCurve::StraightLine;
    s.color.fill({1,1,0});
    const Rectangle region{0,0,two.width,two.height};
    const auto layout=flatLayout(two,region);
    FlatDiagnostics diagnostics{};
    diagnostics.validRegion=layout.normalizedRegion;
    diagnostics.fullMean=diagnostics.gridMean={1,1,1};
    FlatGainGrid grid{layout.gridWidth,layout.gridHeight,{}};
    check(grid.width==256 && grid.height==192,"gain peak fixture layout");
    grid.gains.assign(grid.width*grid.height,FlatGain{{1,1,1},1});
    grid.gains[96*grid.width+63]={{2,2,2},2};
    grid.gains[96*grid.width+100]={{2.f/3,2.f/3,2.f/3},2.f/3};
    auto flat=FlatField::fromGainGrid(two,rec.scannerDomain,{},diagnostics,grid);
    auto draft=DecoderState::fullCapture().configure(s).withFlat(
        makeFlatProfile({"peak","test","unclipped",two,region,rec},flat));
    constexpr float b=1.98f/3839.f;
    const auto bytes=draft.supplyBase({b,b,b},"borderline").serialize();
    const auto state=DecoderState::deserialize(bytes);
    const auto native=PreviewRequest::native(two);
    const auto thumb=[&](int w,int h) {
        auto host=native;
        host.source=host.output={0,0,w,h};
        host.actionScale={double(w)/two.width,double(h)/two.height};
        host.thumbnail=true;
        return host;
    };
    const Pixel black{{0,0,0},1};
    const auto before=DecoderPlan(state,native).pixel(black,503,763);
    (void)DecoderPlan(state,thumb(208,117));
    const auto peak=thumb(256,192);
    rejects<std::domain_error>([&]{DecoderPlan invalid(state,peak);});
    (void)DecoderPlan(state,thumb(416,234));
    check(state.serialize()==bytes && DecoderPlan(state,native).pixel(black,503,763).rgb==before.rgb,
          "failed thumbnail changed the saved calibration or native response");
    (void)DecoderPlan(draft.supplyBase({1,1,1},"control"),peak);
}

void stateTests(const DecoderState& initial,const std::string& flatBytes,const std::filesystem::path& dir)
{
    check(DecoderState{}.serialize()==read(dir/"empty.bin"),"external golden v1 record");
    auto s=setup(); s.flat=FlatMode::FullRGB; s.output=PositiveOutput::Linear;
    auto active=initial.configure(s);
    // Hand-computed upper-left plateau: red gain 4/3, green 2/3, blue 8/7.
    auto measured=active.measureBase(reference(two),{100,170,102,171},23,"unexposed patch",
        [](int x,int){return Pixel{{x==100?.25f:.5f,.5f,.75f},1};},true);
    const auto& b=measured.base()->value;
    const auto raw=[&](float v,float q){return float(float(v*s.input->reconstruction.scale)*double(float(1./q)));};
    check(b.rgb[0]==float((double(raw(.25f,.75f))+raw(.5f,.75f))*.5)
          && b.rgb[1]==raw(.5f,1.5f) && b.rgb[2]==raw(.75f,.875f),"corrected measurable base");
    check(b.measurementTime==23 && b.measured->left==100 && measured.flat()->bytes==flatBytes,"lock provenance and v1 bytes");
    const auto bytes=measured.serialize();
    check(bytes==read(dir/"measured.bin"),"external golden measured record with embedded flat");
    for (const char* name : {"flag.bin","mode.bin","trailing.bin","length.bin"})
        rejects<std::invalid_argument>([&]{DecoderState::deserialize(read(dir/name));});
    DecoderInstance imported;
    imported.publish(imported.snapshot(),measured);
    const auto working=imported.snapshot();
    for (auto file : {"false-geometry.bin","oversized-patch.bin","stale-large.bin"}) {
        rejects<std::invalid_argument>([&]{imported.publish(working,DecoderState::deserialize(read(dir/file)));});
        check(imported.snapshot()==working,"valid-checksum impossible lock cannot replace working record");
    }
    const auto deferred=DecoderState::deserialize(read(dir/"stale-geometry.bin"));
    rejects<std::invalid_argument>([&]{deferred.configure(measured.settings());});
    const auto limitBytes=read(dir/"limit-patch.bin");
    check(DecoderState::deserialize(limitBytes).serialize()==limitBytes,"inclusive nonsquare patch area cap");
    auto unitySettings=measured.settings(); unitySettings.flat=FlatMode::Bypass;
    auto noFlat=measured.configure(unitySettings);
    for (const int height:{511,512,513}) {
        const int n=513*height;
        auto nativePixel=[&](int x,int y) {
            int rank=y*513+x;
            return Pixel{{float(rank+1)/n+.1f,float(n-rank)/n+.1f,rank<n/2?.25f:.5f},1};
        };
        auto large=noFlat.measureBase(reference(two),{0,0,513,height},17,"all samples",nativePixel,true);
        const auto lower=nativePixel(((n-1)/2)%513,((n-1)/2)/513).rgb;
        const auto upper=nativePixel((n/2)%513,(n/2)/513).rgb;
        for (int c=0;c<3;++c)
            check(large.base()->value.rgb[c]==float((double(raw(lower[c],1))+raw(upper[c],1))*.5),
                  "exact full-patch median with independent central ranks");
        check(DecoderState::deserialize(large.serialize()).serialize()==large.serialize(),"large patch persistence");
    }
    rejects<std::domain_error>([&]{ noFlat.measureBase(reference(two),{0,0,513,512},17,"bad last pixel",
        [](int x,int y){return Pixel{{x==512&&y==511 ? 0.f : 1.f,1,1},1};},true);});
    auto restored=DecoderState::deserialize(bytes);
    check(bytes==restored.serialize() && restored.baseDependency()==b.inputKey,"saved active dependencies");
    const auto host=reference(two);
    const Pixel sample{{.19f,.32f,.11f},1};
    const auto original=DecoderPlan(measured,host).pixel(sample,1013,759);
    check(DecoderPlan(restored,host).pixel(sample,1013,759).rgb==original.rgb,"independent reopened render");
    // Interpolate at fractional native coordinates on a padded thumbnail, independently of native pixel rounding.
    auto thumb=host; thumb.source=thumb.output={0,0,576,324}; thumb.thumbnail=true;
    thumb.actionScale={576./2028,324./1520};
    s.negative=false;
    auto neverRead=[](int,int)->Pixel { throw std::logic_error("Preview reference callback executed"); };
    auto half=reference({0,0,1014,760});
    for (const auto& preview : {thumb,half,PreviewRequest::native(two)}) {
        rejects<std::invalid_argument>([&]{active.measureBase(preview,{0,0,1,1},2,"bad",neverRead,true);});
        rejects<std::invalid_argument>([&]{active.measureFlat(preview,initial.flat()->profile.config,neverRead,{},true);});
    }
    auto fp=DecoderPlan(initial.configure(s),thumb);
    const auto xy=CaptureMapping(two,thumb,Acquisition::Filmkorn2K12).center(287,161);
    const double u=xy[0]*256/2028-.5-127;
    const double wanted=float(sample.rgb[0]*s.input->reconstruction.scale)*
        ((1-u)*double(float(4./3))+u*double(float(.8)));
    check(same(fp.pixel(sample,287,161).rgb[0],float(wanted)),"thumbnail fractional flat sampling");
    check(fp.pixel(sample,0,0).rgb==sample.rgb,"padding in flat-only output");
    // A global maximum of the blue gain falls outside this right-hand picture.
    auto small=s;
    small.negative=true; small.picture=Rectangle{1500,100,1510,110};
    auto limited=initial.configure(small).supplyBase({.5f,.5f,float(1./3839)}, "bounded flat area");
    check(std::isfinite(DecoderPlan(limited,host).pixel({{0,0,0},1},1500,100).rgb[2]),"local range refinement");
    auto setupWithoutPicture=small;
    setupWithoutPicture.negative=false;
    setupWithoutPicture.picture.reset();
    auto early=initial.configure(setupWithoutPicture).supplyBase(limited.base()->value.rgb,"before locking picture");
    (void)DecoderPlan(early.configure(small),host);
    small.picture=Rectangle{100,100,110,110};
    rejects<std::domain_error>([&]{DecoderPlan invalid(limited.configure(small),host);});
    small.negative=false;
    rejects<std::domain_error>([&]{initial.configure(small).supplyBase(limited.base()->value.rgb,"invalid for locked picture");});
    // The patch clears its local floor on the right, but its corrected median
    // would be below the floor in the locked left-hand picture.
    DecoderInstance measuring;
    measuring.publish(measuring.snapshot(),measured.configure(small));
    const auto workingFlat=measuring.snapshot();
    const float decoded=float(1.05/3839/small.input->reconstruction.scale);
    const auto patchRead=[decoded](int,int){return Pixel{{decoded,decoded,decoded},1};};
    const Rectangle patch{1500,100,1501,101};
    auto rightPicture=small;
    rightPicture.picture=patch;
    (void)workingFlat->configure(rightPicture).measureBase(host,patch,19,"local control",patchRead,true);
    rejects<std::domain_error>([&]{
        measuring.publish(workingFlat,workingFlat->measureBase(host,patch,19,"locally measurable",patchRead,true));
    });
    check(measuring.snapshot()==workingFlat,"failed measured replacement while negative is off");
    auto restoredPicture=small;
    restoredPicture.negative=true;
    (void)DecoderPlan(DecoderState::deserialize(workingFlat->serialize()).configure(restoredPicture),host);
    auto badPixel=sample;badPixel.rgb[1]=INFINITY;
    rejects<std::domain_error>([&]{DecoderPlan(measured,host).pixel(badPixel,0,0);});
    s.negative=true; s.flat=FlatMode::BrightnessOnly;
    rejects<std::invalid_argument>([&]{DecoderPlan stale(measured.configure(s),host);});
    s.flat=FlatMode::Bypass;
    rejects<std::invalid_argument>([&]{DecoderPlan stale(measured.configure(s),host);});
    s.flat=FlatMode::FullRGB; s.input->roll="different roll";
    auto stale=DecoderState::deserialize(measured.configure(s).serialize());
    rejects<std::invalid_argument>([&]{DecoderPlan bad(stale,host);});
    s.input->roll="roll A";s.picture=Rectangle{50,50,1600,1300};s.output=PositiveOutput::Intermediate;
    s.model=FilmCurve::CalibratedToe;s.color[0].gamma=.9f;
    check(stale.configure(s).baseDependency()==b.inputKey,"restore exact dependency after response and picture edits");
    (void)DecoderPlan(stale.configure(s),host);
    DecoderInstance instance,independent;
    auto empty=instance.snapshot();
    instance.publish(empty,measured);
    auto frozen=instance.snapshot();
    auto before=DecoderPlan(*frozen,host);
    auto corrupt=flatBytes; corrupt.back()^=1;
    rejects<std::invalid_argument>([&]{instance.publish(frozen,frozen->withFlat(corrupt));});
    rejects<std::domain_error>([&]{instance.publish(frozen,frozen->measureBase(host,{0,0,1,1},2,"bad",
        [](int,int){return Pixel{};},true));});
    rejects<std::invalid_argument>([&]{instance.publish(frozen,frozen->measureBase(host,{0,0,1,1},2,"bad",
        [](int,int){return Pixel{};},false));});
    auto bad=bytes;bad[bad.size()-2]^=1;
    rejects<std::invalid_argument>([&]{instance.publish(frozen,DecoderState::deserialize(bad));});
    for (auto damaged:{bytes.substr(0,20),bytes+"x",std::string("FILMKORN_DECODER 2\n")+bytes.substr(19)})
        rejects<std::invalid_argument>([&]{DecoderState::deserialize(damaged);});
    check(instance.snapshot()==frozen && !independent.snapshot()->base(),"failed replacement retains previous lock");
    instance.publish(frozen,measured.configure(s));
    rejects<std::runtime_error>([&]{instance.publish(frozen,restored);});
    check(before.pixel(sample,1013,759).rgb==original.rgb,"old action snapshot survived publication");
    auto changed=initial.flat()->profile.config;
    changed.acquisition="another valid reference";
    auto replaced=measured.withFlat(makeFlatProfile(changed,initial.flat()->profile.flat));
    check(replaced.baseDependency()!=b.inputKey,"different flat identity invalidates the base");
    rejects<std::invalid_argument>([&]{DecoderPlan stalePlan(replaced,host);});
    check(DecoderPlan(replaced.withFlat(flatBytes),host).pixel(sample,1013,759).rgb==original.rgb,"restored flat identity");
    auto changedInput=measured.settings();
    changedInput.input->reconstruction.scannerDomain.scannerSetup="another scanner";
    changedInput.input->reconstruction.scannerDomain.gainExposureConvention="another scanner";
    rejects<std::invalid_argument>([&]{DecoderPlan wrong(measured.configure(changedInput),host);});
    auto prior=instance.snapshot();
    std::atomic<int> winners{0}, conflicts{0};
    auto publish=[&] {
        try { instance.publish(prior,restored); ++winners; }
        catch (const std::runtime_error&) { ++conflicts; }
    };
    std::thread a(publish),second(publish);
    a.join(); second.join();
    check(winners==1 && conflicts==1 && !independent.snapshot()->flat(),"concurrent snapshot publication");
    const auto legacy=encodeFilmBase(b);
    check(encodeFilmBase(decodeFilmBase(legacy))==legacy,"v1 film base can still round trip");
    rejects<std::invalid_argument>([&]{DecoderState::deserialize(flatBytes);});
    rejects<std::invalid_argument>([&]{DecoderState::deserialize(legacy);});
}

void customAndTransfer()
{
    auto s=setup(); s.input->acquisition=Acquisition::Other;s.input->capture={0,0,4,3};s.picture=Rectangle{0,0,4,3};
    s.input->reconstruction=scannerInput(ScannerInputPreset::Custom,"custom","0.5 subtract .125 .25 .5 matrix 2 -1 0 0 1 0 0 0 .5");
    s.policy=InversionPolicy::Strict;s.output=PositiveOutput::Linear;s.color.fill({1,1,0});
    auto state=DecoderState{}.configure(s);
    FlatProfileConfig cfg{"test","frame 2","unclipped",s.input->capture,*s.picture,s.input->reconstruction};
    auto uniform=[](int,int){return Pixel{{.875f,.75f,1.5f},.6f};};
    const auto host=reference(s.input->capture);
    auto flat=state.measureFlat(host,cfg,uniform,{},true);
    s.flat=FlatMode::FullRGB;
    auto ready=flat.configure(s).measureBase(host,{0,0,3,2},10,"measured",uniform,true);
    check(ready.base()->value.rgb==RGB{.5f,.25f,.25f},"custom reconstruction exactly once");
    check(DecoderPlan(ready,host).pixel(uniform(0,0),1,1).rgb==RGB{1,1,1},"custom base exactly once");
    rejects<std::domain_error>([&]{ready.measureFlat(host,cfg,[](int,int){return Pixel{};},{},true);});
    rejects<std::overflow_error>([&]{
        auto overflowSettings=s;
        overflowSettings.input->reconstruction.scale=8;
        overflowSettings.flat=FlatMode::Bypass;
        auto overflow=state.configure(overflowSettings).supplyBase({1,1,1},"custom base");
        DecoderPlan(overflow,host).pixel({{std::numeric_limits<float>::max(),1,1},1},0,0);
    });
    s.policy=InversionPolicy::Photographic;
    rejects<std::invalid_argument>([&]{DecoderPlan bad(ready.configure(s),host);});
    for (float v : {-.125f,-.01f,-1e-8f,-0.f,0.f,.00262409f,.18f,1.f,65520.f,4618442752.f}) {
        const float u=decodeIntermediate(encodeIntermediate(v));
        check(near(u,v) && std::signbit(u)==std::signbit(v),"DI extended signed round trip");
    }
    const float largest=std::numeric_limits<float>::max();
    check(near(decodeIntermediate(encodeIntermediate(largest)),largest),"maximum positive master");
    rejects<std::overflow_error>([]{encodeIntermediate(-std::numeric_limits<float>::max());});
    rejects<std::overflow_error>([]{decodeIntermediate(15);});
    rejects<std::domain_error>([]{encodeIntermediate(NAN);});
}
}

int main(int argc,char** argv)
{
    try {
        check(argc==2,"fixture directory required");
        const std::filesystem::path dir=argv[1];
        const auto bytes=read(dir/"flat.cpf");
        const auto initial=DecoderState{}.configure(setup()).withFlat(bytes);
        matrix(dir,initial); boundaries(); geometry(); thumbnailGeometry(); acquisitionPreviews(); baseReplacement(); roundedFloorBounds(); thumbnailFloor(); stateTests(initial,bytes,dir); customAndTransfer();
        std::cout<<"Combined numerical, geometry, state and wire fixtures passed\n";
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
