// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "decoder.hpp"
#include "scanner_input.hpp"
#include <cmath>

namespace reversal_test {
using namespace cineprint;
constexpr Geometry g{0,0,320,240};
inline PreviewRequest host() {
    auto h=PreviewRequest::native(g);
    h.verifiedFullQuality=true;
    return h;
}
inline DecoderState initial() {
    DecoderSettings s;
    s.input=DecoderInput{g,scannerInput(ScannerInputPreset::Native,"Reversal"),Acquisition::Other,"Roll"};
    s.output=PositiveOutput::Linear;
    s.reversal=true;
    return DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(s);
}
inline NativeReference uniform(float v) {
    return {[v](int,int){return Pixel{{v,v,v},1};},{},true};
}
inline NativeReference whiteReference(float scale=1) {
    return {[scale](int,int){return Pixel{{.25f*scale,.75f*scale,.5f*scale},1};},{},true};
}
inline DecoderState balanced(const DecoderState& s) {
    return s.measureScannerWhite(host(),whiteReference(),42,"leader");
}
inline Pixel whiteOracle(Pixel p) {
    p.rgb={float(2.*p.rgb[0]),float(p.rgb[1]*2./3.),p.rgb[2]};
    return p;
}
inline DecoderState points(DecoderState s) {
    using E=DecoderState::LevelEdit;
    for (bool white:{false,true})
        s=s.suggestPoint(host(),uniform(white?.625f:.125f),white?2:1,"test",white,
                         Rectangle{50,32,188,198}).editLevels(E::Accept);
    return s;
}
inline Pixel source(int x,int y) {
    return {{float(x-100)/128,float(y-20)/256,.15625f},.75f};
}
inline Pixel oracle(Pixel p,bool mono,bool encode) {
    const double m=(double(p.rgb[0])+p.rgb[1]+p.rgb[2])/3;
    for (auto& v:p.rgb) {
        const double t=((mono?m:v)-.125)/.5*2;
        v=float(!encode?t:t<=.00262409?t*10.44426855:(std::log2(t+.0075)+7)*.07329248);
    }
    return p;
}
inline Pixel gate(int x,int) {
    const float v=.8f+.2f*x/g.width;
    return {{.25f*v,.75f*v,.5f*v},1};
}
inline DecoderState flat(DecoderState s) {
    const FlatProfileConfig f{"Reversal","gate","unclipped",g,{8,8,312,232},s.settings().input->reconstruction};
    auto next=s.measureFlat(host(),f,gate,{},true);
    auto cfg=next.settings();
    cfg.flat=FlatMode::FullRGB;
    return next.configure(cfg);
}
}
