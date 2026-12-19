// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "cineprint.hpp"
#include "numeric.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace cineprint {
namespace {

using DoubleRGB = std::array<double, 3>;
using Wide = std::int64_t;

template <class T>
struct Raster {
    int width;
    int height;
    std::vector<T> pixels;

    Raster(int w, int h) : width(w), height(h), pixels(std::size_t(w) * h) {}
    const T& at(int x, int y) const { return pixels[std::size_t(y) * width + x]; }
    T& at(int x, int y) { return pixels[std::size_t(y) * width + x]; }
};

using Gain = FlatGain;

void validateSettings(const FlatSettings& s)
{
    if (!positiveFinite(s.minimumMean) || !positiveFinite(s.minimumRelativeSignal)
        || s.minimumRelativeSignal >= 1 || !std::isfinite(s.maximumGain) || s.maximumGain < 1
        || !std::isfinite(s.maximumClippedFraction)
        || s.maximumClippedFraction < 0 || s.maximumClippedFraction > 1) {
        throw std::invalid_argument("invalid flat calibration limits");
    }
}

void validateGeometry(Geometry g, Rectangle r, std::size_t pixels)
{
    const Wide right = Wide(g.left) + g.width, bottom = Wide(g.top) + g.height;
    if (g.width <= 0 || g.height <= 0 || right > std::numeric_limits<int>::max()
        || bottom > std::numeric_limits<int>::max() || std::size_t(g.width) * g.height != pixels
        || r.left < g.left || r.top < g.top || r.right > right || r.bottom > bottom
        || r.left >= r.right || r.top >= r.bottom) {
        throw std::invalid_argument("invalid full capture or confirmed film rectangle");
    }
}

std::array<int, 2> reducedDimensions(int w, int h, int maxSide)
{
    const Wide longest = std::max(w, h);
    if (longest <= maxSide) {
        return {w, h};
    }
    const auto round = [longest, maxSide](int size) {
        return std::max(1, int((Wide(size) * maxSide + longest / 2) / longest));
    };
    return {round(w), round(h)};
}

int ceilDivide(Wide n, int d)
{
    return int((n + d - 1) / d);
}

struct Coverage {
    Wide lo;
    Wide hi;
    int step;

    int first() const { return int(lo / step); }
    int end() const { return ceilDivide(hi, step); }
    Wide overlap(int index) const
    {
        return std::min(hi, (Wide(index) + 1) * step) - std::max(lo, Wide(index) * step);
    }
};

// Exact overlap lengths in integer units of 1/outputSize source pixel.
template <class Read>
Raster<DoubleRGB> areaResample(int w, int h, int outW, int outH, Read read)
{
    Raster<DoubleRGB> result(outW, outH);
    for (int y = 0; y < outH; ++y) {
        const Coverage cy{Wide(y) * h, (Wide(y) + 1) * h, outH};
        for (int x = 0; x < outW; ++x) {
            const Coverage cx{Wide(x) * w, (Wide(x) + 1) * w, outW};
            auto& output = result.at(x, y);
            for (int sy = cy.first(); sy < cy.end(); ++sy) {
                for (int sx = cx.first(); sx < cx.end(); ++sx) {
                    const double weight = double(cx.overlap(sx)) * cy.overlap(sy);
                    const auto input = read(sx, sy);
                    for (int c = 0; c < 3; ++c) {
                        output[c] += weight * input[c];
                    }
                }
            }
            for (double& value : output) {
                value /= double(w) * h;
            }
        }
    }
    return result;
}

void extendFilmArea(Raster<DoubleRGB>& analysis, Rectangle valid)
{
    for (int y = 0; y < analysis.height; ++y) {
        for (int x = 0; x < analysis.width; ++x) {
            analysis.at(x, y) = analysis.at(std::clamp(x, valid.left, valid.right - 1),
                                            std::clamp(y, valid.top, valid.bottom - 1));
        }
    }
}

Raster<DoubleRGB> median(const Raster<DoubleRGB>& image)
{
    Raster<DoubleRGB> result(image.width, image.height);
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            std::array<std::array<double, 49>, 3> samples{};
            int tap = 0;
            for (int dy = -3; dy <= 3; ++dy) {
                for (int dx = -3; dx <= 3; ++dx) {
                    const auto& pixel = image.at(std::clamp(x + dx, 0, image.width - 1),
                                                 std::clamp(y + dy, 0, image.height - 1));
                    for (int c = 0; c < 3; ++c) {
                        samples[c][tap] = pixel[c];
                    }
                    ++tap;
                }
            }
            for (int c = 0; c < 3; ++c) {
                auto& channel = samples[c];
                std::nth_element(channel.begin(), channel.begin() + 24, channel.end());
                result.at(x, y)[c] = channel[24];
            }
        }
    }
    return result;
}

std::array<double, 13> gaussianWeights()
{
    std::array<double, 13> weights{};
    double sum = 0;
    for (int i = -6; i <= 6; ++i) {
        weights[i + 6] = std::exp(-double(i * i) / 8);
        sum += weights[i + 6];
    }
    for (double& weight : weights) {
        weight /= sum;
    }
    return weights;
}

Raster<DoubleRGB> blur(const Raster<DoubleRGB>& image, bool horizontal)
{
    Raster<DoubleRGB> result(image.width, image.height);
    const auto weights = gaussianWeights();
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            auto& output = result.at(x, y);
            const auto& center = image.at(x, y);
            for (int tap = -6; tap <= 6; ++tap) {
                const auto& pixel = horizontal
                    ? image.at(std::clamp(x + tap, 0, image.width - 1), y)
                    : image.at(x, std::clamp(y + tap, 0, image.height - 1));
                for (int c = 0; c < 3; ++c) {
                    output[c] += weights[tap + 6] * (pixel[c] - center[c]);
                }
            }
            for (int c = 0; c < 3; ++c) {
                output[c] += center[c];
            }
        }
    }
    return result;
}

bool insideCenter(int i, int count, int start, int end, int analysisSize)
{
    const Wide position = (2 * Wide(i) + 1) * analysisSize;
    return 2 * Wide(start) * count <= position && position < 2 * Wide(end) * count;
}

void validateMean(const DoubleRGB& mean, const FlatSettings& s)
{
    for (double value : mean) {
        if (!std::isfinite(value) || value < s.minimumMean) {
            throw FlatSignalError("insufficient flat channel mean");
        }
    }
}

float validateGain(double gain, const FlatSettings& s)
{
    if (!positiveFinite(gain) || gain > s.maximumGain) {
        throw FlatSignalError("invalid or excessive flat gain");
    }
    const auto stored = checkedFloat(gain);
    if (!(stored > 0) || stored > s.maximumGain) {
        throw FlatSignalError("invalid or excessive quantized flat gain");
    }
    return stored;
}

double bilinear(const Raster<Gain>& map, double x, double y, int c, FlatMode mode)
{
    const int left = int(x), top = int(y);
    const int right = std::min(left + 1, map.width - 1);
    const int bottom = std::min(top + 1, map.height - 1);
    const auto channel = [c, mode](const Gain& gain) -> double {
        return mode == FlatMode::FullRGB ? gain.rgb[c] : gain.brightness;
    };
    const auto lerp = [](double a, double b, double fraction) {
        return a + (b - a) * fraction;
    };
    const double upper = lerp(channel(map.at(left, top)), channel(map.at(right, top)), x - left);
    const double lower = lerp(channel(map.at(left, bottom)), channel(map.at(right, bottom)), x - left);
    return lerp(upper, lower, y - top);
}

}  // namespace

bool Geometry::operator==(const Geometry& other) const
{
    return left == other.left && top == other.top && width == other.width && height == other.height;
}

Rectangle FlatLayout::wholeSourcePixels(Geometry geometry) const
{
    return {ceilDivide(Wide(valid.left) * geometry.width, analysisWidth),
            ceilDivide(Wide(valid.top) * geometry.height, analysisHeight),
            int(Wide(valid.right) * geometry.width / analysisWidth),
            int(Wide(valid.bottom) * geometry.height / analysisHeight)};
}

bool FlatLayout::retainsCenter(int x, int y) const
{
    return insideCenter(x, gridWidth, valid.left, valid.right, analysisWidth)
        && insideCenter(y, gridHeight, valid.top, valid.bottom, analysisHeight);
}

FlatLayout flatLayout(Geometry geometry, Rectangle confirmedRegion)
{
    const int w = geometry.width, h = geometry.height;
    validateGeometry(geometry,confirmedRegion,std::size_t(w)*h);
    const auto [aw, ah] = reducedDimensions(w, h, 512);
    const auto [gw, gh] = reducedDimensions(aw, ah, 256);
    const Rectangle selected{confirmedRegion.left - geometry.left, confirmedRegion.top - geometry.top,
                             confirmedRegion.right - geometry.left, confirmedRegion.bottom - geometry.top};
    const Rectangle valid{ceilDivide(Wide(selected.left) * aw, w),
                          ceilDivide(Wide(selected.top) * ah, h),
                          int(Wide(selected.right) * aw / w),
                          int(Wide(selected.bottom) * ah / h)};
    if (valid.left >= valid.right || valid.top >= valid.bottom) {
        throw std::domain_error("film rectangle contains no complete analysis cell");
    }
    return {aw, ah, gw, gh, valid, {double(valid.left)/aw, double(valid.top)/ah,
                                     double(valid.right)/aw, double(valid.bottom)/ah}};
}

struct FlatMap {
    Geometry geometry;
    std::shared_ptr<const SignalDomain> domain;
    FlatSettings settings;
    FlatDiagnostics diagnostics;
    Raster<Gain> gains;
};

FlatField FlatField::fromGainGrid(Geometry geometry, SignalDomain domain,
                                 FlatSettings settings, FlatDiagnostics diagnostics,
                                 FlatGainGrid grid)
{
    validateSettings(settings);
    if (geometry.width <= 0 || geometry.height <= 0
        || Wide(geometry.left) + geometry.width > std::numeric_limits<int>::max()
        || Wide(geometry.top) + geometry.height > std::numeric_limits<int>::max()
        || grid.width <= 0 || grid.height <= 0 || grid.width > 512 || grid.height > 512
        || grid.gains.size() != std::size_t(grid.width) * grid.height) {
        throw std::invalid_argument("invalid flat gain grid or capture geometry");
    }
    const auto& r = diagnostics.validRegion;
    if (!(r[0] >= 0 && r[1] >= 0 && r[2] <= 1 && r[3] <= 1 && r[0] < r[2] && r[1] < r[3])) {
        throw std::invalid_argument("invalid effective film rectangle");
    }
    validateMean(diagnostics.fullMean, settings);
    validateMean(diagnostics.gridMean, settings);
    if (diagnostics.clippedFraction &&
        !(*diagnostics.clippedFraction >= 0 &&
          *diagnostics.clippedFraction <= settings.maximumClippedFraction)) {
        throw std::invalid_argument("invalid flat clipping fraction");
    }
    diagnostics.minimumRGBGain.fill(std::numeric_limits<float>::max());
    diagnostics.maximumRGBGain.fill(0);
    diagnostics.minimumBrightnessGain = std::numeric_limits<float>::max();
    diagnostics.maximumBrightnessGain = 0;
    for (const auto& gain : grid.gains) {
        for (int c = 0; c < 3; ++c) {
            validateGain(gain.rgb[c], settings);
            diagnostics.minimumRGBGain[c] = std::min(diagnostics.minimumRGBGain[c], gain.rgb[c]);
            diagnostics.maximumRGBGain[c] = std::max(diagnostics.maximumRGBGain[c], gain.rgb[c]);
        }
        validateGain(gain.brightness, settings);
        diagnostics.minimumBrightnessGain = std::min(diagnostics.minimumBrightnessGain, gain.brightness);
        diagnostics.maximumBrightnessGain = std::max(diagnostics.maximumBrightnessGain, gain.brightness);
    }
    Raster<Gain> gains(grid.width, grid.height);
    gains.pixels = std::move(grid.gains);
    return FlatField(std::make_shared<const FlatMap>(FlatMap{
        geometry, std::make_shared<const SignalDomain>(std::move(domain)), settings,
        diagnostics, std::move(gains)}));
}

namespace {

void validateReference(Geometry geometry, Rectangle region, std::size_t count,
                       const std::vector<ClipMask>& clipping, bool verifiedUnclipped,
                       FlatSettings settings)
{
    validateSettings(settings);
    validateGeometry(geometry, region, count);
    if (clipping.empty() ? !verifiedUnclipped : clipping.size() != count) {
        throw std::invalid_argument("missing or inconsistent flat saturation evidence");
    }
}

template<class Read>
std::shared_ptr<const FlatMap> prepareMap(Read read, std::shared_ptr<const SignalDomain> domain,
                                         Geometry geometry, Rectangle confirmedRegion,
                                         const std::vector<ClipMask>& clipping, FlatSettings settings)
{
    const int w = geometry.width, h = geometry.height;
    const auto layout = flatLayout(geometry, confirmedRegion);
    const auto& [aw, ah, gw, gh, valid, normalized] = layout;
    const auto fullIndex = [w](int x, int y) { return std::size_t(y) * w + x; };
    FlatDiagnostics diagnostics{};
    diagnostics.validRegion = normalized;
    const auto wholePixels = layout.wholeSourcePixels(geometry);
    const Wide area = Wide(wholePixels.right - wholePixels.left)
                    * (wholePixels.bottom - wholePixels.top);
    if (wholePixels.left >= wholePixels.right || wholePixels.top >= wholePixels.bottom) {
        throw std::domain_error("film rectangle contains no complete source pixel");
    }
    std::size_t clipped = 0;
    for (int y = wholePixels.top; y < wholePixels.bottom; ++y) {
        for (int x = wholePixels.left; x < wholePixels.right; ++x) {
            const auto index = fullIndex(x, y);
            for (int c = 0; c < 3; ++c) {
                diagnostics.fullMean[c] += read(index)[c];
                if (!clipping.empty()) {
                    clipped += clipping[index][c];
                }
            }
        }
    }
    for (double& value : diagnostics.fullMean) {
        value /= double(area);
    }
    validateMean(diagnostics.fullMean, settings);
    if (!clipping.empty()) {
        diagnostics.clippedFraction = double(clipped) / (3.0 * double(area));
        if (*diagnostics.clippedFraction > settings.maximumClippedFraction) {
            throw std::domain_error("excessive flat channel-sample clipping");
        }
    }

    auto analysis = areaResample(w, h, aw, ah,
        [&](int x, int y) { return read(fullIndex(x, y)); });
    // Extend the last usable samples before filtering. Otherwise the holder
    // casts a shadow into the map and we brighten the edges of every frame.
    extendFilmArea(analysis, valid);
    const auto filtered = blur(blur(median(analysis), true), false);
    const auto grid = areaResample(aw, ah, gw, gh, [&](int x, int y) { return filtered.at(x, y); });

    // Only measured cells set the mean. Sum differences so a uniform flat
    // gives exactly unity gain, even when the grid has many cells.
    int count = 0;
    DoubleRGB first{};
    for (int y = 0; y < gh; ++y) {
        for (int x = 0; x < gw; ++x) {
            if (layout.retainsCenter(x, y)) {
                if (count++ == 0) {
                    first = grid.at(x, y);
                }
                for (int c = 0; c < 3; ++c) {
                    diagnostics.gridMean[c] += grid.at(x, y)[c] - first[c];
                }
            }
        }
    }
    if (count == 0) {
        throw std::domain_error("film rectangle contains no gain-grid center");
    }
    for (int c = 0; c < 3; ++c) {
        diagnostics.gridMean[c] = first[c] + diagnostics.gridMean[c] / count;
    }
    validateMean(diagnostics.gridMean, settings);

    // Divide each channel's mean by its local signal. A uniform orange mask
    // cancels out of the gain and keeps its color in the corrected scan.
    Raster<Gain> gains(gw, gh);
    diagnostics.minimumRGBGain.fill(std::numeric_limits<float>::max());
    diagnostics.minimumBrightnessGain = std::numeric_limits<float>::max();
    for (std::size_t i = 0; i < gains.pixels.size(); ++i) {
        double inverseSum = 0;
        auto& gain = gains.pixels[i];
        for (int c = 0; c < 3; ++c) {
            const double q = grid.pixels[i][c], mu = diagnostics.gridMean[c];
            if (!std::isfinite(q) || q <= mu * settings.minimumRelativeSignal) {
                throw FlatSignalError("insufficient local flat signal");
            }
            gain.rgb[c] = validateGain(mu / q, settings);
            inverseSum += q / mu;
            diagnostics.minimumRGBGain[c] = std::min(diagnostics.minimumRGBGain[c], gain.rgb[c]);
            diagnostics.maximumRGBGain[c] = std::max(diagnostics.maximumRGBGain[c], gain.rgb[c]);
        }
        // Brightness-only uses the harmonic mean of the three gains.
        gain.brightness = validateGain(3 / inverseSum, settings);
        diagnostics.minimumBrightnessGain = std::min(diagnostics.minimumBrightnessGain, gain.brightness);
        diagnostics.maximumBrightnessGain = std::max(diagnostics.maximumBrightnessGain, gain.brightness);
    }
    return std::make_shared<const FlatMap>(
        FlatMap{geometry, std::move(domain), settings, diagnostics, std::move(gains)});
}

} // namespace

FlatField::FlatField(const std::vector<ScannerSample>& reference, Geometry geometry,
                     Rectangle confirmedRegion, const std::vector<ClipMask>& clipping,
                     bool verifiedUnclipped, FlatSettings settings)
{
    validateReference(geometry, confirmedRegion, reference.size(), clipping, verifiedUnclipped, settings);
    const auto& anchor = reference.front();
    for (const auto& sample : reference) {
        if (sample.flat_ || !sample.compatibleWith(anchor)) {
            throw std::invalid_argument("flat requires a single reconstructed scanner domain");
        }
    }
    map_ = prepareMap([&](std::size_t i) { return reference[i].pixel().rgb; },
                      anchor.domain_, geometry, confirmedRegion, clipping, settings);
}

FlatField FlatField::calibrateDecoded(const std::function<Pixel(int, int)>& read, Geometry geometry,
                                     Rectangle confirmedRegion, const ReconstructionSettings& settings,
                                     const std::vector<ClipMask>& clipping, bool verifiedUnclipped,
                                     FlatSettings limits)
{
    const auto count = geometry.width > 0 && geometry.height > 0
        ? std::size_t(geometry.width)*geometry.height : 0;
    validateReference(geometry, confirmedRegion, count, clipping, verifiedUnclipped, limits);
    ScannerSignalReconstruction recon(settings);
    std::vector<RGB> reference;
    reference.reserve(count);
    for (int dy = 0; dy < geometry.height; ++dy) {
        for (int dx = 0; dx < geometry.width; ++dx) {
            const auto px = read(geometry.left + dx, geometry.top + dy);
            reference.push_back(recon.reconstruct(px, settings.decodedSource).pixel().rgb);
        }
    }
    return FlatField(prepareMap([&](std::size_t i) { return reference[i]; },
                               std::make_shared<const SignalDomain>(recon.domain()),
                               geometry, confirmedRegion, clipping, limits));
}

ScannerSample FlatField::apply(const ScannerSample& sample, Geometry fullCapture,
                               int x, int y, FlatMode mode) const
{
    if (sample.flat_ || !(sample.domain() == *map_->domain)) {
        throw std::invalid_argument("flat target is already corrected or has an incompatible domain");
    }
    const auto& geometry = map_->geometry;
    if (!(fullCapture == geometry)) {
        throw std::invalid_argument("flat target requires matching full capture geometry");
    }
    const Wide dx = Wide(x) - geometry.left, dy = Wide(y) - geometry.top;
    if (dx < 0 || dx >= geometry.width || dy < 0 || dy >= geometry.height) {
        throw std::invalid_argument("flat target pixel outside full capture");
    }
    if (mode == FlatMode::Bypass) {
        return sample;
    }
    const auto gains = gainsAt(double(dx) + 0.5, double(dy) + 0.5, mode);
    Pixel output = sample.pixel();
    for (int c = 0; c < 3; ++c) output.rgb[c] = checkedFloat(output.rgb[c] * gains[c]);
    return ScannerSample(output, sample.domain_, map_, mode);
}

std::array<double,3> FlatField::gainsAt(double centerX, double centerY, FlatMode mode) const
{
    const auto& g = map_->geometry;
    if (!(centerX >= 0 && centerX < g.width && centerY >= 0 && centerY < g.height))
        throw std::invalid_argument("flat sample outside capture");
    if (mode == FlatMode::Bypass) return {1,1,1};
    if (mode != FlatMode::FullRGB && mode != FlatMode::BrightnessOnly)
        throw std::invalid_argument("unknown flat correction mode");
    const auto& gains = map_->gains;
    // Grid index zero sits half a cell in from the capture edge.
    const double ix = std::clamp(centerX * gains.width / g.width - 0.5, 0.0, double(gains.width-1));
    const double iy = std::clamp(centerY * gains.height / g.height - 0.5, 0.0, double(gains.height-1));
    return {bilinear(gains,ix,iy,0,mode), bilinear(gains,ix,iy,1,mode), bilinear(gains,ix,iy,2,mode)};
}

const FlatDiagnostics& FlatField::diagnostics() const
{
    return map_->diagnostics;
}

FlatGainGrid FlatField::gainGrid() const
{
    return {map_->gains.width, map_->gains.height, map_->gains.pixels};
}

}  // namespace cineprint
