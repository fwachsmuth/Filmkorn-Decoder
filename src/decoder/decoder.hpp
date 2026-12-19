// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "geometry.hpp"
#include "automatic.hpp"
#include "film_base.hpp"
#include "flat_profile.hpp"
#include <mutex>

namespace cineprint {
enum class InversionPolicy { Photographic, Strict };
enum class PositiveOutput { Intermediate, Linear };

struct DecoderInput {
    Geometry capture{};
    ReconstructionSettings reconstruction;
    Acquisition acquisition = Acquisition::Other;
    std::string roll;
};

struct ScannerWhite {
    struct Cell {
        std::uint32_t index;
        std::array<RGB,9> samples;
    };
    Rectangle area;
    std::string source, scannerKey;
    double frame;
    bool manual, clippingKnown;
    std::vector<Cell> cells;
    std::string serialize() const;
    static ScannerWhite deserialize(std::string_view);
};

struct ReversalPoint {
    Rectangle area{};
    std::string source, inputKey;
    double frame=0;
    bool manual=false, margin=false, clippingKnown=false;
    std::vector<RGB> samples;
    // Derived once on acquisition, flat replacement or restore. Never serialized.
    std::array<float,7> levels{}; // bypass, full, brightness, matched gate, then three WB paths
};
struct ReversalLevels {
    std::optional<ReversalPoint> black, white, proposal;
    bool proposingWhite=false, bypass=false;
    std::string gateIdentity;
    std::shared_ptr<const ScannerWhite> scannerWhite;
    std::array<RGB,3> whiteGains{}; // derived from the embedded reference
};
struct ReversalTransform {
    RGB gate{1,1,1};
    float black=0, gain=1;
    bool mono=false;
    Pixel apply(Pixel) const;
};
struct DecoderSettings {
    std::optional<DecoderInput> input;
    FlatMode flat = FlatMode::Bypass;
    bool negative = false;
    std::optional<Rectangle> picture;
    InversionPolicy policy = InversionPolicy::Photographic;
    PositiveOutput output = PositiveOutput::Intermediate;
    FilmCurve model = FilmCurve::StraightLine;
    std::array<ChannelCurve,3> color{{{.6f,1,0},{.6f,1,0},{.6f,1,0}}};
    std::optional<ChannelCurve> monochrome;
    RGB weights{1,1,1};
    bool reversal=false, reversalMono=false;
    float reversalStops=0;
    bool scannerWB=false;
};

struct LockedFlat {
    std::string bytes;
    FlatProfile profile;
};
RGB gateScale(const LockedFlat&);

struct LockedBase {
    FilmBaseState value;
    std::string provenance;
};

struct PairedReference {
    LockedBase raw;
    BaseOrigin origin;
    ClipEvidence clipping;
    FlatMode correctedMode = FlatMode::Bypass;
    std::optional<RGB> corrected;
    std::string correctedKey;
    std::vector<RGB> samples; // Exact native row-major RGB. V10 retains the full five-cell patch.
};

// Each edit produces a candidate. Old snapshots and renders retain their locks.
class DecoderState {
public:
    // The existing constructor belongs to v1/v2 callers. New callers opt in.
    enum class FullCaptureVersion { V4, V5, V6, V7 };
    static DecoderState fullCapture(FullCaptureVersion version=FullCaptureVersion::V5);
    bool processesFullCapture() const { return contract_ != Contract::PictureMatte; }
    bool selectsFlatOutput() const { return contract_ == Contract::SelectedFlatOutput || usesConfiguredScanner(); }
    bool usesConfiguredScanner() const { return contract_ == Contract::ConfiguredScannerOutput || supportsBrightnessAnchor(); }
    bool supportsBrightnessAnchor() const { return contract_ == Contract::RollBrightness || supportsBalance(); }
    bool supportsBalance() const { return contract_ == Contract::RollBalance; }
    enum class BrightnessOrigin { Pending, RepresentativeFrame, Fallback };
    BrightnessOrigin brightnessOrigin() const { return brightnessOrigin_; }
    bool pendingRollSetup() const { return supportsBalance() && brightnessOrigin_==BrightnessOrigin::Pending; }
    float brightnessAnchor() const { return brightnessAnchor_; }
    enum class BalanceOrigin { Pending, Measured, Skipped, Fallback };
    BalanceOrigin balanceOrigin() const { return balanceOrigin_; }
    const std::string& balanceSource() const { return balanceSource_; }
    double balanceFrame() const { return balanceFrame_; }
    const std::optional<RGB>& balance() const { return balance_; }
    bool balanceInput() const;
    const ReversalLevels& levels() const;
    bool hasReversal() const { return bool(levels_); }
    float pointValue(const ReversalPoint&) const;
    ReversalTransform reversalTransform() const;
    DecoderState measureScannerWhite(const PreviewRequest&,const NativeReference&,double,std::string,
                                     std::optional<Rectangle> manual={}) const;
    DecoderState withScannerWhite(ScannerWhite) const;
    bool scannerWBActive() const;
    DecoderState suggestPoint(const PreviewRequest&,const NativeReference&,double,std::string,
                              bool white,std::optional<Rectangle> manual={}) const;
    enum class LevelEdit { Accept, Discard, ClearBlack, ClearWhite, Compare, MatchGate };
    DecoderState editLevels(LevelEdit) const;
    DecoderSettings renderSettings() const;
    DecoderState initializeBrightness(const PreviewRequest&, const NativeReference&) const;
    bool passesSourceThrough() const {
        return !settings_.negative && settings_.flat==FlatMode::Bypass &&
               !(usesConfiguredScanner() && settings_.input);
    }
    DecoderState withoutLocks() const;
    const std::optional<Rectangle>& analysisArea() const { return analysisArea_; }
    const std::shared_ptr<const PairedReference>& reference() const { return pair_; }
    DecoderState withAnalysisArea(Rectangle) const;
    DecoderState useAutomaticArea() const;
    bool analysisOverridden() const { return analysisOverride_; }
    DecoderState acquireEmptyGate(const PreviewRequest&, FlatProfileConfig, const NativeReference&,
                                  bool identifiedEmptyGate) const;
    DecoderState analyzeFilm(const PreviewRequest&, const NativeReference&, double frame,
                             std::string source, bool identifiedClear = false) const;
    DecoderState enableNegative(const PreviewRequest&, const NativeReference&, double frame,
                                std::string source) const;
    DecoderState measureRegion(const PreviewRequest&, const NativeReference&, Rectangle,double frame,
                               std::string source,std::optional<FlatMode> mode={}) const;
    DecoderState replaceFlatAndReacquire(std::string bytes, const PreviewRequest&, const NativeReference&,
                                         Rectangle patch,double frame,std::string source,std::optional<FlatMode> mode={}) const;
    DecoderState changePairedMode(FlatMode, const PreviewRequest* = nullptr,
                                  const NativeReference* = nullptr, std::string source = {}) const;
    const DecoderSettings& settings() const { return settings_; }
    const std::shared_ptr<const LockedFlat>& flat() const { return flat_; }
    const std::optional<LockedBase>& base() const { return base_; }
    DecoderState configure(DecoderSettings next) const;
    DecoderState withFlat(std::string bytes) const;
    DecoderState measureFlat(const PreviewRequest&, const FlatProfileConfig&, const std::function<Pixel(int,int)>& nativeSource,
                             const std::vector<ClipMask>& clipping, bool verifiedUnclipped) const;
    DecoderState measureBase(const PreviewRequest&, Rectangle patch, double frame, std::string provenance,
                             const std::function<Pixel(int,int)>& nativeSource, bool verifiedUnclipped) const;
    DecoderState supplyBase(RGB correctedBase, std::string provenance) const;
    std::string serialize() const;
    static DecoderState deserialize(std::string_view bytes);
    std::string baseDependency() const;
private:
    DecoderState reacquired(const DecoderState&,const PreviewRequest&,const NativeReference&,Rectangle,double,std::string) const;
    enum class Contract { PictureMatte, LinearFlatOutput, SelectedFlatOutput, ConfiguredScannerOutput, RollBrightness, RollBalance };
    DecoderState measureBrightness(const PreviewRequest&, const NativeReference&) const;
    DecoderState initializeRoll(const PreviewRequest&,const NativeReference&,double,std::string) const;
    void validateBalance() const;
    std::shared_ptr<const ReversalLevels> levels_;
    void deriveLevels(ReversalLevels&) const;
    void deriveScannerWhite(ReversalLevels&) const;
    void validateReversal() const;
    BalanceOrigin balanceOrigin_=BalanceOrigin::Pending;
    std::string balanceSource_;
    double balanceFrame_=0;
    BrightnessOrigin brightnessOrigin_=BrightnessOrigin::Pending;
    std::optional<RGB> balance_;
    float brightnessAnchor_=-3.5f;
    Contract contract_ = Contract::PictureMatte;
    bool analysisOverride_ = false;
    std::optional<Rectangle> analysisArea_;
    std::shared_ptr<const PairedReference> pair_;
    const FlatProfile* analysisFlat() const;
    std::string dependencyFor(FlatMode) const;
    void activatePair();
    void validatePair(bool verifyReplay) const;
    void replayPair(FlatMode);
    DecoderState acquirePair(const PreviewRequest&, const NativeReference&, Rectangle,double frame,
                             std::string source, BaseOrigin) const;
    DecoderSettings settings_;
    std::shared_ptr<const LockedFlat> flat_;
    std::optional<LockedBase> base_;
    friend class DecoderPlan;
    friend class DecoderInstance;
    bool baseMatchesInput() const;
    void restoreBase(FilmBaseState base, std::string provenance);
    void validateBaseResponse() const;
    DecoderState lockBase(FilmBaseState base, std::string provenance) const;
};

// Compare/exchange publication also rejects calibration completed on a stale source.
class DecoderInstance {
public:
    using Snapshot = std::shared_ptr<const DecoderState>;
    Snapshot snapshot() const;
    void publish(const Snapshot& expected, DecoderState candidate);
    void publish(const Snapshot& expected, DecoderState candidate, const std::atomic<bool>* cancel);
    // Record a first conversion request before acquisition so failure remains visible to delivery.
    void requestNegative(const Snapshot& expected, const PreviewRequest&, const NativeReference&,
                         double frame, std::string source);
private:
    Snapshot commit(const Snapshot& expected, DecoderState candidate, const std::atomic<bool>* cancel);
    mutable std::mutex mutex_;
    Snapshot current_ = std::make_shared<const DecoderState>();
};

float encodeIntermediate(float linear);

class DecoderPlan {
public:
    DecoderPlan(const struct CalibrationRecord&,const PreviewRequest&);
    const DecoderSettings& settings() const { return settings_; }
    const std::optional<CaptureMapping>& mapping() const { return mapping_; }
    const ReconstructionSettings& reconstruction() const;
    const FlatProfile& profile() const;
    bool encodeFlat() const { return encodeFlat_; }
    const ReversalTransform& reversalTransform() const { return reversal_; }
    RGB baseRGB() const { return base_; }
    Rectangle picture() const { return picture_; }
    DecoderPlan(const DecoderState& state, const PreviewRequest& host);
    Pixel pixel(Pixel decoded, int x, int y, ClipMask unusable = {}) const;
    // A backend can resume at finishPixel only if it matched the CPU rounding
    // through scanner reconstruction, flat correction and the density limit.
    Pixel preparePixel(Pixel decoded, int x, int y) const;
    Pixel finishPixel(Pixel prepared, int x, int y, ClipMask unusable = {}) const;
    // Private result is returned only after the whole frame succeeds.
    std::vector<Pixel> render(const std::vector<Pixel>& topLeftSource,
                              const std::vector<ClipMask>& unusable = {}) const;
    bool outsideMonitoringRange() const { return rangeWarning_; }
    const std::string& monitoringAdvice() const { return advice_; }
private:
    friend class DecoderState;
    enum class Purpose { Delivery, BrightnessProbe };
    DecoderPlan(const DecoderState&,const PreviewRequest&,Purpose);
    void checkMonitoringRange(float peak);
    DecoderSettings settings_;
    Geometry raster_;
    std::optional<CaptureMapping> mapping_;
    Rectangle picture_{},support_{};
    RGB base_{};
    bool encodeFlat_ = false;
    ReversalTransform reversal_;
    std::shared_ptr<const class DecoderSignalPath> path_;
    std::optional<NegativeConversion> inverse_;
    std::string advice_;
    bool rangeWarning_=false;
};
}
