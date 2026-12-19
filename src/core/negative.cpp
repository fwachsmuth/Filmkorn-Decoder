// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "cineprint.hpp"
#include "numeric.hpp"
#include "precision.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace cineprint {
namespace {

void validateCalibration(const ScannerSample& base, FilmCurve model, const ChannelCurve& curve)
{
    if (model != FilmCurve::StraightLine && model != FilmCurve::CalibratedToe) {
        throw std::invalid_argument("unknown film curve");
    }
    if (!positiveFinite(curve.gamma) || !positiveFinite(curve.scale)
        || !std::isfinite(curve.minimumTransmission)
        || curve.minimumTransmission < 0 || curve.minimumTransmission > 1) {
        throw std::invalid_argument("invalid gamma, scale or transmission floor");
    }
    for (float component : base.pixel().rgb) {
        if (!positiveFinite(component)) {
            throw std::invalid_argument("invalid film base");
        }
    }
}

double logRatio(double numerator, double denominator)
{
    const double difference = numerator - denominator;
    if (std::abs(difference) <= denominator * 0.5) {
        return std::log1p(difference / denominator);
    }
    return std::log(numerator) - std::log(denominator);
}

void validateTransmission(float signal, float base, float floor, bool clipped)
{
    if (clipped || !positiveFinite(signal) || signal < double(floor) * base) {
        throw std::domain_error("clipped or invalid negative transmission");
    }
}

// Compare input ratios to exact powers of two. With e = ilogb(K), a
// geometric mean <= 2^((127-e-2)*gamma) gives K*response <= 2^126.
// Above 2^((127-e+2)*gamma) even K*(response-1) exceeds FLT_MAX.
// Round the cutoffs outwards and compare by exact binary64 multiplication.
std::array<double, 2> ratioLimits(ChannelCurve curve)
{
    const int gap = 127 - std::ilogb(curve.scale);
    auto power = [](double exponent) {
        if (exponent > 280) return std::numeric_limits<double>::infinity();
        if (exponent < -280) return 0.;
        return std::ldexp(1., static_cast<int>(exponent));
    };
    return {power(std::floor(double(curve.gamma) * (gap-2))),
            power(std::ceil(double(curve.gamma) * (gap+2)))};
}

float inverseCurve(double z, const ChannelCurve& curve, FilmCurve model)
{
    // Positive exponents beyond this limit overflow even with the smallest float32 scale.
    if (z >= std::log(std::numeric_limits<double>::max())) {
        throw std::overflow_error("film inverse exceeds float32 range");
    }
    // At clear film, z is zero. The straight line returns the scale there.
    // The toe passes through zero, and expm1 keeps the small signed values nearby.
    const double response = model == FilmCurve::StraightLine ? std::exp(z) : std::expm1(z);
    return checkedFloat(curve.scale * response);
}

std::array<double, 3> densities(const ScannerSample& base, const ScannerSample& sample)
{
    if (!base.compatibleWith(sample)) {
        throw std::invalid_argument("incompatible film calibration sample");
    }
    std::array<double, 3> density{};
    for (std::size_t c = 0; c < density.size(); ++c) {
        if (!positiveFinite(base.pixel().rgb[c])) {
            throw std::invalid_argument("invalid film base");
        }
        validateTransmission(sample.pixel().rgb[c], base.pixel().rgb[c], 0, false);
        density[c] = logRatio(base.pixel().rgb[c],sample.pixel().rgb[c]) / std::log(10.0);
    }
    return density;
}

}  // namespace

ScannerSample measureFilmBase(const std::vector<ScannerSample>& samples)
{
    if (samples.empty()) {
        throw std::invalid_argument("film base requires selected samples");
    }
    auto base = samples.front();
    for (const auto& sample : samples) {
        if (!sample.compatibleWith(base)) {
            throw std::invalid_argument("incompatible film-base domains");
        }
        for (float component : sample.pixel().rgb) {
            if (!positiveFinite(component)) {
                throw std::domain_error("invalid film-base sample");
            }
        }
    }
    std::vector<float> channel(samples.size());
    for (std::size_t c = 0; c < 3; ++c) {
        std::transform(samples.begin(), samples.end(), channel.begin(),
                       [c](const auto& sample) { return sample.pixel().rgb[c]; });
        auto middle = channel.begin() + channel.size() / 2;
        std::nth_element(channel.begin(), middle, channel.end());
        double median = *middle;
        if (channel.size() % 2 == 0) {
            median = (median + *std::max_element(channel.begin(), middle)) / 2;
        }
        base.pixel_.rgb[c] = static_cast<float>(median);
    }
    return base;
}

NegativeConversion::NegativeConversion(ScannerSample base, FilmCurve model,
                                       std::array<ChannelCurve, 3> color)
    : base_(std::move(base)), model_(model), curves_(color)
{
    for (int c = 0; c < 3; ++c) {
        validateCalibration(base_, model_, curves_[c]);
        ratioLimits_[c] = ratioLimits(curves_[c]);
    }
}

NegativeConversion::NegativeConversion(ScannerSample base, FilmCurve model,
                                       ChannelCurve monochrome, RGB relativeWeights)
    : base_(std::move(base)), model_(model), curves_{monochrome, monochrome, monochrome}
{
    validateCalibration(base_, model_, monochrome);
    ratioLimits_.fill(ratioLimits(monochrome));
    double sum = 0;
    for (float weight : relativeWeights) {
        if (!std::isfinite(weight) || weight < 0) {
            throw std::invalid_argument("invalid monochrome weight");
        }
        sum += weight;
    }
    if (sum == 0) {
        throw std::invalid_argument("monochrome weights cannot all be zero");
    }
    weights_ = relativeWeights;
    weightSum_ = sum;
}

Pixel NegativeConversion::invert(const ScannerSample& sample, ClipMask clipped) const
{
    // Dividing by the base cancels the film mask. We need the reciprocal
    // transmission for inversion, so z = ln(base / signal) / gamma.
    if (!base_.compatibleWith(sample)) {
        throw std::invalid_argument("negative and base must share the scanner and flat domain");
    }
    Pixel output = sample.pixel();
    double monoDensity = 0, magnitude = 0;
    bool monoSafe = true, monoOverflow = true;
    const auto& base = base_.pixel().rgb;
    const auto& input = sample.pixel().rgb;
    for (int c = 0; c < 3; ++c) {
        if (weights_ && (*weights_)[c] == 0) continue;
        const auto& curve = curves_[c];
        validateTransmission(input[c], base[c], curve.minimumTransmission, clipped[c]);
        if (weights_) {
            monoSafe &= base[c] <= input[c] * ratioLimits_[0][0];
            monoOverflow &= base[c] >= input[c] * ratioLimits_[0][1];
            // Monochrome combines densities before applying the film curve once.
            const double density = logRatio(base[c],input[c]);
            monoDensity = std::fma((*weights_)[c], density, monoDensity);
            magnitude += std::abs((*weights_)[c] * density);
        } else if (curve.gamma == 1 && model_ == FilmCurve::StraightLine) {
            // Products of two binary32 operands are exact in binary64.
            const double n = double(curve.scale) * base[c];
            if (n > double(std::numeric_limits<float>::max()) * input[c])
                throw std::overflow_error("film inverse exceeds float32 range");
            output.rgb[c] = checkedFloat(n / input[c]);
        } else {
            if (base[c] >= input[c] * ratioLimits_[c][1])
                throw std::overflow_error("film inverse exceeds float32 range");
            if (base[c] > input[c] * ratioLimits_[c][0]) {
                RGB channel{};
                channel[c] = 1;
                const auto edge = inverseAtLimit(base, input, channel, curve, model_);
                output.rgb[c] = edge ? *edge : preciseInverse(base, input, channel, curve, model_);
            } else {
                output.rgb[c] = inverseCurve(logRatio(base[c],input[c]) / curve.gamma, curve, model_);
            }
        }
    }
    if (weights_) {
        const auto& curve = curves_[0];
        if (monoOverflow) throw std::overflow_error("film inverse exceeds float32 range");
        if (!monoSafe) {
            const auto edge = inverseAtLimit(base, input, *weights_, curve, model_);
            output.rgb.fill(edge ? *edge : preciseInverse(base, input, *weights_, curve, model_));
            return output;
        }
        const double divisor = weightSum_ * curve.gamma;
        const double z = monoDensity / divisor;
        // These comparisons select precision only. Range checks still use the
        // strict mathematical limit. Recompute from the original binary32 data.
        const bool cancellation = magnitude > 0 && std::abs(monoDensity) < magnitude * 1e-4;
        const bool amplified = magnitude / divisor > 1e6 && magnitude > std::abs(monoDensity);
        output.rgb.fill(cancellation || amplified
            ? preciseInverse(base, input, *weights_, curve, model_)
            : inverseCurve(z, curve, model_));
    }
    return output;
}

NeutralFit fitNeutralAxis(const ScannerSample& base, const std::vector<ScannerSample>& training,
                          const std::vector<ScannerSample>& holdout, NeutralFitLimits limits)
{
    if (training.size() < 2 || holdout.empty() || !positiveFinite(limits.minimumGreenDensitySpan)
        || !std::isfinite(limits.maximumAbsoluteDensityResidual)
        || limits.maximumAbsoluteDensityResidual < 0) {
        throw std::invalid_argument("invalid neutral fit data or limits");
    }

    double sumGG = 0, sumGR = 0, sumGB = 0;
    double minimum = std::numeric_limits<double>::infinity(), maximum = -minimum;
    std::vector<std::array<double, 3>> calibrationDensities;
    for (const auto& sample : training) {
        const auto d = densities(base, sample);
        calibrationDensities.push_back(d);
        minimum = std::min(minimum, d[1]);
        maximum = std::max(maximum, d[1]);
        sumGG += d[1] * d[1];
        sumGR += d[1] * d[0];
        sumGB += d[1] * d[2];
    }
    if (maximum - minimum < limits.minimumGreenDensitySpan || !(sumGG > 0)) {
        throw std::domain_error("insufficient green-density span");
    }

    NeutralFit fit{sumGR / sumGG, sumGB / sumGG, 0};
    if (!positiveFinite(fit.redToGreen) || !positiveFinite(fit.blueToGreen)) {
        throw std::domain_error("invalid neutral-axis slope");
    }
    for (const auto& sample : holdout) {
        calibrationDensities.push_back(densities(base, sample));
    }
    for (const auto& d : calibrationDensities) {
        fit.maximumAbsoluteDensityResidual = std::max({fit.maximumAbsoluteDensityResidual,
            std::abs(d[0] - fit.redToGreen * d[1]), std::abs(d[2] - fit.blueToGreen * d[1])});
    }
    if (fit.maximumAbsoluteDensityResidual > limits.maximumAbsoluteDensityResidual) {
        throw std::domain_error("incompatible zero-intercept neutral calibration");
    }
    return fit;
}

std::array<double, 3> measureGamma(const ScannerSample& base,
                                  const ScannerSample& low, double lowExposure,
                                  const ScannerSample& high, double highExposure)
{
    if (!positiveFinite(lowExposure) || !positiveFinite(highExposure)
        || highExposure <= lowExposure) {
        throw std::invalid_argument("known exposure steps must increase");
    }
    const double span = logRatio(highExposure, lowExposure);
    const auto lowDensity = densities(base, low);
    const auto highDensity = densities(base, high);
    std::array<double, 3> gamma{};
    for (std::size_t c = 0; c < gamma.size(); ++c) {
        gamma[c] = (highDensity[c] - lowDensity[c]) * std::log(10.0) / span;
        if (!positiveFinite(gamma[c])) {
            throw std::domain_error("invalid measured gamma");
        }
    }
    return gamma;
}

}  // namespace cineprint
