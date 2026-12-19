// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "precision.hpp"
#include <boost/multiprecision/cpp_int.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

namespace cineprint {
namespace {
using boost::multiprecision::cpp_int;
using boost::multiprecision::msb;

// Positive binary32 quantities, expressed in units of the smallest subnormal.
cpp_int units(float v)
{
    std::uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    const auto exponent = bits >> 23;
    const auto fraction = bits & 0x7fffff;
    if (!exponent) return fraction;
    return cpp_int(0x800000 | fraction) << (exponent - 1);
}

struct Factor { cpp_int base, exponent; };
using Factors = std::vector<Factor>;

void append(Factors& factors, cpp_int base, cpp_int exponent)
{
    if (base > 1 && exponent != 0)
        factors.push_back({std::move(base), std::move(exponent)});
}

void ratio(Factors& factors, cpp_int n, cpp_int d, const cpp_int& exponent)
{
    cpp_int common = gcd(n, d);
    append(factors, n / common, exponent);
    append(factors, d / common, -exponent);
}

// Cancel shared divisors even when their powers differ. Each split strictly
// reduces the product of the unpowered bases. Coprime opposite sides can
// only be equal if both are empty, by unique factorization.
void cancel(Factors& factors)
{
    for (;;) {
        bool split = false;
        for (std::size_t i = 0; i < factors.size() && !split; ++i) {
            for (std::size_t j = i + 1; j < factors.size(); ++j) {
                const auto a = factors[i], b = factors[j];
                if ((a.exponent > 0) == (b.exponent > 0)) continue;
                cpp_int common = gcd(a.base, b.base);
                if (common == 1) continue;
                factors.erase(factors.begin() + j);
                factors.erase(factors.begin() + i);
                append(factors, a.base / common, a.exponent);
                append(factors, b.base / common, b.exponent);
                append(factors, common, a.exponent + b.exponent);
                split = true;
                break;
            }
        }
        if (!split) return;
    }
}

struct Bounds {
    cpp_int low = 1, high = 1, shift = 0;
};

// Both endpoints have a shared binary exponent. Round outwards using exact
// integer arithmetic after each multiply, including every repeated square.
Bounds multiply(const Bounds& a, const Bounds& b, unsigned precision)
{
    Bounds r{a.low * b.low, a.high * b.high, a.shift + b.shift};
    const unsigned bits = msb(r.high) + 1;
    if (bits > precision) {
        const unsigned drop = bits - precision;
        r.shift += drop;
        r.low >>= drop;
        r.high = ((r.high - 1) >> drop) + 1;
    }
    return r;
}

int compareScaled(const cpp_int& a, const cpp_int& sa, const cpp_int& b, const cpp_int& sb)
{
    if (a == 0 || b == 0) return a.compare(b);
    const auto ma = msb(a), mb = msb(b);
    cpp_int ea = sa + ma, eb = sb + mb;
    if (ea != eb) return ea.compare(eb);
    cpp_int na = a << (ma < mb ? mb - ma : 0);
    cpp_int nb = b << (mb < ma ? ma - mb : 0);
    return na.compare(nb);
}

std::optional<int> compareProduct(Factors factors)
{
    cancel(factors);
    if (factors.empty()) return 0;
    cpp_int common = 0;
    bool positive = false, negative = false;
    for (const auto& f : factors) {
        positive |= f.exponent > 0;
        negative |= f.exponent < 0;
        common = gcd(common, abs(f.exponent));
    }
    if (!positive || !negative) return positive ? 1 : -1;
    for (auto& f : factors) f.exponent /= common;
    for (unsigned precision : {96u, 384u, 1024u}) {
        Bounds left, right;
        for (const auto& f : factors) {
            Bounds power{f.base, f.base, 0};
            auto& out = f.exponent > 0 ? left : right;
            cpp_int exponent = abs(f.exponent);
            while (exponent != 0) {
                if (bit_test(exponent, 0)) out = multiply(out, power, precision);
                exponent >>= 1;
                if (exponent != 0) power = multiply(power, power, precision);
            }
        }
        // Equality was excluded by cancellation. Touching bounds suffice.
        if (compareScaled(left.high, left.shift, right.low, right.shift) <= 0) return -1;
        if (compareScaled(left.low, left.shift, right.high, right.shift) >= 0) return 1;
    }
    return {};
}

} // namespace

std::optional<float> inverseAtLimit(const RGB& base, const RGB& signal, const RGB& weights,
                                    ChannelCurve curve, FilmCurve model)
{
    Factors ratios;
    cpp_int total = 0;
    for (int c = 0; c < 3; ++c) {
        if (weights[c] == 0) continue;
        cpp_int w = units(weights[c]);
        ratio(ratios, units(base[c]), units(signal[c]), w << 149);
        total += w;
    }
    const cpp_int k = units(curve.scale), exponent = units(curve.gamma) * total;
    const auto compare = [&](cpp_int threshold) {
        auto factors = ratios;
        if (model == FilmCurve::CalibratedToe) threshold += k;
        ratio(factors, k, threshold, exponent);
        return compareProduct(std::move(factors));
    };
    constexpr float maximum = std::numeric_limits<float>::max();
    const cpp_int m = units(maximum);
    const auto limit = compare(m);
    if (!limit) throw std::range_error("numerically indeterminate film inverse at float32 limit");
    if (*limit > 0) throw std::overflow_error("film inverse exceeds float32 range");
    if (*limit == 0) return maximum;
    // A one-step change of an input can land exactly halfway between any
    // adjacent output codes. Round throughout the top binade using the same
    // algebraic test. Exponential bracketing keeps near-maximum cases cheap.
    const cpp_int ulp = cpp_int(1) << (104 + 149);
    constexpr unsigned last = 0x7fffff;
    const auto at = [](unsigned distance) {
        const std::uint32_t bits = 0x7f7fffff - distance;
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    unsigned low = 0, high = 0;
    for (;;) {
        // Threshold is the midpoint between distances high and high+1.
        const auto cmp = compare(m - high * ulp - (ulp >> 1));
        if (!cmp) return {}; // Already certified finite. Use ordinary finite evaluation.
        if (*cmp == 0) return at(high + (high % 2 == 0));
        if (*cmp > 0) break;
        low = high + 1;
        if (low == last) {
            const auto bottom = compare(m - last * ulp);
            if (bottom && *bottom >= 0) return at(last);
            return {};
        }
        high = std::min(last-1, 2 * high + 1);
    }
    while (low < high) {
        const unsigned mid = low + (high-low)/2;
        const auto cmp = compare(m - mid * ulp - (ulp >> 1));
        if (!cmp) return {};
        if (*cmp == 0) return at(mid + (mid % 2 == 0));
        if (*cmp > 0) high = mid;
        else low = mid + 1;
    }
    return at(low);
}
} // namespace cineprint
