// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "decoder.hpp"

namespace cineprint {
using AreaRGB=std::array<double,3>;
using Edges=std::array<double,4>;
std::optional<RGB> rollBalance(const std::vector<AreaRGB>& patches,const std::vector<AreaRGB>& grid);
std::optional<float> areaBrightness(const DecoderPlan&,const NativeReference&,Geometry,Rectangle);
std::optional<RGB> areaBalance(const DecoderPlan&,const NativeReference&,Geometry,const CaptureMapping&);
}
