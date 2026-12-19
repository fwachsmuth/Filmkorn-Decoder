// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "scanner_input.hpp"
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace cineprint;

namespace {
constexpr Geometry full{0,0,4056,3040}, half{0,0,2028,1520}, working{0,0,2882,2160};

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F> void reject(F operation) {
    try { operation(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("Unexpected acceptance of a legacy request");
}

// Compare distances from the two frame centers in exact half-pixel units.
// All products fit in int64_t for the supported 8192-pixel axes.
void checkFit(Geometry frame, Geometry canvas) {
    // A flagged thumbnail exercises the existing Fit math on arbitrary canvases.
    auto h=PreviewRequest::native(frame);
    h.thumbnail=true;
    h.source=h.output=canvas;
    h.actionScale={double(float(canvas.width)/frame.width),double(float(canvas.height)/frame.height)};
    const CaptureMapping mapping(frame,h);
    const auto support=mapping.capturedCenters();
    const Rectangle crop{frame.width/5,frame.height/7,frame.width-frame.width/4,frame.height-frame.height/3};
    const auto matte=mapping.inward(crop);

    const bool wide=std::int64_t(frame.width)*canvas.height>=std::int64_t(frame.height)*canvas.width;
    const std::int64_t num=wide?frame.width:frame.height, den=wide?canvas.width:canvas.height;
    auto axis=[&](int direction,int length,int size,int first,int last,int lo,int hi,int begin,int end) {
        auto position=[&](int twiceIndex) { return length*den+(twiceIndex-size)*num; };
        require(0<=first && first<=last && last<=size,"Invalid support bounds");
        for (int i=0;i<size;++i) {
            const auto v=position(2*i+1);
            const auto center=direction==0?mapping.center(i,0):mapping.center(0,i);
            require(center[direction]==double(v)/(2*den),"Fit changed a pixel center");
            require((first<=i && i<last)==(0<=v && v<2*length*den),"Incorrect center membership");
        }
        // The inward matte contains only complete pixels. A tiny crop can vanish.
        for (int i=0;i<=size;++i) {
            require((i>=begin)==(position(2*i)>=2*lo*den),"Incorrect leading matte edge");
            require((i<=end)==(position(2*i)<=2*hi*den),"Incorrect trailing matte edge");
        }
    };
    axis(0,frame.width,canvas.width,support.left,support.right,crop.left,crop.right,matte.left,matte.right);
    axis(1,frame.height,canvas.height,support.top,support.bottom,crop.top,crop.bottom,matte.top,matte.bottom);
    reject([&]{requireSetupGeometry(frame,h);});
}

void framing() {
    for (auto g:{full,half,working,{0,0,1441,1080},{0,0,720,540},{0,0,3840,2160},
                 {0,0,2434,1824},{0,0,1014,760},{0,0,1,1},{0,0,8192,1},{0,0,1,8192},
                 {0,0,6000,4000},{0,0,576,324},{0,0,184,92}}) checkFit(full,g);
    checkFit(half,full);
    checkFit({0,0,4093,3079},{0,0,1009,757});
    checkFit({0,0,3079,4093},{0,0,757,1009});
    checkFit({0,0,4,4},{0,0,5,4});
    checkFit({0,0,4,4},{0,0,4,5});
    checkFit({0,0,1,1},{0,0,7,9});

    // The same canvas has different coordinates with and without a known optical frame.
    auto h=PreviewRequest::native(full);
    h.source=h.output=working;
    h.actionScale={2882./4056,2160./3040};
    h.thumbnail=true;
    const CaptureMapping known(full,h);
    require(known.center(0,0)==std::array<double,2>{17./27,19./27},"Lost fractional padding");
    const CaptureMapping unpadded(working,PreviewRequest::native(working));
    require(unpadded.center(0,0)==std::array<double,2>{.5,.5},"Custom identity changed");

    // Map a Quarter sample into a saved working map via the optical frame.
    h.source=h.output={0,0,720,540};
    h.actionScale={720./4056,540./3040};
    const auto point=CaptureMapping(full,h).center(0,0);
    require(point[1]==109./60 && point[1]*27/38==981./760,"Lost the optical frame on replay");
    auto rounded=PreviewRequest::native(working);
    rounded.source=rounded.output=h.source;
    rounded.thumbnail=true;
    rounded.actionScale={720./2882,540./2160};
    require(CaptureMapping(working,rounded).center(0,0)[1]==901./720,"Unexpected rounded fit");
}

void legacyRequests() {
    constexpr auto four=Acquisition::Filmkorn4K12, two=Acquisition::Filmkorn2K12;
    auto small=PreviewRequest::native(half);
    require(CaptureMapping(full,small,four).center(0,0)[0]==1,"Lost 4K Half");
    require(CaptureMapping(half,small,two).center(0,0)[0]==.5,"Lost 2K Full");
    reject([&]{CaptureMapping invalid(full,small,two);});
    reject([&]{requireNativeReference(half,small);});
    small.verifiedFullQuality=true;
    requireNativeReference(half,small);
    reject([&]{requireNativeReference(full,small);});
    small.thumbnail=true;
    reject([&]{requireNativeReference(half,small);});
    const auto quarter=PreviewRequest::native({0,0,1014,760});
    require(CaptureMapping(full,quarter,four).center(0,0)[0]==2,"Lost 4K Quarter");
    reject([&]{CaptureMapping invalid(full,PreviewRequest::native(working),four);});
    reject([&]{CaptureMapping invalid({0,0,4000,3000},PreviewRequest::native({0,0,2000,1500}));});
    const CaptureMapping measured({0,0,6000,4000},PreviewRequest::native({0,0,3000,2000}));
    require(measured.center(0,0)[1]==1,"Lost measured Custom preview");

    auto bad=[&](auto change) {
        auto h=PreviewRequest::native(full);
        change(h);
        reject([&]{CaptureMapping invalid(full,h,four);});
    };
    bad([](auto& h){h.transformed=true;});
    bad([](auto& h){h.progressive=false;});
    bad([](auto& h){h.sourcePAR=1.5;});
    bad([](auto& h){h.outputPAR=0;});
    bad([](auto& h){h.source.left=h.output.left=1;});
    bad([](auto& h){--h.output.height;});
    bad([](auto& h){--h.project.width;});
    bad([](auto& h){h.actionScale[0]=std::numeric_limits<double>::quiet_NaN();});
    bad([](auto& h){h.sourceScale[0]=.5;});
    bad([](auto& h){h.outputScale[1]=0;});
}

// Frozen from 72191a1. Exercise both a usable manual base and a pending roll.
void legacyRecord(Geometry g,const char* ready,const char* pending) {
    DecoderSettings s;
    s.input=DecoderInput{g,scannerInput(ScannerInputPreset::Native,"Linear"),Acquisition::Other,"Fixture"};
    s.policy=InversionPolicy::Strict;
    s.output=PositiveOutput::Linear;
    s.color.fill({1,1,0});
    using Version=DecoderState::FullCaptureVersion;
    for (auto version:{Version::V5,Version::V7}) {
        s.negative=false;
        auto state=DecoderState::fullCapture(version).configure(s).supplyBase({.5f,.25f,.125f},"Manual");
        s.negative=true;
        const auto bytes=state.configure(s).serialize();
        require(contentDigest(bytes)==(version==Version::V5?ready:pending),"Changed legacy record");
        const auto restored=DecoderState::deserialize(bytes);
        require(restored.serialize()==bytes,"Changed record on reopen");
        const auto h=PreviewRequest::native(g);
        if (version==Version::V7) {
            require(restored.pendingRollSetup(),"Lost pending state");
            reject([&]{DecoderPlan invalid(restored,h);});
        } else {
            const DecoderPlan plan(restored,h);
            for (int y:{0,g.height/2,g.height-1}) for (int x:{0,g.width/2,g.width-1}) {
                const auto p=plan.pixel({{.125f,.5f,.125f},.625f},x,y);
                require(p.rgb==RGB{4,.5f,1} && p.alpha==.625f,"Changed native linear output");
            }
        }
    }
}
}

int main() try {
    framing();
    legacyRequests();
    legacyRecord(full,"0bc8b0fa89bb966c4cd840f8303c3b8373045b976b0609710689afd6e2c2f53d",
                      "a13407d024a12e31883b7ea7160bbc30df4c07783ba6bbf9f8ed752759969776");
    legacyRecord(half,"04526fcb5604621ee5a1b8f38a7a4563351393de6e84275cac75bd98af81ad68",
                      "4d6e53fde52e2b8f8af0f79898762c01af794eac13d0827178a229b1c19066cd");
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
