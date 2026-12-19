// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace cineprint {

static_assert(CHAR_BIT == 8);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559
              && std::numeric_limits<float>::digits == 24);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559
              && std::numeric_limits<double>::digits == 53);

inline float checkedFloat(double value)
{
    if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max()) {
        throw std::overflow_error("result is outside the finite float32 range");
    }
    return static_cast<float>(value);
}

inline bool positiveFinite(double value)
{
    return std::isfinite(value) && value > 0;
}

}  // namespace cineprint
