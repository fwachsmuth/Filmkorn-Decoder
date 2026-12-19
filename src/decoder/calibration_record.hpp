// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "decoder.hpp"

namespace cineprint {

// Quality describes the explicit read. A later render supplies no evidence about it.
enum class Evidence : std::uint8_t { Unknown, Verified, Conflict };
enum class ReferenceScale : std::uint8_t { Unknown, Working, Native };
struct ReferenceQuality {
    Evidence original=Evidence::Unknown;
    Evidence fullPlayback=Evidence::Unknown;
    Evidence nonDraft=Evidence::Unknown;
    ReferenceScale scale=ReferenceScale::Unknown;
    void validate() const;
};

enum class ReferenceRole : std::uint8_t {
    Gate, FilmBase, Brightness, Balance, Black, White, Proposal, ScannerWhite
};
enum class ReferenceOrigin : std::uint8_t {
    Automatic, Marked, ClearFilm, Margin, Picture, BlankNegative, MarkedBlankNegative
};

inline bool blankNegative(ReferenceOrigin origin)
{
    return origin==ReferenceOrigin::BlankNegative || origin==ReferenceOrigin::MarkedBlankNegative;
}

// A centered uniform fit of the optical aspect in this raster specifies
// the exact fractional edges. Support is the actual half-open measurement area.
struct ReferenceRecord {
    ReferenceRole role{};
    ReferenceOrigin origin{};
    Geometry raster{};
    Rectangle support{};
    ReferenceQuality quality;
    ClipEvidence clipping=ClipEvidence::Unknown;
    double time=0;
    std::string sourceDigest;
    std::string dependency;
    std::uint8_t sampler=1;
};

enum class ScannerKind : std::uint8_t { Filmkorn=1, Custom=2 };
enum class FrameSource : std::uint8_t { Unresolved, Filmkorn, UnpaddedReference };
struct OpticalFrame {
    FrameSource source=FrameSource::Unresolved;
    int across=0, down=0;
    Evidence registration=Evidence::Unknown;
    Evidence orientation=Evidence::Unknown;
    std::string mode; // Empty until the physical scanner mode is independently known.
};

struct ScannerRecipe {
    ScannerKind kind{};
    std::string label;
    std::optional<std::string> transform;
    ReconstructionSettings reconstruction() const;
};

struct SpatialReplay {
    RGB raw, corrected;
    std::string rawIdentity, correctedIdentity;
};

struct FilmRead {
    PreviewRequest host;
    const NativeReference& source;
    ReferenceQuality quality;
    double time;
    std::string digest;
};
// The lender keeps the original Source alive until the next request.
using FilmReread=std::function<FilmRead(const ReferenceRecord&)>;
enum class FilmAction { Initialize, Analyze, ClearFilm, MarkedBase, Brightness, AverageFrame, Black, White };
struct FilmLock {
    std::vector<RGB> samples;
    RGB raw{},corrected{};
    float matched=0;
    std::string identity;
};
struct NumericMask {
    RGB value;
    std::string source,dependency;
};
struct StatisticsArea {
    Geometry raster;
    Rectangle area;
};
struct FilmCalibration {
    bool negative=false,mono=false,separate=false;
    FilmCurve model=FilmCurve::CalibratedToe;
    float gamma=.6f,minimum=0,trim=0;
    RGB gammas{.6f,.6f,.6f},weights{1,1,1};
    bool reversalMono=false,bypass=false;
    float reversalTrim=0;
    std::optional<FilmLock> base,black,white;
    std::optional<NumericMask> numeric;
    std::optional<StatisticsArea> statistics;
    using Brightness=DecoderState::BrightnessOrigin;
    using Balance=DecoderState::BalanceOrigin;
    Brightness brightness=Brightness::Pending;
    Balance balance=Balance::Pending;
    float anchor=-3.5f;
    RGB gains{1,1,1};
    bool pending() const { return brightness==Brightness::Pending; }
    bool hasBase() const { return base.has_value() || numeric.has_value(); }
};

// This family has no declared capture raster. Keeping it separate prevents
// an implicit conversion to the native-only measurement path.
struct CalibrationRecord {
    static constexpr std::string_view header="FILMKORN_DECODER 11\n";
    ScannerRecipe signal;
    OpticalFrame frame;
    std::string roll="Current roll";
    InversionPolicy policy=InversionPolicy::Strict;
    PositiveOutput output=PositiveOutput::Intermediate;
    std::vector<ReferenceRecord> references;

    FlatMode mode=FlatMode::FullRGB;
    bool enabled=false, reversal=false;
    std::string matchedGate;
    const std::shared_ptr<const LockedFlat>& gate() const { return gate_; }
    CalibrationRecord acquireGate(const PreviewRequest&,const NativeReference&,ReferenceQuality,
                                  double time,std::string digest,std::optional<Rectangle> marked={},
                                  const FilmReread& reread={}) const;
    CalibrationRecord acquireBlankNegative(const FilmRead&,std::optional<Rectangle> marked={},
                                            const FilmReread& reread={}) const;
    bool hasFilmFlat() const;
    std::string correction() const;
    CalibrationRecord withCorrection(std::string_view,const FilmReread& reread={}) const;
    CaptureMapping mapping(const PreviewRequest&) const;
    // Supplied scanner-linear triplets in row order, before spatial correction.
    std::vector<RGB> patch;
    SpatialReplay replay() const;
    std::optional<FilmCalibration> film;
    CalibrationRecord measureFilm(FilmAction,const FilmRead&,std::optional<Rectangle> marked={}) const;
    CalibrationRecord withNumericMask(RGB,std::string provenance) const;
    void refreshFilm(const FilmReread& reread={});
    bool needsOriginalFilm() const;
    void validateFilm() const;
    const ReferenceRecord* reference(ReferenceRole) const;
    void forgetReference(ReferenceRole);
    RGB effectiveBase() const;
    DecoderSettings filmSettings() const;
    ReversalTransform filmLevels() const;
    void validateSpatial() const;
    static CalibrationRecord select(ScannerRecipe);
    std::string dependency(ReferenceRole) const;
    std::string serialize() const;
    static CalibrationRecord deserialize(std::string_view);
private:
    std::shared_ptr<const LockedFlat> gate_;
    void validateSetup() const;
    void setReference(ReferenceRecord);
    std::string maskKey() const;
    FilmLock calculateLock(const ReferenceRecord&,const std::vector<RGB>&,const NativeReference*) const;
    std::string lockIdentity(const ReferenceRecord&,const FilmLock&) const;
    CalibrationRecord acquireSpatial(const FilmRead&,std::optional<Rectangle>,ReferenceOrigin) const;
    void installGate(std::string);
    void replaceGateReference(const ReferenceRecord&);
    const ReferenceRecord& gateReference() const;
    std::string patchIdentity(const ReferenceRecord&) const;
};
}
