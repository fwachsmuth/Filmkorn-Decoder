// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "cineprint.hpp"

namespace cineprint {

// Fixed-precision fallback for binary32 inputs at ill-conditioned boundaries.
float reconstructRow(const RGB& decoded, const RGB& black, const RGB& coefficients, float scale);
std::optional<float> inverseAtLimit(const RGB& base, const RGB& signal, const RGB& weights,
                                    ChannelCurve curve, FilmCurve model);
float preciseInverse(const RGB& base, const RGB& signal, const RGB& weights,
                     ChannelCurve curve, FilmCurve model);

}
