// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "precision.hpp"
#include <boost/multiprecision/cpp_bin_float.hpp>
#include <limits>
#include <stdexcept>

namespace cineprint {
namespace {
namespace mp = boost::multiprecision;
// Six binary32 products span fewer than 560 significant bits, and the final
// binary32 scale adds at most 24. This also leaves guard bits for density logs.
using Wide = mp::number<mp::cpp_bin_float<640, mp::digit_base_2>>;

float narrow(const Wide& value)
{
    if (abs(value) > std::numeric_limits<float>::max())
        throw std::overflow_error("result is outside the finite float32 range");
    return static_cast<float>(value);
}
}

float reconstructRow(const RGB& decoded, const RGB& black, const RGB& coefficients, float scale)
{
    // A conservative binary64 forward-error enclosure certifies the cheap
    // path only if both endpoints round to exactly the same binary32 result.
    double approx = 0, magnitude = 0;
    for (int c = 0; c < 3; ++c) {
        const double a = double(coefficients[c])*decoded[c];
        const double b = double(coefficients[c])*black[c];
        approx += a-b;
        magnitude += std::abs(a)+std::abs(b);
    }
    approx *= scale;
    const double error = 16 * std::numeric_limits<double>::epsilon() * magnitude * scale;
    const double lo = approx-error, hi = approx+error;
    if (lo >= -std::numeric_limits<float>::max() && hi <= std::numeric_limits<float>::max()
        && std::signbit(lo) == std::signbit(hi) && float(lo) == float(hi)) return float(lo);

    Wide sum = 0;
    for (int c = 0; c < 3; ++c)
        sum += coefficients[c] * (Wide(decoded[c]) - black[c]);
    return narrow(sum * scale);
}

float preciseInverse(const RGB& base, const RGB& signal, const RGB& weights,
                     ChannelCurve curve, FilmCurve model)
{
    Wide sum = 0, total = 0, numerator = 1, denominator = 1;
    float firstWeight = 0;
    bool equal = true;
    for (int c = 0; c < 3; ++c) {
        if (weights[c] == 0) continue;
        if (firstWeight == 0) firstWeight = weights[c];
        equal &= weights[c] == firstWeight;
        numerator *= base[c];
        denominator *= signal[c];
        total += weights[c];
    }
    if (equal) {
        // Both products are exact. Combine before taking a logarithm so
        // reciprocal transmissions give an exact zero, in any channel order.
        const Wide power = firstWeight / (curve.gamma * total);
        if (power == 1) {
            const Wide n = model == FilmCurve::StraightLine ? numerator : numerator-denominator;
            return narrow(curve.scale * n / denominator);
        }
        // Small integer powers of the exact products also admit an algebraic
        // comparison at the upper boundary (independent of log/exp rounding).
        if (power <= 8 && power == floor(power)) {
            const int n = static_cast<int>(power);
            const Wide b = pow(numerator,n), s = pow(denominator,n);
            return narrow(curve.scale * (model == FilmCurve::StraightLine ? b : b-s) / s);
        }
        sum = firstWeight * log(numerator / denominator);
    } else {
        for (int c = 0; c < 3; ++c)
            if (weights[c] != 0)
                sum += weights[c] * log(Wide(base[c]) / signal[c]);
    }
    const Wide exponent = sum / (total * curve.gamma);
    // For every binary32 K these branches are already beyond representability.
    if (exponent > 256) throw std::overflow_error("film inverse exceeds float32 range");
    if (exponent < -256) return model == FilmCurve::StraightLine ? 0.f : -curve.scale;
    return narrow(curve.scale * (model == FilmCurve::StraightLine ? exp(exponent) : expm1(exponent)));
}
}
