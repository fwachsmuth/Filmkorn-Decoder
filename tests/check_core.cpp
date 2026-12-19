// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "vector_types.hpp"
#include "cineprint.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

using namespace cineprint;
using namespace filmkorn_test;
#include "core_vectors.hpp"

const SignalDomain domain{"bench scanner + gate + lamp", "scanner RGB", "unit sensor range",
                          "fixed capture gain and normalized exposure"};
const float largest = std::numeric_limits<float>::max();
const float smallest = std::numeric_limits<float>::denorm_min();
const float nan = std::numeric_limits<float>::quiet_NaN();

RGB rgb(const Triple& values)
{
    return {float(values[0]), float(values[1]), float(values[2])};
}

ScannerSignalReconstruction native()
{
    return ScannerSignalReconstruction({"native", domain, BlackLevel::RemovedUpstream, {},
                                        std::nullopt});
}

void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template<class Error, class Function>
void rejects(const char* label, Function fn)
{
    try {
        fn();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(std::string("expected rejection: ") + label);
}

struct ErrorStats {
    int n = 0;
    double maxAbsolute = 0, maxRelative = 0, maxToleranceFraction = 0;

    void compare(double actual, double expected)
    {
        const double difference = std::abs(actual - expected);
        const double tolerance = 1e-6 + 1e-5 * std::abs(expected);
        if (!std::isfinite(actual) || difference > tolerance) {
            std::cerr << "actual " << actual << ", expected " << expected
                      << ", error " << difference << '\n';
            throw std::runtime_error("numerical tolerance exceeded");
        }
        ++n;
        maxAbsolute = std::max(maxAbsolute, difference);
        if (expected != 0) {
            maxRelative = std::max(maxRelative, difference / std::abs(expected));
        }
        maxToleranceFraction = std::max(maxToleranceFraction, difference / tolerance);
    }

    void compare(RGB actual, const Triple& expected)
    {
        for (int c = 0; c < 3; ++c) {
            compare(actual[c], expected[c]);
        }
    }

    void print(const char* group) const
    {
        std::cout << group << " n=" << n << " maxAbs=" << maxAbsolute
                  << " maxRelNonzero=" << maxRelative << " maxToleranceFraction="
                  << maxToleranceFraction << '\n';
    }
};

std::array<ChannelCurve, 3> color(float gamma, float scale, float floor = 0)
{
    const ChannelCurve curve{gamma, scale, floor};
    return {curve, curve, curve};
}

void checkReconstruction()
{
    auto identity = native();
    const auto signedHDR = identity.reconstruct({{-0.0f, -0.5f, 4}, 0.125f}, "native");
    require(std::signbit(signedHDR.pixel().rgb[0]) && signedHDR.pixel().rgb[1] == -0.5f
            && signedHDR.pixel().rgb[2] == 4 && signedHDR.pixel().alpha == 0.125f, "identity");

    const Matrix3 inverse{{{1, -0.5f, -0.125f}, {0, 1, 0.25f}, {0, 0, 1}}};
    ReconstructionSettings settings{"mixed", domain, BlackLevel::SubtractDecodedOffset,
                                    {0.25f, 0.125f, 0.5f}, inverse, 2};
    const ScannerSignalReconstruction reconstruct(settings);
    // Hand-computed forward mix of (-0.25, 1, 3)/2 plus decoded black.
    const auto result = reconstruct.reconstruct({{0.375f, 0.25f, 2}}, "mixed");
    require(result.pixel().rgb == RGB{-0.25f, 1, 3}, "inverse, offset and scale ordering");
    require(result.compatibleWith(signedHDR), "verified equivalent reconstruction paths");
    rejects<std::invalid_argument>("unmatched decoded-source identity",
        [&] { reconstruct.reconstruct({{1, 1, 1}}, "other"); });
    rejects<std::domain_error>("NaN before inverse",
        [&] { reconstruct.reconstruct({{nan, 1, 1}}, "mixed"); });
    rejects<std::overflow_error>("reconstruction overflow",
        [&] { reconstruct.reconstruct({{largest, 0, 0}}, "mixed"); });

    auto rejectSettings = [&](const char* description) {
        rejects<std::invalid_argument>(description, [&] { ScannerSignalReconstruction bad(settings); });
    };
    settings.blackLevel = BlackLevel::RemovedUpstream;
    rejectSettings("duplicate black ownership");
    settings.decodedBlack = {};
    settings.blackLevel = BlackLevel::Unspecified;
    rejectSettings("unspecified black ownership");
    settings.blackLevel = BlackLevel::RemovedUpstream;
    settings.inverse = Matrix3{};
    rejectSettings("singular matrix");
    settings.inverse = Matrix3{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1e-13f}}};
    rejectSettings("numerically singular matrix");
    (*settings.inverse)[2][2] = nan;
    rejectSettings("nonfinite matrix");
    settings.inverse.reset();
    settings.scale = 0;
    rejectSettings("zero scale");
    settings.scale = 0.5f;
    const auto rounded = ScannerSignalReconstruction(settings)
                             .reconstruct({{-smallest, smallest, 2 * smallest}}, "mixed");
    require(rounded.pixel().rgb == RGB{0, 0, smallest}
            && std::signbit(rounded.pixel().rgb[0]), "reconstruction gradual signed underflow");
    settings.scannerDomain.units.clear();
    rejectSettings("unknown output units");
}

void checkNegative()
{
    const auto reconstruction = native();
    const auto signal = [&](RGB value) { return reconstruction.reconstruct({value, 0.75f}, "native"); };
    ErrorStats straight, toe, quantized;
    const NegativeVector* worstToe = nullptr;
    int worstChannel = 0;
    double worstRelative = 0;
    float worstOutput = 0;
    for (const auto& test : negativeVectors) {
        auto curves = color(1, 1);
        for (int c = 0; c < 3; ++c) {
            curves[c].gamma = float(test.gamma[c]);
            curves[c].scale = float(test.scale[c]);
        }
        const NegativeConversion converter(signal(rgb(test.base)), test.model, curves);
        const auto output = converter.invert(signal(rgb(test.signal)));
        require(output.alpha == 0.75f, "negative alpha");
        auto& stats = test.model == FilmCurve::StraightLine ? straight : toe;
        stats.compare(output.rgb, test.expected);
        quantized.compare(output.rgb, test.quantizedExpected);
        for (int c = 0; c < 3; ++c) {
            const double expected = test.quantizedExpected[c];
            require(std::abs(output.rgb[c] - expected) <= 1e-7 * std::abs(expected),
                    "quantized-input inverse exceeds relative accuracy budget");
            if (test.model == FilmCurve::CalibratedToe && test.expected[c] != 0) {
                const double relative = std::abs(output.rgb[c] - test.expected[c])
                                        / std::abs(test.expected[c]);
                if (relative > worstRelative) {
                    worstRelative = relative;
                    worstToe = &test;
                    worstChannel = c;
                    worstOutput = output.rgb[c];
                }
            }
        }
    }
    straight.print("Straight-line forward fixtures");
    toe.print("Toe forward fixtures");
    quantized.print("Inverse oracle with quantized inputs");
    if (worstToe) {
        std::cout << std::setprecision(17) << "Worst toe sample channel=" << worstChannel
                  << " expected=" << worstToe->expected[worstChannel]
                  << " input64=" << worstToe->signal[worstChannel]
                  << " input32=" << float(worstToe->signal[worstChannel])
                  << " base32=" << float(worstToe->base[worstChannel])
                  << " quantizedOracle64=" << worstToe->quantizedExpected[worstChannel]
                  << " result=" << worstOutput << std::setprecision(6) << '\n';
    }

    const auto base = signal({0.75f, 0.5f, 0.125f});
    const NegativeConversion linear(base, FilmCurve::StraightLine, color(1, 2, 0.25f));
    const NegativeConversion anchored(base, FilmCurve::CalibratedToe, color(1, 2));
    require(linear.invert(base).rgb == RGB{2, 2, 2}, "straight-line base anchor");
    require(anchored.invert(base).rgb == RGB{0, 0, 0}, "toe base anchor");
    const auto twice = signal({1.5f, 1, 0.25f});
    require(anchored.invert(twice).rgb == RGB{-1, -1, -1}, "signed toe");
    const float aboveG = std::nextafter(0.5f, 1.0f);
    const float belowG = std::nextafter(0.5f, 0.0f);
    for (float adjacent : {aboveG, belowG}) {
        const double expected = 2 * (0.5 - adjacent) / adjacent;
        const float actual = anchored.invert(signal({0.75f, adjacent, 0.125f})).rgb[1];
        require(actual == float(expected), "near-base toe within exact float32 rounding");
    }
    const auto half = signal({0.375f, 0.25f, 0.0625f});
    const auto quarter = signal({0.1875f, 0.125f, 0.03125f});
    require(linear.invert(half).rgb == RGB{4, 4, 4}
            && linear.invert(quarter).rgb == RGB{8, 8, 8}, "exposure ratios and floor equality");
    require(anchored.invert(half).rgb == RGB{2, 2, 2}
            && anchored.invert(quarter).rgb == RGB{6, 6, 6}, "toe exposure step ratio");
    rejects<std::domain_error>("just below transmission floor", [&] {
        linear.invert(signal({0.1875f, 0.125f, std::nextafter(0.03125f, 0.0f)}));
    });
    rejects<std::domain_error>("nonpositive transmission",
        [&] { linear.invert(signal({-0.1f, 0.5f, 0.125f})); });
    rejects<std::domain_error>("known clipped positive", [&] { linear.invert(base, {false, true, false}); });
    rejects<std::invalid_argument>("zero film base", [&] {
        NegativeConversion bad(signal({0, 1, 1}), FilmCurve::StraightLine, color(1, 1));
    });
    rejects<std::invalid_argument>("zero gamma", [&] {
        NegativeConversion bad(base, FilmCurve::StraightLine, color(0, 1));
    });
    rejects<std::invalid_argument>("negative scale", [&] {
        NegativeConversion bad(base, FilmCurve::StraightLine, color(1, -1));
    });
    rejects<std::invalid_argument>("invalid floor", [&] {
        NegativeConversion bad(base, FilmCurve::StraightLine, color(1, 1, 1.01f));
    });
    rejects<std::overflow_error>("negative range overflow", [&] {
        NegativeConversion(base, FilmCurve::StraightLine, color(1, largest)).invert(half);
    });
    rejects<std::overflow_error>("toe exponent overflow", [&] {
        NegativeConversion(base, FilmCurve::CalibratedToe, color(smallest, smallest)).invert(half);
    });
    const auto tinyBase = signal({1, 1, 1});
    const auto subnormal = NegativeConversion(tinyBase, FilmCurve::StraightLine, color(1, 2 * smallest))
                               .invert(signal({2, 4, 8})).rgb;
    require(subnormal == RGB{smallest, 0, 0}, "inverse subnormal and round-to-even underflow");
    const auto negativeZero = NegativeConversion(tinyBase, FilmCurve::CalibratedToe, color(1, smallest))
                                  .invert(signal({1.25f, 1.25f, 1.25f})).rgb[0];
    require(negativeZero == 0 && std::signbit(negativeZero), "signed toe underflow");

    ErrorStats mono;
    const NegativeConversion monochrome(base, FilmCurve::StraightLine, {1, 0.5f, 0}, {1, 1, 0});
    // Weighted geometric mean transmission = sqrt((1/4) * 1) = 1/2.
    mono.compare(monochrome.invert(signal({0.1875f, 0.5f, 0}), {false, false, true}).rgb,
                 {1, 1, 1});
    const NegativeConversion achromatic(base, FilmCurve::CalibratedToe, {1, 1, 0}, {1, 2, 1});
    mono.compare(achromatic.invert(quarter).rgb, {3, 3, 3});
    mono.print("Analytical monochrome fixtures");
    rejects<std::domain_error>("participating mono clipping",
        [&] { monochrome.invert(half, {true, false, false}); });
    rejects<std::invalid_argument>("empty mono weights", [&] {
        NegativeConversion bad(base, FilmCurve::StraightLine, {1, 1, 0}, {0, 0, 0});
    });

    auto otherDomain = domain;
    otherDomain.gainExposureConvention = "changed";
    const auto other = ScannerSignalReconstruction({"native", otherDomain, BlackLevel::RemovedUpstream});
    rejects<std::invalid_argument>("mismatched exposure", [&] {
        linear.invert(other.reconstruct({{0.75f, 0.5f, 0.125f}}, "native"));
    });
}

void checkHardening()
{
    const auto recon = native();
    const auto sample = [&](RGB value) { return recon.reconstruct({value,1},"native"); };
    for (int n = -100; n <= 100; ++n) {
        const float k = std::ldexp(1.f,n);
        const float base = n < 0 ? largest : largest/k;
        const float input = n < 0 ? k : 1;
        const auto anchor = sample({base,base,base});
        const auto pixel = sample({input,input,input});
        NegativeConversion linear(anchor,FilmCurve::StraightLine,color(1,k));
        require(linear.invert(pixel).rgb[0] == largest,"exact maximum rejected");
        const float smaller = std::nextafter(input,0.f);
        rejects<std::overflow_error>("adjacent genuine overflow",[&] {
            linear.invert(sample({smaller,input,input}));
        });
        const float larger = std::nextafter(input,2*input);
        // Increasing this binary power by one binary32 ulp makes the quotient
        // exactly two output ulps below maximum, to nearest-even.
        require(linear.invert(sample({larger,input,input})).rgb[0] ==
                std::nextafter(std::nextafter(largest,0.f),0.f),"adjacent finite result");
    }
    const auto one = sample({1,1,1});
    for (float gamma : {.5f,1.f,2.f}) {
        NegativeConversion toe(one,FilmCurve::CalibratedToe,color(gamma,largest));
        if (gamma != .5f) {
            const float edge = gamma == 2 ? .25f : .5f;
            require(toe.invert(sample({edge,edge,edge})).rgb[0] == largest,"exact toe maximum");
            rejects<std::overflow_error>("true toe overflow",[&] {
                toe.invert(sample({std::nextafter(edge,0.f),edge,edge}));
            });
        }
        const float k = largest/4;
        const float edge = gamma == .5f ? .5f : gamma == 1 ? .25f : .0625f;
        NegativeConversion inverse(one,FilmCurve::StraightLine,color(gamma,k));
        require(inverse.invert(sample({edge,edge,edge})).rgb[0] == largest,"nonunit gamma maximum");
    }
    for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
        const auto dense = sample({1.f/256,1.f/256,1.f/256});
        rejects<std::overflow_error>("low gamma color genuine overflow",[&] {
            NegativeConversion(one,model,color(.05f,1)).invert(dense);
        });
        rejects<std::overflow_error>("low gamma mono genuine overflow",[&] {
            NegativeConversion(one,model,{.05f,1,0},{1,1,1}).invert(dense);
        });
    }
    for (const auto& test : monoFixtures) {
        const auto target = sample(rgb(test.signal));
        for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
            const ChannelCurve curve{float(test.gamma),1,0};
            NegativeConversion converter(one,model,curve,rgb(test.weights));
            const float expected = float(model == FilmCurve::StraightLine ? test.straight : test.toe);
            require(converter.invert(target).rgb == RGB{expected,expected,expected},
                    "decimal monochrome cancellation fixture");
        }
    }
    for (const auto& test : matrixFixtures) {
        const Matrix3 matrix{{rgb(test.row),{0,1,0},{0,0,1}}};
        const ReconstructionSettings settings{"mixed",domain,BlackLevel::SubtractDecodedOffset,
                                              rgb(test.black),matrix,1};
        const auto s = ScannerSignalReconstruction(settings).reconstruct({rgb(test.signal),1},"mixed");
        require(s.pixel().rgb[0] == float(test.red),"decimal decoded-offset and dot-product fixture");
    }
    for (float gamma : {.05f,.1f,.6f,1.f,2.f,5.f}) {
        for (auto model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
            NegativeConversion converter(one,model,color(gamma,.125f));
            for (float input : {.03125f,.25f,.99999994f,1.f,1.00000012f,4.f}) {
                const double z = -std::log(double(input))/gamma;
                const double expected = .125*(model == FilmCurve::StraightLine ? std::exp(z) : std::expm1(z));
                require(converter.invert(sample({input,input,input})).rgb[0] == float(expected),
                        "color gamma engineering range");
            }
        }
    }
}

void checkToeSweep()
{
    const auto reconstruction = native();
    const auto sample = [&](float signal) {
        return reconstruction.reconstruct({{signal, signal, signal}}, "native");
    };
    for (const auto& sweep : toeSweeps) {
        const float base = float(sweep.base);
        const float below = std::nextafter(base, 0.0f);
        const float above = std::nextafter(base, std::numeric_limits<float>::infinity());
        const NegativeConversion toe(sample(base), FilmCurve::CalibratedToe,
                                     color(float(sweep.gamma), 0.25f));
        float previousSignal = std::numeric_limits<float>::infinity();
        float previousResult = -previousSignal;
        int collapsed = 0;
        double firstPositive = std::numeric_limits<double>::infinity();
        double lastNegative = -firstPositive;
        bool testedAnchor = false, testedBelow = false, testedAbove = false;
        for (const auto& vector : sweep.vectors) {
            const float signal = float(vector.signal);
            const float result = toe.invert(sample(signal)).rgb[0];
            require(result == float(vector.expected), "toe sweep must match rounded decimal inverse");
            require(signal <= previousSignal && result >= previousResult,
                    "toe sweep monotonic across quantization plateaus");
            require((result == previousResult) == (signal == previousSignal),
                    "toe output distinguishes changed input codes near base");
            if (signal == base) {
                require(result == 0 && !std::signbit(result), "quantized base anchor");
                testedAnchor |= vector.exposure == 0;
                collapsed += vector.exposure != 0;
            } else if (signal < base) {
                require(result > 0 && vector.exposure > 0, "positive toe below base scanner signal");
                testedBelow |= signal == below;
                firstPositive = std::min(firstPositive, vector.exposure);
            } else {
                require(result < 0 && vector.exposure < 0, "negative toe above base scanner signal");
                testedAbove |= signal == above;
                lastNegative = std::max(lastNegative, vector.exposure);
            }
            previousSignal = signal;
            previousResult = result;
        }
        require(testedAnchor && testedBelow && testedAbove, "toe sweep covers anchor and its neighbors");
        std::cout << "Toe sweep base=" << sweep.base << " n=" << sweep.vectors.size()
                  << " nonzero exposures rounded to base=" << collapsed
                  << " nearest signed nonzero e=(" << lastNegative << ", " << firstPositive << ")"
                  << " one-code toe=(" << toe.invert(sample(above)).rgb[0]
                  << ", " << toe.invert(sample(below)).rgb[0] << ")\n";
    }
}

void checkCalibration()
{
    const auto recon = native();
    const auto sample = [&](RGB value) { return recon.reconstruct({value}, "native"); };
    const auto base = sample({0.75f, 0.5f, 0.125f});
    const auto median = measureFilmBase({sample({0.125f, 0.5f, 0.25f}), base, sample({1, 1, 0.0625f})});
    require(median.pixel().rgb == base.pixel().rgb, "channel-wise median film base");
    const auto evenMedian = measureFilmBase({sample({0.5f, 0.75f, 0.0625f}),
                                             sample({1, 0.25f, 0.1875f})});
    require(evenMedian.pixel().rgb == base.pixel().rgb, "even film-base sample count");
    rejects<std::domain_error>("invalid base measurement",
        [&] { measureFilmBase({base, sample({0, 1, 1})}); });

    const auto step = [&](double exposure, double offset = 0) {
        return sample({float(0.75 * std::pow(exposure, -0.8) * std::pow(10.0, -offset)),
                       float(0.50 * std::pow(exposure, -0.5)),
                       float(0.125 * std::pow(exposure, -0.4))});
    };
    const std::vector<ScannerSample> training{step(2), step(4), step(16)};
    const std::vector<ScannerSample> holdout{step(8)};
    const auto fit = fitNeutralAxis(base, training, holdout, {0.4, 1e-6});
    const auto gamma = measureGamma(base, training[0], 2, training[2], 16);
    ErrorStats calibration;
    calibration.compare(fit.redToGreen, 1.6);
    calibration.compare(fit.blueToGreen, 0.8);
    for (int c = 0; c < 3; ++c) {
        calibration.compare(gamma[c], Triple{0.8, 0.5, 0.4}[c]);
    }
    // Fit enters through gamma once. The held-out neutral exposure stays neutral.
    const std::array<ChannelCurve, 3> curves{{{float(gamma[1] * fit.redToGreen), 0.25f, 0},
        {float(gamma[1]), 0.25f, 0}, {float(gamma[1] * fit.blueToGreen), 0.25f, 0}}};
    calibration.compare(NegativeConversion(base, FilmCurve::StraightLine, curves).invert(holdout[0]).rgb,
                        {2, 2, 2});
    calibration.print("Neutral slopes, measured gamma and holdout");
    std::cout << "Neutral fit maxDensityResidual=" << fit.maximumAbsoluteDensityResidual << '\n';
    rejects<std::domain_error>("held-out intercept mismatch",
        [&] { fitNeutralAxis(base, training, {step(8, 0.1)}, {0.4, 1e-6}); });
    rejects<std::domain_error>("training intercept mismatch", [&] {
        fitNeutralAxis(base, {step(2, 0.1), step(4, 0.1), step(16, 0.1)}, holdout, {0.4, 1e-6});
    });
    rejects<std::domain_error>("degenerate training span",
        [&] { fitNeutralAxis(base, {step(2), step(2)}, holdout, {0.1, 1e-6}); });
    rejects<std::invalid_argument>("reversed exposure interval",
        [&] { measureGamma(base, step(4), 4, step(2), 2); });
}

void checkFlat()
{
    const auto recon = native();
    const auto sample = [&](RGB value) { return recon.reconstruct({value, 0.25f}, "native"); };
    constexpr int width = 513;
    const Geometry geometry{7, -13, width, 5};
    const Rectangle selected{20, -13, 513, -8};
    std::vector<ScannerSample> reference;
    for (int y = 0; y < geometry.height; ++y) {
        for (const auto& channel : flatReference) {
            reference.push_back(sample(rgb(channel)));
        }
    }
    const FlatField flat(reference, geometry, selected, {}, true);
    require(!flat.diagnostics().clippedFraction, "unknown clipping with independent evidence");
    ErrorStats flatError;
    flatError.compare(flat.diagnostics().validRegion[0], flatEdges[0]);
    flatError.compare(flat.diagnostics().validRegion[2], flatEdges[1]);
    const auto signedHDR = sample({-0.125f, 0.75f, 2});
    for (const auto& test : flatVectors) {
        const auto full = flat.apply(signedHDR, geometry, geometry.left + test.x, -11, FlatMode::FullRGB);
        const auto bright = flat.apply(signedHDR, geometry, geometry.left + test.x, -9, FlatMode::BrightnessOnly);
        flatError.compare(full.pixel().rgb, test.rgb);
        flatError.compare(bright.pixel().rgb, test.brightness);
        require(full.pixel().alpha == 0.25f, "flat alpha");
    }
    flatError.print("Flat preparation and interpolation fixtures");

    ErrorStats asymmetricError;
    const Geometry asymmetricGeometry{-21, 17, 11, 9};
    std::vector<ScannerSample> asymmetric;
    for (const auto& channel : asymmetricReference) {
        asymmetric.push_back(sample(rgb(channel)));
    }
    const FlatField asymmetricFlat(asymmetric, asymmetricGeometry, {-21, 17, -10, 26}, {}, true);
    for (int y = 8; y >= 0; --y) {
        for (int x = 10; x >= 0; --x) {
            const auto got = asymmetricFlat.apply(sample({1, 1, 1}), asymmetricGeometry,
                                                  -21 + x, 17 + y, FlatMode::FullRGB);
            asymmetricError.compare(got.pixel().rgb, asymmetricGains[y * 11 + x]);
        }
    }
    asymmetricError.print("Asymmetric 2-D flat fixture");

    // Independent analytic illumination without the dust or holder contaminating the calibration.
    Triple squaredBefore{}, squaredAfter{}, level{};
    int count = 0;
    for (int x = 35; x < 484; ++x) {
        const double u = (x + .5) / width;
        const Triple physical{.62 - .26 * u, .45 + .22 * u, .31 - .18 * u * u};
        const auto corrected = flat.apply(sample(rgb(physical)), geometry, geometry.left + x, -11,
                                          FlatMode::FullRGB).pixel().rgb;
        for (int c = 0; c < 3; ++c) {
            const double mean = flat.diagnostics().gridMean[c];
            squaredBefore[c] += std::pow(physical[c] / mean - 1, 2);
            squaredAfter[c] += std::pow(corrected[c] / mean - 1, 2);
            level[c] += corrected[c];
        }
        ++count;
    }
    for (int c = 0; c < 3; ++c) {
        const double rms = std::sqrt(squaredAfter[c] / count);
        require(rms < 0.01 && squaredAfter[c] < squaredBefore[c], "illumination correction residual");
        std::cout << "Analytical field channel=" << c << " rmsBefore=" << std::sqrt(squaredBefore[c] / count)
                  << " rmsAfter=" << rms << " level=" << level[c] / count << '\n';
    }
    rejects<std::invalid_argument>("geometry mismatch", [&] {
        flat.apply(signedHDR, {7, -13, width * 2, 5}, 12, -11, FlatMode::FullRGB);
    });
    rejects<std::invalid_argument>("outside capture", [&] {
        flat.apply(signedHDR, geometry, 6, -11, FlatMode::BrightnessOnly);
    });
    const auto strong = flat.apply(sample({1, 1, 1}), geometry, geometry.left + 497, -11, FlatMode::FullRGB);
    require(strong.pixel().rgb[0] > 1, "flat overflow test needs gain over unity");
    rejects<std::overflow_error>("flat range", [&] {
        flat.apply(sample({largest, 1, 1}), geometry, geometry.left + 497, -11, FlatMode::FullRGB);
    });

    const Geometry tiny{0, 0, 2, 1};
    const Rectangle allTiny{0, 0, 2, 1};
    const auto constant = sample({0.75f, 0.5f, 0.25f});
    const std::vector<ScannerSample> tinyReference(2, constant);
    auto limits = FlatSettings{};
    limits.maximumClippedFraction = 1.0 / 6;
    const FlatField uniform(tinyReference, tiny, allTiny, {{true, false, false}, {}}, false, limits);
    require(uniform.diagnostics().clippedFraction == limits.maximumClippedFraction, "channel fraction equality");
    require(uniform.apply(signedHDR, tiny, 1, 0, FlatMode::FullRGB).pixel().rgb == signedHDR.pixel().rgb,
            "uniform flat identity");
    {
        const double floor = 1.0 / 4096;
        const FlatSettings exactLimits{floor, 1e-4, 1, 0};
        const std::vector<ScannerSample> dim(2, sample({float(floor), float(floor), float(floor)}));
        const FlatField atFloor(dim, tiny, allTiny, {}, true, exactLimits);
        require(atFloor.diagnostics().minimumBrightnessGain == 1, "flat mean and gain equality");
    }
    rejects<std::domain_error>("RGB clipping uses channel count", [&] {
        FlatField clipped(tinyReference, tiny, allTiny, {{true, true, false}, {}}, false, limits);
    });
    rejects<std::invalid_argument>("unverified clipping", [&] {
        FlatField missing(tinyReference, tiny, allTiny, {}, false);
    });
    rejects<std::domain_error>("low mean", [&] {
        FlatField low({sample({0, 1, 1}), sample({0, 1, 1})}, tiny, allTiny, {}, true);
    });
    rejects<std::domain_error>("gain cap", [&] {
        limits.maximumGain = 1.01;
        FlatField excessive(reference, geometry, selected, {}, true, limits);
    });

    // A native reference and a target with its black still present can share a recovered domain.
    const auto offset = ScannerSignalReconstruction({"offset", domain, BlackLevel::SubtractDecodedOffset,
                                                       {0.125f, 0.25f, 0.5f}});
    const auto measuredBase = uniform.apply(constant, tiny, 0, 0, FlatMode::FullRGB);
    const auto input = offset.reconstruct({{0.5f, 0.5f, 0.625f}}, "offset");
    const auto corrected = uniform.apply(input, tiny, 1, 0, FlatMode::FullRGB);
    const NegativeConversion inversion(measuredBase, FilmCurve::StraightLine, color(1, 1));
    require(inversion.invert(corrected).rgb == RGB{2, 2, 2}, "combined effects subtract black once");
    const auto bypass = uniform.apply(input, tiny, 0, 0, FlatMode::Bypass);
    require(bypass.compatibleWith(constant) && bypass.pixel().rgb == RGB{0.375f, 0.25f, 0.125f},
            "spatial bypass retains reconstruction");
    require(NegativeConversion(constant, FilmCurve::StraightLine, color(1, 1)).invert(bypass).rgb
                == RGB{2, 2, 2}, "unflattened workflow");
    rejects<std::invalid_argument>("mismatched bypass", [&] { inversion.invert(bypass); });
    rejects<std::invalid_argument>("mismatched flat mode", [&] {
        inversion.invert(uniform.apply(input, tiny, 1, 0, FlatMode::BrightnessOnly));
    });
    rejects<std::invalid_argument>("double flat correction", [&] {
        uniform.apply(corrected, tiny, 1, 0, FlatMode::FullRGB);
    });
    const FlatField separate(tinyReference, tiny, allTiny, {}, true);
    rejects<std::invalid_argument>("different calibration snapshot", [&] {
        inversion.invert(separate.apply(input, tiny, 1, 0, FlatMode::FullRGB));
    });
}

}  // namespace

int main()
{
    try {
        checkReconstruction();
        checkHardening();
        checkNegative();
        checkToeSweep();
        checkCalibration();
        checkFlat();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
