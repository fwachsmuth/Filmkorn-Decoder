// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace cineprint;
namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void reject(F operation) {
    try { operation(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid raster or reference accepted");
}

DecoderSettings setup(Geometry g) {
    DecoderSettings s;
    s.input=DecoderInput{g,scannerInput(ScannerInputPreset::Native,"Linear fixture"),Acquisition::Other,"Roll"};
    s.output=PositiveOutput::Linear;
    s.policy=InversionPolicy::Strict;
    s.color.fill({1,1,0});
    return s;
}

void limits() {
    constexpr int high=std::numeric_limits<int>::max(),low=std::numeric_limits<int>::min();
    for (auto g:{Geometry{0,0,6000,4001}, {0,0,4001,6000}, {0,0,8193,1000}, {0,0,1,8193},
                 {0,0,0,10}, {0,0,10,-1}, {0,0,high,high}, {0,0,low,low}, {1,0,10,10}, {0,-1,10,10}}) {
        require(!supportedRaster(g),"capture limits");
        reject([&]{DecoderState::fullCapture().configure(setup(g));});
        reject([&]{CaptureMapping invalid(g,PreviewRequest::native(g));});
        reject([&]{encodeFilmBase({g,{1,1,1},"key"});});
    }
    const Geometry narrow{0,0,8192,1};
    const auto state=DecoderState::fullCapture().configure(setup(narrow));
    require(DecoderState::deserialize(state.serialize()).settings().input->capture==narrow,"narrow legacy");
    reject([&]{automaticFlatRegion(narrow,state.settings().input->reconstruction,
                                   {[](int,int){return Pixel{{1,1,1},1};}});});
    reject([]{decodeUpstreamFlatBinding(std::string(64,'a')+" 6000 4001");});
    reject([]{decodeFilmBase("CINEPRINT_BASE_1 6000 4001 1 1 1 0 \"key\"");});
}

void previewGeometry() {
    const Geometry full{0,0,6000,4000};
    for (int divisor:{1,2,4}) {
        const Geometry g{0,0,full.width/divisor,full.height/divisor};
        auto host=PreviewRequest::native(g);
        const CaptureMapping mapping(full,host);
        require(mapping.center(0,0)==std::array<double,2>{.5*divisor,.5*divisor},"preview center");
        require(mapping.center(g.width-1,g.height-1)==std::array<double,2>{6000-.5*divisor,4000-.5*divisor},
                "preview extent");
        if (divisor!=1) reject([&]{requireSetupGeometry(full,host);});
        for (auto r:{Geometry{0,0,184,92},{0,0,576,324},{0,0,286,192}}) {
            host.source=host.output=r;
            host.thumbnail=true;
            host.actionScale={double(float(r.width)/g.width),double(float(r.height)/g.height)};
            const CaptureMapping thumb(full,host);
            const auto area=thumb.capturedCenters();
            const int dx=r.width==184?23:r.width==576?45:0;
            const int dy=r.width==286?1:0;
            require(area.left==dx && area.right==r.width-dx && area.top==dy && area.bottom==r.height-dy,
                    "thumbnail padding");
            const auto center=thumb.center(dx,dy);
            require(center[0]>=0 && center[1]>=0,"padded center");
            reject([&]{requireSetupGeometry(full,host);});
            host.thumbnail=false;
            reject([&]{CaptureMapping invalid(full,host);});
        }
    }
    const Geometry odd{0,0,5001,3333};
    auto h=PreviewRequest::native(odd);
    h.output=h.source={0,0,2500,1666};
    h.actionScale={.5,.5};
    reject([&]{CaptureMapping invalid(odd,h);});
    reject([&]{CaptureMapping invalid(full,PreviewRequest::native({0,0,2028,1520}));});
    reject([&]{CaptureMapping invalid({0,0,4000,6000},PreviewRequest::native({0,0,2000,3000}));});
}

void fieldReplay(const DecoderState& state,const PreviewRequest& host,const NativeReference& grain) {
    const auto g=host.source;
    const auto& scanner=state.settings().input->reconstruction;
    const NativeReference aperture{[=](int x,int y) {
        const double u=(x+.5)/g.width,v=(y+.5)/g.height;
        if (u<.1 || u>.9 || v<.15 || v>.85) return Pixel{{.0001f,.0001f,.0001f},1};
        return Pixel{{float(.4+.2*u),float(.6-.2*v),float(.5+.1*(u-v))},1};
    },{},true};
    const auto gate=state.acquireEmptyGate(host,{"Gradient","Gate","",g,{},scanner},aperture,true);
    const auto& map=gate.flat()->profile.flat;
    const auto a=gate.flat()->profile.config.region;
    require(a.left>=g.width/10 && a.right<=g.width*9/10 &&
            a.top>=g.height*15/100 && a.bottom<=g.height*85/100,"holder in measured gate");
    auto layout=flatLayout(g,a);
    require(std::max(layout.analysisWidth,layout.analysisHeight)==512 &&
            std::max(layout.gridWidth,layout.gridHeight)==256,"flat baseline");
    const auto gains=map.gainsAt(.3*g.width,.6*g.height,FlatMode::FullRGB);
    std::cout<<"Gate "<<double(a.left)/g.width<<' '<<double(a.top)/g.height<<' '
             <<double(a.right)/g.width<<' '<<double(a.bottom)/g.height<<" gains "
             <<gains[0]<<' '<<gains[1]<<' '<<gains[2]<<'\n';
    const auto locked=state.withFlat(gate.flat()->bytes);
    const auto& pair=*locked.reference();
    const auto r=*pair.raw.value.measured;
    std::array<std::vector<double>,3> channels;
    for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) {
        const auto scale=map.gainsAt(x+.5,y+.5,FlatMode::FullRGB);
        const auto rgb=grain.pixel(x,y).rgb;
        for (int c=0;c<3;++c) channels[c].push_back(float(double(rgb[c])*scale[c]));
    }
    const auto reopened=DecoderState::deserialize(locked.serialize());
    for (int c=0;c<3;++c) {
        auto& v=channels[c];
        std::sort(v.begin(),v.end());
        const float expected=float(.5*(v[(v.size()-1)/2]+v[v.size()/2]));
        require((*reopened.reference()->corrected)[c]==expected,"sample-wise spatial replay");
    }
}

void clipping() {
    const Geometry g{0,0,338,226};
    const Rectangle r{90,50,190,150};
    auto h=PreviewRequest::native(g);
    h.verifiedFullQuality=true;
    const auto state=DecoderState::fullCapture().configure(setup(g));
    NativeReference f{[](int,int){return Pixel{{.4f,.3f,.2f},1};}};
    reject([&]{state.measureRegion(h,f,r,1,"unknown");});
    f.clipped.resize(g.width*g.height);
    f.clipped[0][0]=true;
    auto edge=state.measureRegion(h,f,r,1,"outside");
    require(edge.reference()->clipping==ClipEvidence::SensorFlags,"gate-edge flags");
    for (int width:{1,8,100}) {
        for (int y=r.top;y<r.top+width;++y) for (int x=r.left;x<r.left+width;++x)
            f.clipped[y*g.width+x][0]=true;
        try {
            edge.measureRegion(h,f,r,1,"red");
            throw std::runtime_error("red clipping hidden by regional median");
        } catch (const std::domain_error&) {}
    }
    h.verifiedFullQuality=false;
    reject([&]{edge.measureRegion(h,{f.read,{},true},r,1,"proxy");});
}

void automaticFootprint() {
    const auto fresh=[](Geometry g) {
        return DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(setup(g));
    };
    const NativeReference film{[](int,int){return Pixel{{.25f,.2f,.15f},1};},{},true};
    auto host=PreviewRequest::native({0,0,4326,3200});
    host.verifiedFullQuality=true;
    const auto automatic=fresh(host.source).analyzeFilm(host,film,0,"clear",true);
    const auto bytes=automatic.serialize();
    const std::string header="FILMKORN_DECODER 7\n";
    require(automatic.reference()->samples.size()==4096 && bytes.find(header)==0 &&
            DecoderState::deserialize(bytes).serialize()==bytes,"valid 4096-sample automatic patch");

    host=PreviewRequest::native({0,0,6000,4000});
    host.verifiedFullQuality=true;
    const auto state=fresh(host.source);
    for (int side:{64,32,1}) {
        // These are valid marked areas, but too short for five cells at 24 MP.
        // Change just the origin and digest, keeping all samples and medians valid.
        const std::string source="marked patch";
        const auto manual=state.measureRegion(host,film,{53,53,53+side,53+side},0,source).serialize();
        require(manual.find(header)==0 && DecoderState::deserialize(manual).serialize()==manual,
                "short manual patch");
        auto body=manual.substr(header.size()+65);
        const auto tag=body.find(source);
        require(tag!=std::string::npos,"missing manual provenance");
        const auto origin=tag+source.size()+2; // no analysis area, pair present
        require(body.at(origin)==char(BaseOrigin::ManualRegion),"unexpected manual origin");
        for (auto kind:{BaseOrigin::ClearFilm,BaseOrigin::EstimatedMargin,BaseOrigin::EstimatedContent}) {
            body.at(origin)=char(kind);
            reject([&]{DecoderState::deserialize(header+contentDigest(body)+"\n"+body);});
        }
    }
}

void exactPatch(const DecoderState& state,const PreviewRequest& host,const std::string& cpf) {
    const auto g=host.source;
    NativeReference grain{[=](int x,int y) {
        const float noise=float((x*293+y*719)%37-18)/16000;
        const float level=float(.29+.015*(x+.5)/g.width+.025*(y+.5)/g.height)+noise;
        return Pixel{{level,.8f*level,level*.6f},1};
    },{},true};
    const auto measured=state.analyzeFilm(host,grain,42,"grain",true);
    const auto& pair=*measured.reference();
    const auto r=*pair.raw.value.measured;
    const auto count=(r.right-r.left)*(r.bottom-r.top);
    const auto bytes=measured.serialize();
    const bool extended=std::int64_t(g.width)*g.height>4056*3040 && count>4096;
    require((bytes.find("FILMKORN_DECODER 10\n")==0)==extended,"wrong extended replay version");
    require(int(pair.samples.size())==count && pair.clipping==ClipEvidence::Confirmed,"missing native samples");
    if (std::max(g.width,g.height)>=5000)
        require(extended && count>4900,"five-cell patch cropped");
    const auto decoded=DecoderState::deserialize(bytes);
    require(decoded.serialize()==bytes,"automatic replay bytes");
    const auto corrected=decoded.withFlat(cpf).changePairedMode(FlatMode::BrightnessOnly);
    const auto again=DecoderState::deserialize(corrected.serialize());
    require(again.reference()->corrected==pair.raw.value.rgb,"constant gain replay");
    std::array<std::vector<double>,3> channels;
    for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) {
        const auto rgb=grain.pixel(x,y).rgb;
        for (int c=0;c<3;++c) channels[c].push_back(rgb[c]);
    }
    for (int c=0;c<3;++c) {
        auto& v=channels[c];
        std::sort(v.begin(),v.end());
        require(pair.raw.value.rgb[c]==float((v[(count-1)/2]+v[count/2])*.5),"full-patch float64 median");
    }
    std::cout<<"Patch "<<r.right-r.left<<"x"<<r.bottom-r.top<<", "<<bytes.size()<<" record bytes\n";
    fieldReplay(decoded,host,grain);
    if (!extended) return;
    auto s=again.settings();
    s.reversal=true;
    const auto rev=again.configure(s).suggestPoint(host,grain,43,"white",true,r)
                        .editLevels(DecoderState::LevelEdit::Accept);
    std::vector<double> levels;
    for (int j=0;j<32;++j) for (int i=0;i<32;++i) {
        const auto v=grain.pixel(r.left+(2*i+1)*(r.right-r.left)/64,
                                 r.top+(2*j+1)*(r.bottom-r.top)/64).rgb;
        levels.push_back(float((double(v[0])+v[1]+v[2])/3));
    }
    std::sort(levels.begin(),levels.end());
    require(rev.pointValue(*rev.levels().white)==float(.5*(levels[511]+levels[512])),
            "reversal median of RGB means");
    const auto wb=rev.measureScannerWhite(host,grain,44,"neutral",r);
    for (const auto& test:{rev,wb}) {
        const auto blob=test.serialize();
        const auto reopen=DecoderState::deserialize(blob);
        require(reopen.serialize()==blob && reopen.pointValue(*reopen.levels().white)==test.pointValue(*test.levels().white),
                "extended reversal or white replay");
    }
    const auto header=bytes.substr(0,bytes.find('\n')+1);
    const auto payload=bytes.substr(header.size()+65);
    const auto malformed=[&](std::string prefix,std::string body) {
        reject([&]{DecoderState::deserialize(prefix+contentDigest(body)+"\n"+body);});
    };
    auto changed=payload;
    changed.back()=9;
    malformed(header,changed);
    changed=payload;
    changed.front()=9;
    malformed(header,changed);
    malformed("FILMKORN_DECODER 7\n",payload.substr(1,payload.size()-2));
    // The raw provenance is length-prefixed just after the measured
    // rectangle and frame. Move both x edges one pixel without changing area.
    const auto tag=payload.find("grain");
    require(tag!=std::string::npos && tag>=28,"missing raw provenance");
    changed=payload;
    ++changed.at(tag-28);
    ++changed.at(tag-20);
    malformed(header,changed);
    // No corrected lock in this record. The retained count follows the
    // detected area and the four pair fields (present, origin, flags, mode).
    const auto countOffset=tag+5+1+16+4;
    changed=payload;
    changed.replace(countOffset,4,std::string(4,char(255)));
    malformed(header,changed);
    const auto manual=state.measureRegion(host,grain,r,5,"marked");
    require(manual.reference()->samples.empty(),"manual replay semantics changed");
    malformed(header,char(7)+manual.serialize().substr(std::string("FILMKORN_DECODER 7\n").size()+65)+char(10));
}

void workflow(Geometry g) {
    using Clock=std::chrono::steady_clock;
    const auto start=Clock::now();
    auto host=PreviewRequest::native(g);
    host.verifiedFullQuality=true;
    const auto s=setup(g);
    const auto state=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(s);
    const auto& scanner=s.input->reconstruction;
    FlatProfileConfig recipe{"Uniform","Synthetic","Verified",g,{0,0,g.width,g.height},scanner};
    const auto field=[](int,int){return Pixel{{.75f,.5f,.25f},1};};
    const auto measured=state.measureFlat(host,recipe,field,{},true);
    const auto& cpf=measured.flat()->bytes;
    const auto profile=parseFlatProfile(cpf);
    require(makeFlatProfile(profile.config,profile.flat)==cpf,"CPF round trip");
    const auto grid=profile.flat.gainGrid();
    require(std::max(grid.width,grid.height)==256 && !profile.flat.diagnostics().clippedFraction,"grid or clipping");
    const auto elapsed=std::chrono::duration<double>(Clock::now()-start).count();
    exactPatch(state,host,cpf);
    const Rectangle r{g.width-31,g.height-21,g.width,g.height};
    auto lock=measured.measureRegion(host,{field,{},true},r,4,"reference",FlatMode::FullRGB);
    require(lock.reference()->samples.size()==651 && lock.reference()->corrected==lock.reference()->raw.value.rgb,
            "paired native support");
    auto negative=lock.enableNegative(host,{field},4,"reference");
    require(negative.balanceOrigin()==DecoderState::BalanceOrigin::Skipped,"unqualified balance crop");
    const auto saved=negative.serialize();
    const auto restored=DecoderState::deserialize(saved);
    require(restored.serialize()==saved,"combined round trip");
    const Pixel target{{.375f,.125f,.25f},.75f};
    for (auto mode:{FlatMode::Bypass,FlatMode::FullRGB}) for (auto model:{FilmCurve::StraightLine,FilmCurve::CalibratedToe}) {
        auto response=restored.settings();
        response.flat=mode;
        response.model=model;
        const DecoderPlan plan(restored.configure(response),host);
        const auto p=plan.pixel(target,g.width-1,g.height-1);
        require(p.alpha==target.alpha,"alpha");
        for (int c=0;c<3;++c) {
            const double expected=double(response.color[c].scale)*(double(field(0,0).rgb[c])/target.rgb[c]-
                                   (model==FilmCurve::CalibratedToe?1:0));
            require(std::abs(p.rgb[c]-expected)<=1e-6+1e-5*std::abs(expected),"independent gamma-one oracle");
        }
    }
    auto config=restored.settings();
    config.negative=false;
    config.reversal=true;
    auto positive=restored.configure(config).suggestPoint(host,{field},6,"white",true,r)
                  .editLevels(DecoderState::LevelEdit::Accept);
    const auto reopened=DecoderState::deserialize(positive.serialize());
    require(reopened.serialize()==positive.serialize(),"reversal round trip");
    const auto p=DecoderPlan(reopened,host).pixel({{-.125f,1,.25f},.5f},0,0);
    require(p.rgb==RGB{-.25f,2,.5f} && p.alpha==.5f,"signed reversal");
    auto bad=host;
    bad.project.width--;
    reject([&]{restored.measureRegion(bad,{field,{},true},r,5,"wrong");});
    reject([&]{restored.withFlat(cpf.substr(0,cpf.size()-1));});
    require(restored.serialize()==saved,"failed edit damaged record");
    if (g.width==6000) {
        // Keep the checksum valid. Geometry alone must disqualify the payload.
        auto body=cpf.substr(cpf.find('\n',cpf.find('\n')+1)+1);
        body.replace(body.find("geometry 6000 4000"),18,"geometry 6000 4001");
        reject([&]{parseFlatProfile("CINEPRINT_FLAT 1\n"+contentDigest(body)+"\n"+body);});
        const auto header=saved.substr(0,saved.find('\n')+1);
        body=saved.substr(header.size()+65);
        ++body.at(5); // input flag, LE width, LE height
        reject([&]{DecoderState::deserialize(header+contentDigest(body)+"\n"+body);});
    }
    std::cout<<g.width<<"x"<<g.height<<" CPF "<<cpf.size()<<" bytes, calibration and reload "<<elapsed<<" s\n";
}
}

int main() try {
    limits();
    previewGeometry();
    clipping();
    automaticFootprint();
    for (auto g:{Geometry{0,0,2028,1520},{0,0,4056,3040},{0,0,4096,3072},{0,0,5001,3333},
                 {0,0,6000,4000},{0,0,4000,6000},{0,0,6400,3750},{0,0,8192,2929}}) workflow(g);
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
