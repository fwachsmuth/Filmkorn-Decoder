// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "decoder.hpp"
#include "scanner_input.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>
namespace managed_test {
using namespace cineprint;
inline DecoderState scanner(bool managed) {
    auto r=scannerInput(ScannerInputPreset::FilmkornTechnicalV1,"Filmkorn Technical RGB v1");
    if (managed) r.decodedSource=managedTechnicalV1;
    auto size=Acquisition::Filmkorn2K12;
    DecoderSettings s;
    s.input=DecoderInput{*nativeCapture(size),r,size,"Test"};
    s.output=PositiveOutput::Linear;
    s.model=FilmCurve::CalibratedToe;
    for (auto& c:s.color) c.scale=normalizationFromStops(-3.5);
    return DecoderState::fullCapture(DecoderState::FullCaptureVersion::V6).configure(s);
}
inline Pixel fixture(int x,int y) {
    constexpr float cut=.02740668f;
    const float limits[]={-0.f,0.f,.001f,-.5f,cut,std::nextafter(cut,0.f),std::nextafter(cut,1.f),
        std::numeric_limits<float>::denorm_min(),-std::numeric_limits<float>::denorm_min(),
        .125f,.5f,1.f,1.4f,4.f,5.f,9.89f,-1e30f};
    unsigned i=unsigned(y*2028+x);
    float v=i<sizeof(limits)/sizeof(*limits) ? limits[i] : float(double(i)*1.6/3082560.-.1);
    return {{v,float((i*2654435761u)>>8)*0x1p-24f,.27f},i%2?.625f:-.0f};
}
// Independent inverse written with exp and natural logs.
inline float linear(float e) {
    return float(e<=.02740668 ? e/10.44426855 : std::exp(std::log(2.)*(e/.07329248-7.))-.0075);
}
inline Pixel reference(Pixel p) {
    for(auto& c:p.rgb) c=float(double(linear(c))*.23185391f);
    return p;
}
}
