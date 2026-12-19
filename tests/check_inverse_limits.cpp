// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "cineprint.hpp"
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace cineprint;
namespace {
constexpr float maximum = std::numeric_limits<float>::max();
ScannerSignalReconstruction scanner({"n",{"a","b","c","d"},BlackLevel::RemovedUpstream});
ScannerSample sample(float x) { return scanner.reconstruct({{x,1,1}}, "n"); }

// A single active channel tests the color and weighted-density dispatch paths.
// Compute expectations from the exact rational root supplied by the fixture.
void check(float b, float s, float gamma, float k, FilmCurve model, float expected, bool mono)
{
    ChannelCurve curve{gamma,k,0}, identity{1,1,0};
    auto base = sample(b);
    auto conversion = mono ? NegativeConversion(base,model,curve,{7,0,0})
                           : NegativeConversion(base,model,{curve,identity,identity});
    try {
        float result = conversion.invert(sample(s)).rgb[0];
        if (result == expected) return;
        std::cerr << "result=" << std::hexfloat << result << " ";
    } catch (const std::overflow_error&) {
        if (std::isinf(expected)) return;
    }
    std::cerr << std::hexfloat << "expected=" << expected << " b=" << b << " s=" << s << " gamma=" << gamma << " K=" << k << " toe=" << (model==FilmCurve::CalibratedToe) << " mono=" << mono << "\n";
    throw std::runtime_error("incorrect film inverse at float32 boundary");
}
void neighbors(float b, float s, float gamma, float k, FilmCurve model,
               double numerator, double denominator, bool mono)
{
    check(b,s,gamma,k,model,maximum,mono);
    const float lower = std::nextafter(k,0.f);
    check(b,s,gamma,lower,model,float(lower*numerator/denominator),mono);
    if (k < maximum)
        check(b,s,gamma,std::nextafter(k,maximum),model,INFINITY,mono);
    else // The next smaller transmission makes the strictly increasing response overflow.
        check(b,std::nextafter(s,0.f),gamma,k,model,INFINITY,mono);
}
}

int main()
try {
    for (bool mono : {false,true}) {
        neighbors(9.f/16,0x1p-64f,2,0x1.555554p+96f,FilmCurve::StraightLine,3.*0x1p30,1,mono);
        neighbors(9,1,2,maximum/2,FilmCurve::CalibratedToe,2,1,mono);
        neighbors(8,1,1.5f,maximum/4,FilmCurve::StraightLine,4,1,mono);
        neighbors(8,1,1.5f,0x1.555554p+126f,FilmCurve::CalibratedToe,3,1,mono);
    }
    for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
        int cases = 0;
        for (int i=1; i<=128; ++i) for (int j=1; j<=32; ++j) {
            double b=i, s=j;
            for (int g=2; g<=16; ++g) {
                b*=i;
                s*=j;
                if (b>0x1p52 || s>0x1p52) break;
                if (float(b)!=b || float(s)!=s) continue;
                int n = model == FilmCurve::StraightLine ? i : i-j;
                if (n < j) continue;
                float k = float(double(maximum)*j/n);
                if (double(k)*n != double(maximum)*j) continue;
                neighbors(float(b),float(s),float(g),k,model,n,j,false);
                ++cases;
            }
        }
        if (cases != (model == FilmCurve::StraightLine ? 5059 : 4113))
            throw std::runtime_error("incomplete exact maximum sweep");
        std::cout << cases << " ties with finite and overflowing neighbors\n";
    }
    // A subnormal relative weight moves an exact anchor to either side by
    // far less than a binary32 rounding interval. Strict overflow still wins.
    for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
        const float anchor = model == FilmCurve::StraightLine ? 1.f : 4.f;
        const auto input = sample(1);
        for (auto perturb : {.5f, 1.f, 2.f}) {
            const auto base = scanner.reconstruct({{anchor,anchor*perturb,1}},"n");
            NegativeConversion conversion(base, model, {2,maximum,0},
                {maximum,std::numeric_limits<float>::denorm_min(),0});
            try {
                const auto v = conversion.invert(input).rgb;
                if (perturb <= 1 && v[0] == maximum) continue;
            } catch (const std::overflow_error&) {
                if (perturb > 1) continue;
            }
            throw std::runtime_error("sub-ulp weighted boundary mismatch");
        }
    }
    // Unequal active weights, geometric mean of 2^2 and 2^5 with weights
    // 1:2 is 2^4. Dividing density by gamma=2 gives response 4.
    for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
        const auto base = scanner.reconstruct({{4,32,1}},"n");
        const auto input = sample(1);
        const float k = model == FilmCurve::StraightLine ? maximum/4 : 0x1.555554p+126f;
        const double n = model == FilmCurve::StraightLine ? 4 : 3;
        for (const float scale : {std::nextafter(k,0.f),k,std::nextafter(k,maximum)}) {
            NegativeConversion conversion(base,model,{2,scale,0},{1,2,0});
            try {
                const auto v = conversion.invert(input).rgb;
                if (scale<=k && v[0]==float(scale*n) && v[0]==v[1] && v[0]==v[2]) continue;
            } catch (const std::overflow_error&) {
                if (scale>k) continue;
            }
            throw std::runtime_error("weighted maximum mismatch");
        }
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
