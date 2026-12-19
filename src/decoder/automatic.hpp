// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "flat_profile.hpp"
#include <atomic>
#include <stdexcept>

namespace cineprint {
// The adapter owns one immutable native decoded image for the acquisition.
// An empty mask records unknown sensor clipping. Reading may throw to cancel.
struct NativeReference {
    std::function<Pixel(int, int)> read;
    std::vector<ClipMask> clipped;
    bool confirmedUnclipped = false;
    const std::atomic<bool> *cancel = nullptr;
    void checkCanceled() const {
        if (cancel && cancel->load())
            throw std::runtime_error("Calibration canceled");
    }
    Pixel pixel(int x, int y) const {
        checkCanceled();
        return read(x, y);
    }
};

// A reference without adequate illuminated support can be explained separately
// from clipping, an unavailable native frame, or a failed calibration write.
class NoRepresentativeArea : public std::domain_error {
public:
    using std::domain_error::domain_error;
};

class ApertureNotDetected : public NoRepresentativeArea {
public:
    using NoRepresentativeArea::NoRepresentativeArea;
};

enum class BaseOrigin { ManualRegion, ClearFilm, EstimatedMargin, EstimatedContent };
enum class ClipEvidence { Unknown, Confirmed, SensorFlags };

inline constexpr int legacyReplayLimit=4096;
inline constexpr int extendedReplayLimit=16384;
// Zero means the manual patch requires reacquisition for a new correction.
std::size_t retainedFilmSamples(Geometry capture, Rectangle patch, BaseOrigin origin);

struct FilmGrid {
    // The adapter removes padding before discovery. These edges are relative
    // to the resulting scan, with the original fractional gate offset retained.
    std::array<double,4> valid{};
    std::function<RGB(RGB,int,int)> correct;
    bool filmFlat=false;
};

struct FilmSelection {
    Rectangle patch, statistics;
    BaseOrigin origin;
};

// Input has already passed the native geometry check at the state boundary.
struct PointSelection {
    Rectangle area;
    bool margin;
};
PointSelection selectReversalPoint(Geometry, const NativeReference& linear, bool white,
                                   const FlatProfile* activeFlat,const FilmGrid* mapped=nullptr);
struct FlatSelection {
    Rectangle region;
    // Reuse the exact map that passed the local dust check, if one was needed.
    std::optional<FlatField> checked;
};
FlatSelection selectAutomaticFlat(Geometry, const ReconstructionSettings &, const NativeReference &);
Rectangle automaticFlatRegion(Geometry, const ReconstructionSettings &, const NativeReference &);
FilmSelection selectFilmReference(Geometry, const ReconstructionSettings &, const NativeReference &,
                                  const FlatProfile *emptyGate, bool identifiedClear, float minimumSignal = 0,
                                  std::optional<Rectangle> statisticsOverride = {},const FilmGrid* mapped=nullptr);
} // namespace cineprint
