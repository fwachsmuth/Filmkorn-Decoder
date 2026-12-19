// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace cineprint {

using RGB = std::array<float, 3>;
using Matrix3 = std::array<RGB, 3>;
using ClipMask = std::array<bool, 3>;

struct Pixel {
    RGB rgb{};
    float alpha = 1.0f;
};

// Names identify verified acquisition and signal conventions, supplied by the caller.
struct SignalDomain {
    std::string scannerSetup;
    std::string channelBasis;
    std::string units;
    std::string gainExposureConvention;

    bool operator==(const SignalDomain& other) const;
};

enum class BlackLevel { Unspecified, RemovedUpstream, SubtractDecodedOffset };

struct ReconstructionSettings {
    std::string decodedSource;
    SignalDomain scannerDomain;
    BlackLevel blackLevel = BlackLevel::Unspecified;
    RGB decodedBlack{};
    std::optional<Matrix3> inverse = std::nullopt;
    float scale = 1.0f;
};

enum class FlatMode { Bypass, FullRGB, BrightnessOnly };
struct FlatMap;

class ScannerSample {
public:
    const Pixel& pixel() const { return pixel_; }
    const SignalDomain& domain() const { return *domain_; }
    bool compatibleWith(const ScannerSample& other) const;

private:
    friend class ScannerSignalReconstruction;
    friend class FlatField;
    friend class DecoderSignalPath;
    friend ScannerSample measureFilmBase(const std::vector<ScannerSample>&);

    ScannerSample(Pixel pixel, std::shared_ptr<const SignalDomain> domain,
                  std::shared_ptr<const FlatMap> flat = {}, FlatMode mode = FlatMode::Bypass);
    Pixel pixel_;
    std::shared_ptr<const SignalDomain> domain_;
    std::shared_ptr<const FlatMap> flat_;
    FlatMode mode_;
};

// Exact versioned source key is part of the authenticated scanner, flat,
// previous-correction and reference dependencies. Never infer it from pixels.
inline constexpr char managedTechnicalV1[] =
    "Filmkorn Technical RGB v1 / Resolve Custom Rec.709 Intermediate v1 / As Shot / +1 EV";
float decodeIntermediate(float encoded);

class ScannerSignalReconstruction {
public:
    explicit ScannerSignalReconstruction(ReconstructionSettings settings);
    ScannerSample reconstruct(Pixel decoded, std::string_view decodedSource) const;
    const SignalDomain& domain() const { return *domain_; }

private:
    std::string decodedSource_;
    bool intermediate_;
    std::shared_ptr<const SignalDomain> domain_;
    BlackLevel blackLevel_;
    RGB black_;
    std::optional<Matrix3> inverse_;
    float scale_;
};

struct Geometry {
    int left;
    int top;
    int width;
    int height;

    bool operator==(const Geometry& other) const;
};

// Half-open rectangle in absolute capture indices, in the same orientation as the raster.
struct Rectangle {
    int left;
    int top;
    int right;
    int bottom;
};

struct FlatSettings {
    double minimumMean = 1.0 / 4096;
    double minimumRelativeSignal = 1e-4;
    double maximumGain = 64;
    double maximumClippedFraction = 1e-4;
};

struct FlatDiagnostics {
    std::array<double, 3> fullMean;
    std::array<double, 3> gridMean;
    // Left, top, right, bottom in normalized full-capture coordinates.
    std::array<double, 4> validRegion;
    std::optional<double> clippedFraction;
    RGB minimumRGBGain;
    RGB maximumRGBGain;
    float minimumBrightnessGain;
    float maximumBrightnessGain;
};

// Spatial layout produced by the version-one calibration algorithm.
struct FlatLayout {
    int analysisWidth, analysisHeight, gridWidth, gridHeight;
    Rectangle valid;
    std::array<double,4> normalizedRegion;
    Rectangle wholeSourcePixels(Geometry geometry) const;
    bool retainsCenter(int x, int y) const;
};
FlatLayout flatLayout(Geometry geometry, Rectangle confirmedRegion);

struct FlatGain {
    RGB rgb;
    float brightness;
};

struct FlatGainGrid {
    int width;
    int height;
    std::vector<FlatGain> gains;
};

// Changing the measured rectangle can resolve a signal or gain rejection.
struct FlatSignalError : std::domain_error {
    using std::domain_error::domain_error;
};

// Calibration input is the full row-major reconstructed scanner raster.
// Empty clipping flags mean unknown. verifiedUnclipped records independent evidence.
class FlatField {
public:
    FlatField(const std::vector<ScannerSample>& reference, Geometry geometry,
              Rectangle confirmedRegion, const std::vector<ClipMask>& clipping,
              bool verifiedUnclipped, FlatSettings settings = {});
    // Load pre-correction pixels lazily in row order, then retain only reconstructed RGB.
    static FlatField calibrateDecoded(const std::function<Pixel(int, int)>& read, Geometry geometry,
                                      Rectangle confirmedRegion, const ReconstructionSettings& reconstruction,
                                      const std::vector<ClipMask>& clipping, bool verifiedUnclipped,
                                      FlatSettings settings = {});
    ScannerSample apply(const ScannerSample& sample, Geometry fullCapture,
                        int x, int y, FlatMode mode) const;
    // Center in top-left capture edge coordinates, relative to the capture origin.
    std::array<double,3> gainsAt(double centerX, double centerY, FlatMode mode) const;
    const FlatDiagnostics& diagnostics() const;
    FlatGainGrid gainGrid() const;
    static FlatField fromGainGrid(Geometry geometry, SignalDomain domain,
                                  FlatSettings settings, FlatDiagnostics diagnostics,
                                  FlatGainGrid grid);

private:
    friend class DecoderSignalPath;
    explicit FlatField(std::shared_ptr<const FlatMap> map) : map_(map) {}
    std::shared_ptr<const FlatMap> map_;
};

enum class FilmCurve { StraightLine, CalibratedToe };

struct ChannelCurve {
    float gamma;
    float scale;
    float minimumTransmission;
};

// Explicit, preselected film-base samples. Use the channel-wise median.
ScannerSample measureFilmBase(const std::vector<ScannerSample>& samples);

class NegativeConversion {
public:
    NegativeConversion(ScannerSample base, FilmCurve model, std::array<ChannelCurve, 3> color);
    NegativeConversion(ScannerSample base, FilmCurve model, ChannelCurve monochrome,
                       RGB relativeWeights);

    // The mask flags known clipped channels. Unflagged channels may be unverified.
    Pixel invert(const ScannerSample& sample, ClipMask clipped = {}) const;

private:
    ScannerSample base_;
    FilmCurve model_;
    std::array<ChannelCurve, 3> curves_;
    std::array<std::array<double,2>,3> ratioLimits_{};
    std::optional<RGB> weights_;
    double weightSum_ = 0;
};

struct NeutralFitLimits {
    double minimumGreenDensitySpan;
    double maximumAbsoluteDensityResidual;
};

struct NeutralFit {
    double redToGreen;
    double blueToGreen;
    double maximumAbsoluteDensityResidual;
};

NeutralFit fitNeutralAxis(const ScannerSample& base, const std::vector<ScannerSample>& training,
                          const std::vector<ScannerSample>& holdout, NeutralFitLimits limits);

std::array<double, 3> measureGamma(const ScannerSample& base,
                                  const ScannerSample& low, double lowExposure,
                                  const ScannerSample& high, double highExposure);

}  // namespace cineprint
