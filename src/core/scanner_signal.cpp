// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "cineprint.hpp"
#include "numeric.hpp"
#include "precision.hpp"

#include <algorithm>
#include <tuple>
#include <utility>

namespace cineprint {
namespace {

void validateInverse(const Matrix3& inverse)
{
    double largest = 0;
    for (const auto& row : inverse) {
        for (float coefficient : row) {
            if (!std::isfinite(coefficient)) {
                throw std::invalid_argument("nonfinite inverse matrix coefficient");
            }
            largest = std::max(largest, std::abs(double(coefficient)));
        }
    }
    if (largest == 0) {
        throw std::invalid_argument("zero inverse matrix");
    }

    std::array<std::array<double, 3>, 3> normalized{};
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t col = 0; col < 3; ++col) {
            normalized[row][col] = inverse[row][col] / largest;
        }
    }
    const auto& a = normalized[0];
    const auto& b = normalized[1];
    const auto& c = normalized[2];
    const double determinant = a[0] * (b[1] * c[2] - b[2] * c[1])
                             - a[1] * (b[0] * c[2] - b[2] * c[0])
                             + a[2] * (b[0] * c[1] - b[1] * c[0]);
    if (std::abs(determinant) <= 1e-12) {
        throw std::invalid_argument("singular or numerically singular inverse matrix");
    }
}

}  // namespace

bool SignalDomain::operator==(const SignalDomain& other) const
{
    return std::tie(scannerSetup, channelBasis, units, gainExposureConvention)
        == std::tie(other.scannerSetup, other.channelBasis, other.units,
                    other.gainExposureConvention);
}

ScannerSample::ScannerSample(Pixel pixel, std::shared_ptr<const SignalDomain> domain,
                             std::shared_ptr<const FlatMap> flat, FlatMode mode)
    : pixel_(pixel), domain_(std::move(domain)), flat_(std::move(flat)), mode_(mode)
{
}

bool ScannerSample::compatibleWith(const ScannerSample& other) const
{
    return domain() == other.domain() && flat_ == other.flat_ && mode_ == other.mode_;
}

float decodeIntermediate(float x)
{
    if (!std::isfinite(x)) throw std::domain_error("Nonfinite Intermediate code");
    return checkedFloat(x<=.02740668 ? double(x)/10.44426855 : std::exp2(double(x)/.07329248-7)-.0075);
}

ScannerSignalReconstruction::ScannerSignalReconstruction(ReconstructionSettings settings)
    : decodedSource_(std::move(settings.decodedSource)), intermediate_(decodedSource_==managedTechnicalV1),
      domain_(std::make_shared<const SignalDomain>(std::move(settings.scannerDomain))),
      blackLevel_(settings.blackLevel), black_(settings.decodedBlack),
      inverse_(settings.inverse), scale_(settings.scale)
{
    if (decodedSource_.empty() || domain_->scannerSetup.empty() || domain_->channelBasis.empty()
        || domain_->units.empty() || domain_->gainExposureConvention.empty()) {
        throw std::invalid_argument("incomplete scanner or decoded signal domain");
    }
    if (!positiveFinite(scale_)) {
        throw std::invalid_argument("invalid scanner scale");
    }
    switch (blackLevel_) {
    case BlackLevel::RemovedUpstream:
    case BlackLevel::SubtractDecodedOffset:
        break;
    default:
        throw std::invalid_argument("unknown black-level policy");
    }
    for (float b : black_) {
        if (!std::isfinite(b) || (blackLevel_ == BlackLevel::RemovedUpstream && b != 0)) {
            throw std::invalid_argument("black offset conflicts with selected policy");
        }
    }
    if (inverse_) {
        validateInverse(*inverse_);
    }
}

ScannerSample ScannerSignalReconstruction::reconstruct(Pixel decoded,
                                                       std::string_view decodedSource) const
{
    if (decodedSource != decodedSource_) {
        throw std::invalid_argument("incompatible decoded source configuration");
    }
    for (float component : decoded.rgb) {
        if (!std::isfinite(component)) {
            throw std::domain_error("nonfinite decoded RGB");
        }
    }
    // Reference readers and CPU renders receive the original host float values.
    // Recover binary32 linear RGB once, before black, scale, spatial gain or inversion.
    if (intermediate_)
        for (auto& component : decoded.rgb) component=decodeIntermediate(component);
    if (!inverse_ && blackLevel_ == BlackLevel::RemovedUpstream && scale_ == 1) {
        return ScannerSample(decoded, domain_);
    }

    // Black belongs to the decoded channels. Each matrix row needs the same
    // three inputs, with their offsets removed before the channels mix.
    const RGB input = decoded.rgb;
    for (int i = 0; i < 3; ++i) {
        if (inverse_ || black_[i] != 0) {
            RGB identityRow{};
            identityRow[i] = 1;
            decoded.rgb[i] = reconstructRow(input, black_, inverse_ ? (*inverse_)[i] : identityRow, scale_);
        } else {
            decoded.rgb[i] = checkedFloat(double(scale_) * input[i]);
        }
    }
    return ScannerSample(decoded, domain_);
}

}  // namespace cineprint
