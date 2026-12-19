// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include <cfenv>
#include <cmath>
#include <limits>

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);

int main()
{
    volatile float nan = std::numeric_limits<float>::quiet_NaN();
    volatile float infinity = std::numeric_limits<float>::infinity();
    volatile float negative_zero = -0.0f;
    volatile float minNormal = std::numeric_limits<float>::min();
    volatile float subnormal = std::numeric_limits<float>::denorm_min();
    volatile double halfway = 1.0 + std::ldexp(1.0,-24);
    if (std::fegetround() != FE_TONEAREST || float(halfway) != 1.f ||
        minNormal * .5f == 0 || subnormal * 2.f == 0) return 1;
    return std::isnan(nan) && !std::isfinite(infinity) && std::signbit(negative_zero) ? 0 : 1;
}
