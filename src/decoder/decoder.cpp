// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "calibration_record.hpp"
#include "record_io.hpp"
#include "numeric.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <exception>
#include <cstring>
#include <limits>
#include <numeric>
#include <utility>

namespace cineprint {
namespace {
constexpr float codeStep = float(1.0/3839.0);
constexpr std::array<double,3> unity{1,1,1};

const DecoderInput& requireInput(const DecoderSettings& s)
{
    if (!s.input) throw std::invalid_argument("Select the scanner input");
    return *s.input;
}

void textField(const std::string& value)
{
    if (value.empty() || value.size()>4096 || value.find_first_of("\r\n\0",0,3)!=std::string::npos)
        throw std::invalid_argument("Missing or invalid scanner, roll or reference identification");
}

void validateSettings(const DecoderSettings& s,bool allowLegacyLinear)
{
    if (s.flat!=FlatMode::Bypass && s.flat!=FlatMode::FullRGB && s.flat!=FlatMode::BrightnessOnly)
        throw std::invalid_argument("Invalid flat correction mode");
    if (s.policy!=InversionPolicy::Photographic && s.policy!=InversionPolicy::Strict)
        throw std::invalid_argument("Invalid inversion policy");
    if (s.output!=PositiveOutput::Linear && s.output!=PositiveOutput::Intermediate)
        throw std::invalid_argument("Invalid positive output transfer");
    // Validate saved response controls even when a stage is off.
    const auto identity = scannerInput(ScannerInputPreset::Native,"Response validation");
    const auto anchor = ScannerSignalReconstruction(identity).reconstruct({{1,1,1},1},identity.decodedSource);
    NegativeConversion color(anchor,s.model,s.color);
    NegativeConversion mono(anchor,s.model,s.monochrome.value_or(ChannelCurve{1,1,0}),s.weights);
    if (!s.input) {
        if (s.picture) throw std::invalid_argument("Select a capture before locking its picture");
        return;
    }
    const auto& input=*s.input;
    const auto& r=input.reconstruction;
    if (!supportedRaster(input.capture) || (s.picture && !withinCapture(*s.picture,input.capture)))
        throw std::invalid_argument("Invalid capture or native picture");
    textField(input.roll);
    textField(r.decodedSource);
    textField(r.scannerDomain.scannerSetup);
    textField(r.scannerDomain.channelBasis);
    textField(r.scannerDomain.units);
    textField(r.scannerDomain.gainExposureConvention);
    const ScannerSignalReconstruction validated(r);
    const auto expected=nativeCapture(input.acquisition);
    if (!expected && r.decodedSource==managedTechnicalV1)
        throw std::invalid_argument("Managed input requires a Filmkorn 4K or 2K capture");
    if (!expected) return;
    const auto tech=scannerInput(ScannerInputPreset::FilmkornTechnicalV1,r.scannerDomain.scannerSetup);
    const auto native=scannerInput(ScannerInputPreset::Native,r.scannerDomain.scannerSetup);
    // Only the pre-V7 record reader and its original fixtures need the old linear preset.
    const bool technical=r.decodedSource==managedTechnicalV1 || (allowLegacyLinear && r.decodedSource==tech.decodedSource);
    if (!(input.capture==*expected) || r.scannerDomain.channelBasis!=tech.scannerDomain.channelBasis
        || r.scannerDomain.gainExposureConvention!=tech.scannerDomain.gainExposureConvention
        || r.scannerDomain.units!=tech.scannerDomain.units || r.blackLevel!=BlackLevel::RemovedUpstream
        || r.inverse || !((technical && r.scale==tech.scale)
                       || (r.decodedSource==native.decodedSource && r.scale==native.scale)))
        throw std::invalid_argument("Select the matching Filmkorn 12-bit acquisition and verified decode");
}

void compatibleFlat(const DecoderInput& input, const FlatProfileConfig& p)
{
    if (!(p.geometry==input.capture) || filmBaseInputKey(p.reconstruction)!=filmBaseInputKey(input.reconstruction))
        throw std::invalid_argument("Flat belongs to a different scanner input or capture. Restore the setup or lock a matching flat");
}

void validateBasePatch(Rectangle patch, Geometry capture)
{
    if (!withinCapture(patch,capture))
        throw std::invalid_argument("Draw the film-base area inside the capture");
}

// Positive finite binary32 values sort in unsigned bit order. Select the two
// central ranks exactly, using the high and low 16 bits in separate passes.
// Both passes read the same immutable native source and spatial correction.
template<class Read> RGB largePatchMedian(Rectangle r,const Read& read,bool signedValues=false)
{
    constexpr unsigned bins=1u<<16;
    using Histogram=std::array<std::uint32_t,bins>;
    std::vector<Histogram> counts(6);
    const unsigned size=(r.right-r.left)*(r.bottom-r.top);
    std::array<std::uint32_t,6> ranks{},prefix{};
    for (unsigned i=0;i<6;++i) ranks[i]=(size-1+i%2)/2;
    for (unsigned pass=0;pass<2;++pass) {
        for (auto& h:counts) h.fill(0);
        for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) {
            const RGB pixel=read(x,y);
            for (unsigned c=0;c<3;++c) {
                std::uint32_t bits;
                std::memcpy(&bits,&pixel[c],sizeof(bits));
                if (signedValues) bits^=(bits>>31) ? 0xffffffffu : 0x80000000u;
                if (!pass) ++counts[c*2][bits>>16];
                else for (unsigned i=c*2;i<c*2+2;++i)
                    if ((bits>>16)==prefix[i]) ++counts[i][bits&65535];
            }
        }
        for (unsigned i=0;i<6;++i) {
            const auto& h=counts[pass ? i : i-i%2];
            unsigned bucket=0;
            while (bucket<bins && ranks[i]>=h[bucket]) ranks[i]-=h[bucket++];
            if (bucket==bins) throw std::runtime_error("Film-base source changed. Measure again.");
            prefix[i]=(prefix[i]<<16)|bucket;
        }
    }
    RGB result;
    for (unsigned c=0;c<3;++c) {
        float middle[2];
        if (signedValues) for (int i=2*c;i<2*c+2;++i)
            prefix[i]^=(prefix[i]>>31) ? 0x80000000u : 0xffffffffu;
        std::memcpy(middle,prefix.data()+2*c,sizeof(middle));
        result[c]=float((double(middle[0])+middle[1])*.5);
    }
    return result;
}

bool sameBaseLock(const LockedBase& left, const LockedBase& right)
{
    const auto& a=left.value;
    const auto& b=right.value;
    if (left.provenance!=right.provenance || a.inputKey!=b.inputKey || a.rgb!=b.rgb
        || !(a.geometry==b.geometry) || a.measurementTime!=b.measurementTime
        || a.measured.has_value()!=b.measured.has_value()) return false;
    return !a.measured || (a.measured->left==b.measured->left && a.measured->top==b.measured->top
        && a.measured->right==b.measured->right && a.measured->bottom==b.measured->bottom);
}

bool inside(Rectangle r, int x, int y)
{
    return x>=r.left && x<r.right && y>=r.top && y<r.bottom;
}

RGB correctedFloor(const std::array<double,3>& gains)
{
    // One scanner code above black gets the same local gain as the scan.
    // A fixed floor after correction would change the density limit across the frame.
    RGB floor{};
    for (int c=0;c<3;++c) floor[c]=checkedFloat(codeStep*gains[c]);
    return floor;
}
}

class DecoderSignalPath {
public:
    explicit DecoderSignalPath(const DecoderState& state)
        : DecoderSignalPath(requireInput(state.settings()).reconstruction,state.settings().flat,state.flat())
    {
        if (mode_!=FlatMode::Bypass) compatibleFlat(*state.settings().input,flat_->profile.config);
    }

    DecoderSignalPath(ReconstructionSettings settings,FlatMode mode,std::shared_ptr<const LockedFlat> flat)
        : reconstruction_(std::move(settings)), scanner_(reconstruction_),
          domain_(std::make_shared<const SignalDomain>(scanner_.domain())), mode_(mode), flat_(std::move(flat))
    {
        if (mode_!=FlatMode::Bypass && !flat_)
            throw std::invalid_argument("Lock an empty gate or turn off flat correction");
    }
    const ReconstructionSettings& reconstruction() const { return reconstruction_; }
    const FlatProfile& profile() const { return flat_->profile; }

    std::array<double,3> gains(double x, double y) const
    {
        return mode_==FlatMode::Bypass ? unity : flat_->profile.flat.gainsAt(x,y,mode_);
    }

    ScannerSample bind(Pixel p) const
    {
        return ScannerSample(p,domain_,mode_==FlatMode::Bypass ? nullptr : flat_->profile.flat.map_,mode_);
    }

    ScannerSample sample(Pixel decoded, const std::array<double,3>& g) const
    {
        auto s=scanner_.reconstruct(decoded,reconstruction_.decodedSource);
        if (mode_==FlatMode::Bypass) return s;
        auto p=s.pixel();
        for (int c=0;c<3;++c) p.rgb[c]=checkedFloat(p.rgb[c]*g[c]);
        return bind(p);
    }

    std::array<double,3> gainBound(bool upper) const
    {
        if (mode_==FlatMode::Bypass) return unity;
        const auto& d=flat_->profile.flat.diagnostics();
        if (mode_==FlatMode::BrightnessOnly) {
            const double b=upper ? d.maximumBrightnessGain : d.minimumBrightnessGain;
            return {b,b,b};
        }
        const auto& b=upper ? d.maximumRGBGain : d.minimumRGBGain;
        return {b[0],b[1],b[2]};
    }
private:
    ReconstructionSettings reconstruction_;
    ScannerSignalReconstruction scanner_;
    std::shared_ptr<const SignalDomain> domain_;
    FlatMode mode_;
    std::shared_ptr<const LockedFlat> flat_;
};

float encodeIntermediate(float x)
{
    if (!std::isfinite(x)) throw std::domain_error("Nonfinite linear positive");
    if (double(x)*10.44426855 < -double(std::numeric_limits<float>::max()))
        throw std::overflow_error("Intermediate negative branch exceeds float32. Select Linear for this master");
    return checkedFloat(x<=.00262409 ? double(x)*10.44426855 : (std::log2(double(x)+.0075)+7)*.07329248);
}

DecoderState DecoderState::configure(DecoderSettings next) const
{
    validateSettings(next,!supportsBalance());
    if (next.input && next.input->reconstruction.decodedSource==managedTechnicalV1 && !supportsBrightnessAnchor())
        throw std::invalid_argument("Use a fresh Decoder for managed input");
    if (processesFullCapture() && next.picture) throw std::invalid_argument("Full-capture records use a separate statistical area");
    DecoderState candidate=*this;
    candidate.settings_=std::move(next);
    if (candidate.settings_.reversal && !candidate.levels_)
        candidate.levels_=std::make_shared<const ReversalLevels>();
    if (processesFullCapture()) {
        const bool changedInput = bool(settings_.input)!=bool(candidate.settings_.input) ||
            (settings_.input && candidate.settings_.input && dependencyFor(FlatMode::Bypass)!=candidate.dependencyFor(FlatMode::Bypass));
        if (changedInput) {
            if (candidate.levels_) {
                if (candidate.levels_->proposal)
                    throw std::invalid_argument("Accept or discard the pending film point before changing scanner input.");
                candidate.levels_=std::make_shared<const ReversalLevels>();
                candidate.settings_.scannerWB=false;
            }
            candidate.balance_.reset();
            candidate.balanceOrigin_=BalanceOrigin::Pending;
            candidate.balanceSource_.clear();
            candidate.balanceFrame_=0;
            candidate.brightnessOrigin_=BrightnessOrigin::Pending;
            candidate.brightnessAnchor_=-3.5f;
            candidate.analysisArea_.reset();
            candidate.analysisOverride_=false;
            candidate.pair_.reset();
            candidate.base_.reset();
            if (candidate.flat_ && candidate.settings_.input) {
                try { compatibleFlat(*candidate.settings_.input,candidate.flat_->profile.config); }
                catch (const std::invalid_argument&) { candidate.flat_.reset(); }
            } else candidate.flat_.reset();
        }
        if (candidate.pair_) {
            if (candidate.settings_.flat!=FlatMode::Bypass && candidate.settings_.flat!=candidate.pair_->correctedMode)
                candidate.replayPair(candidate.settings_.flat);
            candidate.activatePair();
            candidate.validatePair(false);
        } else if (candidate.base_ && !candidate.baseMatchesInput()) {
            throw std::invalid_argument("Numeric base belongs to a different flat path. Acquire a paired film reference");
        } else if (candidate.base_) candidate.validateBaseResponse();
    }
    candidate.validateReversal();
    candidate.baseMatchesInput(); // Check redundant geometry if this edit reactivates a lock.
    return candidate;
}

DecoderState DecoderState::withFlat(std::string bytes) const
{
    auto profile=parseFlatProfile(bytes);
    compatibleFlat(requireInput(settings_),profile.config);
    DecoderState next=*this;
    next.flat_=std::make_shared<const LockedFlat>(LockedFlat{std::move(bytes),std::move(profile)});
    if (processesFullCapture() && (!flat_ || flat_->profile.identity!=next.flat_->profile.identity)) {
        if (levels_) {
            auto updated=std::make_shared<ReversalLevels>(*levels_);
            updated->gateIdentity.clear();
            next.deriveLevels(*updated);
            next.levels_=std::move(updated);
            next.validateReversal();
        }
        if (pair_) {
            next.replayPair(settings_.flat==FlatMode::Bypass ?
                (pair_->correctedMode==FlatMode::Bypass?FlatMode::FullRGB:pair_->correctedMode) : settings_.flat);
            next.activatePair();
            next.validatePair(false);
        } else if (base_ && !next.baseMatchesInput()) {
            throw std::invalid_argument("Replace the flat and reacquire a reference together");
        }
    }
    next.baseMatchesInput();
    return next;
}

DecoderState DecoderState::measureFlat(const PreviewRequest& host, const FlatProfileConfig& p, const std::function<Pixel(int,int)>& read,
                                       const std::vector<ClipMask>& clipping, bool verifiedUnclipped) const
{
    compatibleFlat(requireInput(settings_),p);
    requireNativeReference(p.geometry,host);
    const auto map=FlatField::calibrateDecoded(read,p.geometry,p.region,p.reconstruction,clipping,verifiedUnclipped);
    return withFlat(makeFlatProfile(p,map));
}

bool DecoderState::baseMatchesInput() const
{
    if (!base_ || !settings_.input || (settings_.flat!=FlatMode::Bypass && !flat_)) return false;
    if (base_->value.inputKey!=baseDependency()) return false;
    if (!(base_->value.geometry==settings_.input->capture))
        throw std::invalid_argument("Film-base capture contradicts its matching scanner dependency");
    if (settings_.flat!=FlatMode::Bypass) compatibleFlat(*settings_.input,flat_->profile.config);
    return true;
}

void DecoderState::restoreBase(FilmBaseState base, std::string provenance)
{
    textField(provenance);
    validateFilmBaseState(base);
    if (base.measured) validateBasePatch(*base.measured,base.geometry);
    if (base.inputKey.size()!=64 || base.inputKey.find_first_not_of("0123456789abcdef")!=std::string::npos)
        throw std::invalid_argument("Invalid combined film-base dependency");
    base_=LockedBase{std::move(base),std::move(provenance)};
    baseMatchesInput();
}

DecoderState DecoderState::lockBase(FilmBaseState base, std::string provenance) const
{
    DecoderState next=*this;
    next.pair_.reset();
    next.restoreBase(std::move(base),std::move(provenance));
    next.validateBaseResponse();
    return next;
}

DecoderState DecoderState::supplyBase(RGB correctedBase, std::string provenance) const
{
    return lockBase({requireInput(settings_).capture,correctedBase,baseDependency(),{},0},std::move(provenance));
}

DecoderState DecoderState::measureBase(const PreviewRequest& host, Rectangle r,double frame,std::string provenance,
                                      const std::function<Pixel(int,int)>& read,bool verifiedUnclipped) const
{
    if (processesFullCapture()) return acquirePair(host,{read,{},verifiedUnclipped},r,frame,std::move(provenance),BaseOrigin::ManualRegion);
    const auto& input=requireInput(settings_);
    requireNativeReference(input.capture,host);
    validateBasePatch(r,input.capture);
    if (!std::isfinite(frame) || !verifiedUnclipped)
        throw std::invalid_argument("Choose clear film that was not clipped during scanning");
    const DecoderSignalPath path(*this);
    const auto sample=[&](int x,int y) {
        const auto g=path.gains(x+.5,y+.5);
        auto s=path.sample(read(x,y),g);
        const auto rgb=s.pixel().rgb;
        for (float v:rgb) if (!(v>0) || !std::isfinite(v)) throw std::domain_error("Invalid film-base sample");
        if (settings_.policy==InversionPolicy::Photographic && input.acquisition!=Acquisition::Other) {
            const auto floor=correctedFloor(g);
            for (int c=0;c<3;++c) if (rgb[c]<=floor[c])
                throw std::domain_error("Film-base reference is at the scanner limit. Select measurable developed film");
        }
        return s;
    };
    RGB base;
    const int count=(r.right-r.left)*(r.bottom-r.top);
    if (count<=4096) {
        std::vector<ScannerSample> samples;
        samples.reserve(count);
        for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) samples.push_back(sample(x,y));
        base=measureFilmBase(samples).pixel().rgb;
    } else base=largePatchMedian(r,[&](int x,int y){return sample(x,y).pixel().rgb;});
    return lockBase({input.capture,base,baseDependency(),r,frame},std::move(provenance));
}

DecoderState DecoderState::fullCapture(FullCaptureVersion version)
{
    DecoderState state;
    if (version==FullCaptureVersion::V7) state.contract_=Contract::RollBalance;
    else if (version==FullCaptureVersion::V6) state.contract_=Contract::RollBrightness;
    else state.contract_=version==FullCaptureVersion::V4 ? Contract::SelectedFlatOutput : Contract::ConfiguredScannerOutput;
    return state;
}

DecoderState DecoderState::withoutLocks() const
{
    DecoderState empty;
    empty.contract_=contract_;
    if (levels_) empty.levels_=std::make_shared<const ReversalLevels>();
    return empty;
}

DecoderState DecoderState::withAnalysisArea(Rectangle area) const
{
    if (!processesFullCapture() || !withinCapture(area,requireInput(settings_).capture))
        throw std::invalid_argument("Select a statistical area within the full capture");
    DecoderState next=*this;
    next.analysisArea_=area;
    next.analysisOverride_=true;
    return next;
}

DecoderState DecoderState::useAutomaticArea() const
{
    if (!processesFullCapture()) throw std::invalid_argument("Automatic statistics require a full-capture configuration");
    auto next=*this;
    next.analysisOverride_=false;
    next.analysisArea_.reset();
    return next;
}

namespace {
int patchSize(Rectangle r) { return (r.right-r.left)*(r.bottom-r.top); }

template<class Read> RGB patchMedian(Rectangle r,const Read& read)
{
    if (patchSize(r)>legacyReplayLimit) return largePatchMedian(r,read);
    std::array<std::vector<float>,3> channels;
    for (auto& values:channels) values.reserve(patchSize(r));
    for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) {
        const auto rgb=read(x,y);
        for (int c=0;c<3;++c) channels[c].push_back(rgb[c]);
    }
    RGB result;
    for (int c=0;c<3;++c) {
        auto& v=channels[c];
        std::sort(v.begin(),v.end());
        result[c]=float((double(v[(v.size()-1)/2])+v[v.size()/2])*.5);
    }
    return result;
}

RGB referenceValue(RGB s,const std::array<double,3>& gain,bool checkFloor)
{
    for (int c=0;c<3;++c) {
        s[c]=checkedFloat(double(s[c])*gain[c]);
        if (!(s[c]>0) || (checkFloor && s[c]<=checkedFloat(codeStep*gain[c])))
            throw std::domain_error("Unmeasurable film reference. Choose another native frame or patch");
    }
    return s;
}

void checkReference(const NativeReference& ref,Geometry g)
{
    if (!ref.read || (!ref.clipped.empty() && ref.clipped.size()!=std::size_t(g.width)*g.height))
        throw std::invalid_argument("Invalid native reference or clipping evidence");
}
}

FilmLock CalibrationRecord::calculateLock(const ReferenceRecord& ref,const std::vector<RGB>& samples,
                                             const NativeReference* source) const
{
    const auto r=ref.support;
    const bool base=ref.role==ReferenceRole::FilmBase;
    const auto count=patchSize(r);
    const auto fit=mapping(PreviewRequest::native(ref.raster));
    const auto rec=signal.reconstruction();
    const ScannerSignalReconstruction scanner(rec);
    if (samples.size()!=std::size_t(count) && (!source || !samples.empty()))
        throw std::invalid_argument("The saved samples do not cover the original patch.");
    const auto read=[&](int x,int y) {
        if (!samples.empty()) return samples[(y-r.top)*(r.right-r.left)+x-r.left];
        if (!source->clipped.empty()) {
            const auto flags=source->clipped[y*ref.raster.width+x];
            if (flags[0] || flags[1] || flags[2]) throw std::domain_error("Choose an unclipped film area.");
        }
        const auto p=source->pixel(x,y);
        if (p.alpha!=1) throw std::domain_error("Choose an opaque film area.");
        return scanner.reconstruct(p,rec.decodedSource).pixel().rgb;
    };
    FilmLock lock;
    if (source && count<=extendedReplayLimit) {
        lock.samples.reserve(count);
        for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) lock.samples.push_back(read(x,y));
    } else lock.samples=samples;
    // A gain gradient can change which pixel is the median. Correct each
    // sample first and keep both results for the lighting switch.
    const auto median=[&](FlatMode path,RGB scale) {
        const auto sample=[&](int x,int y) {
            auto v=lock.samples.empty() ? read(x,y) : lock.samples[(y-r.top)*(r.right-r.left)+x-r.left];
            const auto xy=fit.center(x,y);
            const auto gains=path==FlatMode::Bypass ? unity : gate()->profile.flat.gainsAt(xy[0],xy[1],path);
            if (base) return referenceValue(v,gains,signal.kind==ScannerKind::Filmkorn);
            for (int c=0;c<3;++c) v[c]=checkedFloat(double(checkedFloat(v[c]*gains[c]))*scale[c]);
            const auto value=checkedFloat((double(v[0])+v[1]+v[2])/3);
            return RGB{value,value,value};
        };
        return count>legacyReplayLimit ? largePatchMedian(r,sample,!base) : patchMedian(r,sample);
    };
    lock.raw=median(FlatMode::Bypass,{1,1,1});
    if (gate()) {
        lock.corrected=median(mode,{1,1,1});
        if (!base && !hasFilmFlat() && mode==FlatMode::FullRGB) lock.matched=median(mode,gateScale(*gate()))[0];
    }
    lock.identity=lockIdentity(ref,lock);
    return lock;
}

SpatialReplay CalibrationRecord::replay() const
{
    const auto found=std::find_if(references.begin(),references.end(),
        [](const auto& ref){return ref.role==ReferenceRole::FilmBase;});
    if (found==references.end() || !gate() || patch.empty() || patch.size()>legacyReplayLimit)
        throw std::invalid_argument("Replay needs the complete original patch and a saved gate.");
    const auto& ref=*found;
    const auto rawKey=patchIdentity(ref);
    const auto r=ref.support;
    if (patch.size()!=std::size_t(patchSize(r)))
        throw std::invalid_argument("The saved samples do not cover the original patch.");
    validateSpatial();
    record_io::Writer key;
    key.blob(rawKey); key.blob(gate()->profile.identity); key.byte(unsigned(mode));
    const auto fit=mapping(PreviewRequest::native(ref.raster));
    const auto median=[&](FlatMode path) {
        return patchMedian(r,[&](int x,int y) {
            const auto xy=fit.center(x,y);
            const auto gains=path==FlatMode::Bypass ? unity : gate()->profile.flat.gainsAt(xy[0],xy[1],path);
            return referenceValue(patch[(y-r.top)*(r.right-r.left)+x-r.left],gains,signal.kind==ScannerKind::Filmkorn);
        });
    };
    return {median(FlatMode::Bypass),median(mode),rawKey,contentDigest(key.bytes)};
}

DecoderState DecoderState::acquireEmptyGate(const PreviewRequest& host,FlatProfileConfig config,
                                           const NativeReference& ref,bool identifiedEmptyGate) const
{
    if (!processesFullCapture() || !identifiedEmptyGate)
        throw std::invalid_argument("Identify an empty gate for one-time flat acquisition");
    const auto& input=requireInput(settings_);
    compatibleFlat(input,config);
    requireNativeReference(input.capture,host);
    checkReference(ref,input.capture);
    if (ref.clipped.empty() && !ref.confirmedUnclipped)
        throw std::invalid_argument("Sensor clipping unknown. Confirm an unclipped empty gate");
    const auto selection=selectAutomaticFlat(input.capture,input.reconstruction,ref);
    config.region=selection.region;
    config.clippingEvidence=ref.clipped.empty()?"Identified empty gate; operator confirmed unclipped":"Identified empty gate; native sensor clipping flags";
    auto next=selection.checked ? withFlat(makeFlatProfile(config,*selection.checked)) :
        measureFlat(host,config,[&](int x,int y){return ref.pixel(x,y);},ref.clipped,ref.confirmedUnclipped);
    ref.checkCanceled();
    if (next.settings_.flat==FlatMode::Bypass) {
        auto settings=next.settings_;
        settings.flat=FlatMode::FullRGB;
        return next.configure(std::move(settings));
    }
    return next;
}

const FlatProfile* DecoderState::analysisFlat() const
{
    // A disabled correction can be stored for later use. Its exposure and
    // valid region must not constrain V7 mask or brightness estimation.
    // acquirePair still prepares both medians for subsequent toggles.
    if (!flat_ || (supportsBalance() && settings_.flat==FlatMode::Bypass)) return nullptr;
    return &flat_->profile;
}

DecoderState DecoderState::analyzeFilm(const PreviewRequest& host,const NativeReference& ref,double frame,
                                      std::string source,bool identifiedClear) const
{
    if (!processesFullCapture()) throw std::invalid_argument("Select a full-capture configuration for automatic analysis");
    const auto& input=requireInput(settings_);
    requireNativeReference(input.capture,host);
    checkReference(ref,input.capture);
    const auto selection=selectFilmReference(input.capture,input.reconstruction,ref,analysisFlat(),identifiedClear,
                                             input.acquisition==Acquisition::Other?0:codeStep,analysisOverride_?analysisArea_:std::nullopt);
    auto next=acquirePair(host,ref,selection.patch,frame,std::move(source),selection.origin);
    next.analysisArea_=selection.statistics;
    return next;
}

DecoderState DecoderState::initializeBrightness(const PreviewRequest& host,const NativeReference& ref) const
{
    if (pendingRollSetup())
        throw std::invalid_argument("Finish setup first. Switch Negative off and on at Full.");
    return measureBrightness(host,ref);
}

DecoderState DecoderState::measureBrightness(const PreviewRequest& host,const NativeReference& ref) const
{
    const auto& input=requireInput(settings_);
    requireNativeReference(input.capture,host);
    checkReference(ref,input.capture);
    if (!supportsBrightnessAnchor() || !baseMatchesInput())
        throw std::invalid_argument("Brightness needs a compatible film base.");

    auto probe=settings_;
    probe.output=PositiveOutput::Linear;
    probe.negative=true;
    const auto baseline=normalizationFromStops(-3.5);
    for (auto& c:probe.color) c.scale=baseline;
    if (probe.monochrome) probe.monochrome->scale=baseline;
    auto neutral=configure(probe);
    neutral.balance_.reset();
    // This local probe computes the missing anchor. It never leaves acquisition.
    const DecoderPlan plan(neutral,host,DecoderPlan::Purpose::BrightnessProbe);
    auto area=analysisArea_;
    if (!area) {
        try {
            area=selectFilmReference(input.capture,input.reconstruction,ref,analysisFlat(),
                                     false,input.acquisition==Acquisition::Other?0:codeStep).statistics;
        } catch (const NoRepresentativeArea&) {
            // A featureless reference can still have a valid operator-supplied base.
        }
    }
    std::vector<float> levels;
    if (area) {
        const int width=area->right-area->left, height=area->bottom-area->top;
        const int cols=std::min(width,100), rows=std::min(height,80);
        levels.reserve(cols*rows);
        for (int j=0;j<rows;++j) for (int i=0;i<cols;++i) {
            const int x=area->left+(2*i+1)*width/(2*cols), y=area->top+(2*j+1)*height/(2*rows);
            const auto source=ref.pixel(x,y);
            if (source.alpha<=0) continue;
            if (!ref.clipped.empty()) {
                const auto& mask=ref.clipped[y*input.capture.width+x];
                if (mask[0] || mask[1] || mask[2]) continue;
            }
            auto rgb=plan.pixel(source,x,y).rgb;
            std::sort(rgb.begin(),rgb.end());
            levels.push_back(rgb[1]);
        }
    }
    ref.checkCanceled();
    auto next=*this;
    bool suitable=false;
    float anchor=-3.5f;
    if (levels.size()>=64) {
        std::sort(levels.begin(),levels.end());
        const auto q=[&](int percentile){return levels[(levels.size()-1)*percentile/100];};
        const double highlight=q(95);
        suitable=highlight>=.08 && q(90)-q(10)>std::max(.04,.12*highlight);
        if (suitable) {
            const double target=std::clamp(highlight,.55,1.1);
            anchor+=float(std::clamp(.5*std::log2(target/highlight),-1.,1.));
        }
    }
    if (!suitable && brightnessOrigin_!=BrightnessOrigin::Pending)
        throw std::domain_error("Choose a frame with visible picture detail.");
    next.brightnessOrigin_=suitable?BrightnessOrigin::RepresentativeFrame:BrightnessOrigin::Fallback;
    next.brightnessAnchor_=anchor;
    auto adjusted=settings_;
    for (auto& c:adjusted.color) c.scale=normalizationFromStops(anchor);
    if (adjusted.monochrome) adjusted.monochrome->scale=normalizationFromStops(anchor);
    return next.configure(adjusted);
}

DecoderState DecoderState::enableNegative(const PreviewRequest& host,const NativeReference& ref,double frame,
                                          std::string source) const
{
    if (!processesFullCapture()) throw std::invalid_argument("Automatic acquisition requires a full-capture configuration");
    auto next=baseMatchesInput()?*this:analyzeFilm(host,ref,frame,source);
    auto settings=next.settings_;
    settings.negative=true;
    next=next.configure(std::move(settings));
    if (!next.supportsBrightnessAnchor() || next.brightnessOrigin()!=BrightnessOrigin::Pending) return next;
    if (next.supportsBalance()) return next.initializeRoll(host,ref,frame,std::move(source));
    return next.initializeBrightness(host,ref);
}

DecoderState DecoderState::measureRegion(const PreviewRequest& host,const NativeReference& ref,Rectangle patch,
                                        double frame,std::string source,std::optional<FlatMode> mode) const
{
    if (!processesFullCapture()) throw std::invalid_argument("Paired acquisition requires a full-capture configuration");
    auto target=*this;
    if (mode && flat_) target.settings_.flat=*mode;
    return target.acquirePair(host,ref,patch,frame,std::move(source),BaseOrigin::ManualRegion);
}

DecoderState DecoderState::replaceFlatAndReacquire(std::string bytes,const PreviewRequest& host,const NativeReference& ref,
                                                   Rectangle patch,double frame,std::string source,std::optional<FlatMode> mode) const
{
    if (!processesFullCapture()) throw std::invalid_argument("Paired acquisition requires a full-capture configuration");
    auto next=*this;
    if (mode) next.settings_.flat=*mode;
    next.base_.reset();
    next.pair_.reset();
    return reacquired(next.withFlat(std::move(bytes)),host,ref,patch,frame,std::move(source));
}

DecoderState DecoderState::changePairedMode(FlatMode mode,const PreviewRequest* host,
                                             const NativeReference* ref,std::string source) const
{
    if (!pair_ || !flat_ || mode==FlatMode::Bypass)
        throw std::invalid_argument("A corrected reference requires a spatial mode and map");
    if (pair_->correctedMode==mode) return *this;
    auto next=*this;
    next.settings_.flat=mode;
    if (pair_->samples.empty()) {
        if (!host || !ref) throw std::invalid_argument("Reacquire the recorded native film reference");
        next=reacquired(next,*host,*ref,*pair_->raw.value.measured,pair_->raw.value.measurementTime,std::move(source));
    } else {
        next.replayPair(mode);
    }
    next.settings_.flat=settings_.flat==FlatMode::Bypass ? FlatMode::Bypass : mode;
    next.activatePair();
    next.validatePair(false);
    return next;
}

DecoderState DecoderState::reacquired(const DecoderState& target,const PreviewRequest& host,
                                      const NativeReference& ref,Rectangle patch,double frame,std::string source) const
{
    auto origin=BaseOrigin::ManualRegion;
    if (pair_) {
        const auto& prior=pair_->raw;
        const auto r=*prior.value.measured;
        if (source!=prior.provenance || frame!=prior.value.measurementTime || r.left!=patch.left ||
            r.top!=patch.top || r.right!=patch.right || r.bottom!=patch.bottom)
            throw std::invalid_argument("Reacquire the recorded source frame and region for this replacement");
        origin=pair_->origin;
    }
    auto candidate=target.acquirePair(host,ref,patch,frame,std::move(source),origin);
    if (pair_ && candidate.pair_->raw.value.rgb!=pair_->raw.value.rgb)
        throw std::invalid_argument("Native reference signal changed. Acquire a new film base explicitly");
    return candidate;
}

DecoderState DecoderState::acquirePair(const PreviewRequest& host,const NativeReference& ref,Rectangle r,double frame,
                                       std::string source,BaseOrigin origin) const
{
    const auto& input=requireInput(settings_);
    requireNativeReference(input.capture,host);
    checkReference(ref,input.capture);
    validateBasePatch(r,input.capture);
    textField(source);
    if (!std::isfinite(frame)) throw std::invalid_argument("Invalid reference frame time");
    if (ref.clipped.empty() && !ref.confirmedUnclipped && (origin==BaseOrigin::ClearFilm || origin==BaseOrigin::ManualRegion))
        throw std::invalid_argument("Confirm the film reference was unclipped or supply clipping evidence");
    if (settings_.flat!=FlatMode::Bypass && !flat_) throw std::invalid_argument("Select a compatible flat first");
    auto pair=std::make_shared<PairedReference>();
    pair->origin=origin;
    pair->clipping=ref.clipped.empty()?(ref.confirmedUnclipped?ClipEvidence::Confirmed:ClipEvidence::Unknown):ClipEvidence::SensorFlags;
    const ScannerSignalReconstruction scanner(input.reconstruction);
    const bool floor=input.acquisition!=Acquisition::Other;
    const auto read=[&](int x,int y) {
        if (!ref.clipped.empty()) {
            const auto flags=ref.clipped[std::size_t(y)*input.capture.width+x];
            if (flags[0]||flags[1]||flags[2]) throw std::domain_error("Clipped film reference. Choose another patch");
        }
        return referenceValue(scanner.reconstruct(ref.pixel(x,y),input.reconstruction.decodedSource).pixel().rgb,unity,floor);
    };
    if (const auto count=retainedFilmSamples(input.capture,r,origin)) {
        pair->samples.reserve(count);
        for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) pair->samples.push_back(read(x,y));
    }
    const auto sample=[&](int x,int y) { return pair->samples.empty()?read(x,y):pair->samples[(y-r.top)*(r.right-r.left)+x-r.left]; };
    pair->raw={{input.capture,patchMedian(r,sample),dependencyFor(FlatMode::Bypass),r,frame},std::move(source)};
    if (flat_) {
        pair->correctedMode=settings_.flat==FlatMode::Bypass?FlatMode::FullRGB:settings_.flat;
        pair->correctedKey=dependencyFor(pair->correctedMode);
        pair->corrected=patchMedian(r,[&](int x,int y) {
            return referenceValue(sample(x,y),flat_->profile.flat.gainsAt(x+.5,y+.5,pair->correctedMode),floor);
        });
    }
    auto next=*this;
    next.pair_=std::move(pair);
    next.activatePair();
    next.validatePair(false);
    ref.checkCanceled();
    return next;
}

void DecoderState::activatePair()
{
    auto lock=pair_->raw;
    if (settings_.flat!=FlatMode::Bypass) {
        if (!pair_->corrected || pair_->correctedMode!=settings_.flat)
            throw std::invalid_argument("Acquire a compatible corrected base");
        lock.value.rgb=*pair_->corrected;
        lock.value.inputKey=baseDependency();
    }
    restoreBase(std::move(lock.value),std::move(lock.provenance));
}

void DecoderState::replayPair(FlatMode mode)
{
    if (!flat_ || mode==FlatMode::Bypass) throw std::invalid_argument("Select a compatible correction");
    if (pair_->samples.empty()) throw std::invalid_argument("Reacquire the native film patch with the replacement correction");
    auto pair=std::make_shared<PairedReference>(*pair_);
    const auto r=*pair->raw.value.measured;
    const bool floor=requireInput(settings_).acquisition!=Acquisition::Other;
    pair->corrected=patchMedian(r,[&](int x,int y) {
        const auto rgb=pair->samples[(y-r.top)*(r.right-r.left)+x-r.left];
        return referenceValue(rgb,flat_->profile.flat.gainsAt(x+.5,y+.5,mode),floor);
    });
    pair->correctedMode=mode;
    pair->correctedKey=dependencyFor(mode);
    pair_=std::move(pair);
}

void DecoderState::validatePair(bool verifyReplay) const
{
    const auto& pair=*pair_;
    validateFilmBaseState(pair.raw.value);
    textField(pair.raw.provenance);
    if (!pair.raw.value.measured || !(pair.raw.value.geometry==requireInput(settings_).capture)
        || pair.raw.value.inputKey!=dependencyFor(FlatMode::Bypass)
        || unsigned(pair.origin)>unsigned(BaseOrigin::EstimatedContent) || unsigned(pair.clipping)>unsigned(ClipEvidence::SensorFlags)
        || ((pair.origin==BaseOrigin::ClearFilm || pair.origin==BaseOrigin::ManualRegion) && pair.clipping==ClipEvidence::Unknown))
        throw std::invalid_argument("Invalid paired film reference identity");
    const bool qualified=settings_.input->acquisition!=Acquisition::Other;
    // Even an unretained even-sized population has a rounded median strictly
    // above this common binary32 lower bound if every acquired operand did.
    referenceValue(pair.raw.value.rgb,unity,qualified);
    const auto r=*pair.raw.value.measured;
    if (pair.samples.size()!=retainedFilmSamples(pair.raw.value.geometry,r,pair.origin))
        throw std::invalid_argument("Invalid retained film-reference population");
    if (bool(flat_)!=bool(pair.corrected) || (pair.corrected && pair.correctedMode!=FlatMode::FullRGB && pair.correctedMode!=FlatMode::BrightnessOnly)
        || (!pair.corrected && pair.correctedMode!=FlatMode::Bypass))
        throw std::invalid_argument("Invalid paired correction dependency");
    if (pair.corrected && pair.correctedKey!=dependencyFor(pair.correctedMode))
        throw std::invalid_argument("Corrected film base belongs to a different flat");
    auto probe=*this;
    probe.settings_.flat=FlatMode::Bypass;
    probe.activatePair();
    probe.validateBaseResponse();
    if (verifyReplay && !pair.samples.empty()) {
        const bool floor=settings_.input->acquisition!=Acquisition::Other;
        const auto raw=patchMedian(r,[&](int x,int y) {
            return referenceValue(pair.samples[(y-r.top)*(r.right-r.left)+x-r.left],unity,floor);
        });
        if (raw!=pair.raw.value.rgb) throw std::invalid_argument("Retained film samples contradict the raw base");
    }
    if (pair.corrected) {
        probe.settings_.flat=pair.correctedMode;
        if (qualified) {
            const auto floor=correctedFloor(DecoderSignalPath(probe).gainBound(false));
            for (int c=0;c<3;++c) if ((*pair.corrected)[c]<=floor[c])
                throw std::invalid_argument("Corrected measured median is below the acquisition limit");
        }
        if (verifyReplay && !pair.samples.empty()) {
            probe.replayPair(pair.correctedMode);
            if (probe.pair_->corrected!=pair.corrected) throw std::invalid_argument("Retained film samples contradict the corrected base");
        }
        probe.activatePair();
        probe.validateBaseResponse();
    }
}

DecoderInstance::Snapshot DecoderInstance::snapshot() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

void DecoderInstance::publish(const Snapshot& expected, DecoderState next)
{
    commit(expected,std::move(next),nullptr);
}

void DecoderInstance::publish(const Snapshot& expected, DecoderState next,const std::atomic<bool>* cancel)
{
    commit(expected,std::move(next),cancel);
}

DecoderInstance::Snapshot DecoderInstance::commit(const Snapshot& expected, DecoderState next,const std::atomic<bool>* cancel)
{
    // Import can also replace a working base. A settings-only edit or reopen
    // can legitimately retain a lock acquired under a different response.
    if (expected && expected->base() && next.baseMatchesInput() && !sameBaseLock(*expected->base(),*next.base()))
        next.validateBaseResponse();
    auto fresh=std::make_shared<const DecoderState>(std::move(next));
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancel && cancel->load()) throw std::runtime_error("Calibration canceled before publication");
    if (current_!=expected) throw std::runtime_error("Calibration changed during this operation. Repeat on the current setup");
    current_=std::move(fresh);
    return current_;
}

void DecoderInstance::requestNegative(const Snapshot& expected, const PreviewRequest& host,
                                      const NativeReference& ref, double frame, std::string source)
{
    if (!expected || !expected->processesFullCapture())
        throw std::invalid_argument("Automatic acquisition requires a full-capture configuration");
    // A compatible mask alone does not complete the first V7 acquisition.
    if (expected->baseMatchesInput() && !expected->pendingRollSetup()) {
        publish(expected,expected->enableNegative(host,ref,frame,std::move(source)),ref.cancel);
        return;
    }
    auto settings=expected->settings();
    settings.negative=true;
    const auto pending=commit(expected,expected->configure(std::move(settings)),nullptr);
    publish(pending,pending->enableNegative(host,ref,frame,std::move(source)),ref.cancel);
}

namespace {
NegativeConversion makeInverse(const DecoderSettings& settings, const DecoderSignalPath& path, RGB base)
{
    const auto anchor=path.bind({base,1});
    auto color=settings.color;
    auto mono=settings.monochrome;
    const bool photographic=settings.policy==InversionPolicy::Photographic;
    if (photographic) {
        if (settings.input && settings.input->acquisition==Acquisition::Other)
            throw std::invalid_argument("Use a compatible Filmkorn preset or select Strict");
        for (auto& curve:color) curve.minimumTransmission=0;
        if (mono) mono->minimumTransmission=0;
    }
    if (mono) return NegativeConversion(anchor,settings.model,*mono,settings.weights);
    return NegativeConversion(anchor,settings.model,color);
}

float photographicPeak(const DecoderSettings& settings, const DecoderSignalPath& path,
                       const NegativeConversion& inverse, RGB base, bool fullCapture, const CaptureMapping* preview = nullptr, bool validateRecord = false)
{
    const auto participates=[&](int c) { return !settings.monochrome || settings.weights[c]>0; };
    const auto usableFloor=[&](RGB floor) {
        for (int c=0;c<3;++c)
            if (participates(c) && (!(floor[c]>0) || !(floor[c]<base[c]))) return false;
        return true;
    };
    constexpr auto badFloor="Scanner limit reaches the film base. Check the flat and remeasure the base";
    const auto endpoint=[&](RGB floor) {
        const auto out=inverse.invert(path.bind({floor,1})).rgb;
        return *std::max_element(out.begin(),out.end());
    };
    const auto low=correctedFloor(path.gainBound(false));
    const auto high=correctedFloor(path.gainBound(true));
    // A zero minimum can belong to a cell outside the picture. Reject here
    // only if the entire interval misses (0, base) for a participating channel.
    for (int c=0;c<3;++c)
        if (participates(c) && (high[c]<=0 || low[c]>=base[c])) throw std::domain_error(badFloor);
    if (low==high) return endpoint(low);
    if (usableFloor(low) && usableFloor(high)) {
        try {
            return endpoint(low);
        } catch (const std::overflow_error&) {
            // Channel extrema may occur at different positions.
        } catch (const std::range_error&) {
            // Test the actual operands when their bound is indeterminate.
        }
    }


    float peak=0;
    const auto examine=[&](const CaptureMapping& map, Rectangle area) {
        std::exception_ptr numericFailure;
        for (int y=area.top;y<area.bottom;++y) for (int x=area.left;x<area.right;++x) {
            const auto xy=map.center(x,y);
            const auto floor=correctedFloor(path.gains(xy[0],xy[1]));
            if (fullCapture || settings.picture) {
                if (!usableFloor(floor)) throw std::domain_error(badFloor);
                peak=std::max(peak,endpoint(floor));
            } else if (usableFloor(floor)) {
                // Before picture selection, prove that a usable native center
                // exists. The eventual picture still requires a full check.
                try {
                    peak=endpoint(floor);
                    return;
                } catch (const std::overflow_error&) {
                    numericFailure=std::current_exception();
                } catch (const std::range_error&) {
                    numericFailure=std::current_exception();
                }
            }
        }
        if (!fullCapture && !settings.picture) {
            if (numericFailure) std::rethrow_exception(numericFailure);
            throw std::domain_error(badFloor);
        }
    };
    if (!settings.input) {
        if (!preview) throw std::invalid_argument("Missing film mapping.");
        examine(*preview,preview->capturedCenters());
        return peak;
    }
    const auto capture=settings.input->capture;
    const auto picture=settings.picture.value_or(Rectangle{0,0,capture.width,capture.height});
    const CaptureMapping native(capture,PreviewRequest::native(capture));
    examine(native,picture);
    if (preview) examine(*preview,fullCapture ? preview->capturedCenters() : preview->inward(picture));
    if (validateRecord) {
        // Keep the V11 record checks when gain extrema are inconclusive.
        // DecoderPlan also checks the actual preview above, at any size.
        const auto verify=[&](Geometry raster,bool thumbnail) {
            auto h=PreviewRequest::native(capture);
            h.source=h.output=raster;
            h.actionScale={double(raster.width)/capture.width,double(raster.height)/capture.height};
            h.thumbnail=thumbnail;
            CaptureMapping mapping(capture,h,settings.input->acquisition);
            examine(mapping,mapping.capturedCenters());
        };
        const int divisor=std::gcd(capture.width,capture.height);
        for (int i=1;i<divisor;++i) verify({0,0,i*(capture.width/divisor),i*(capture.height/divisor)},false);
        for (auto raster:{Geometry{0,0,184,92},Geometry{0,0,416,234},Geometry{0,0,576,324}}) verify(raster,true);
        if (settings.input->acquisition==Acquisition::Filmkorn2K12) verify({0,0,92,46},true);
    }
    return peak;
}
}

void DecoderState::validateBaseResponse() const
{
    const DecoderSignalPath path(*this);
    const auto base=base_->value.rgb;
    auto enabled=*this;
    enabled.settings_.negative=true;
    const auto effective=enabled.renderSettings();
    const auto inverse=makeInverse(effective,path,base);
    if (settings_.policy==InversionPolicy::Photographic)
        (void)photographicPeak(effective,path,inverse,base,processesFullCapture(),nullptr,processesFullCapture());
}

const ReconstructionSettings& DecoderPlan::reconstruction() const { return path_->reconstruction(); }
const FlatProfile& DecoderPlan::profile() const { return path_->profile(); }

DecoderPlan::DecoderPlan(const CalibrationRecord& state,const PreviewRequest& host)
    : raster_(host.source),mapping_(state.mapping(host))
{
    // Playback and export can use different raster sizes. Map the saved
    // calibration to each request without measuring the roll again.
    state.validateSpatial();
    settings_=state.filmSettings();
    validateSettings(settings_,false);
    path_=std::make_shared<const DecoderSignalPath>(state.signal.reconstruction(),settings_.flat,state.gate());
    picture_=support_=mapping_->capturedCenters();
    if (settings_.negative) {
        if (state.reversal || !state.film || state.film->pending() || !state.film->hasBase())
            throw std::invalid_argument("Negative setup is incomplete. Retry at Full or disable Negative.");
        base_=state.effectiveBase();
        inverse_.emplace(makeInverse(settings_,*path_,base_));
        if (state.policy==InversionPolicy::Photographic) {
            checkMonitoringRange(photographicPeak(settings_,*path_,*inverse_,base_,true,&*mapping_));
        }
    } else {
        if (settings_.reversal) reversal_=state.filmLevels();
        encodeFlat_=state.output==PositiveOutput::Intermediate;
    }
}

DecoderPlan::DecoderPlan(const DecoderState& state,const PreviewRequest& host)
    : DecoderPlan(state,host,Purpose::Delivery) {}

DecoderPlan::DecoderPlan(const DecoderState& state,const PreviewRequest& host,Purpose purpose)
    : settings_(state.renderSettings()), raster_(host.source)
{
    if (purpose==Purpose::Delivery && settings_.negative && state.pendingRollSetup())
        throw std::invalid_argument("Negative setup is incomplete. Retry at Full or disable Negative.");
    if (!supportedRaster(raster_) || !(raster_==host.output)) throw std::invalid_argument("Invalid render raster");
    if (state.passesSourceThrough()) return;
    const auto& input=requireInput(settings_);
    mapping_.emplace(input.capture,host,input.acquisition);
    support_=mapping_->capturedCenters();
    path_=std::make_shared<const DecoderSignalPath>(state);
    if (!settings_.negative) {
        encodeFlat_=state.selectsFlatOutput() && settings_.output==PositiveOutput::Intermediate;
        if (settings_.reversal) reversal_=state.reversalTransform();
        if (encodeFlat_ || settings_.reversal) picture_=mapping_->capturedCenters();
        return;
    }
    if (!state.processesFullCapture() && !settings_.picture) throw std::invalid_argument("Lock the picture area");
    picture_=state.processesFullCapture() ? mapping_->capturedCenters() : mapping_->inward(*settings_.picture);
    if (!state.baseMatchesInput())
        throw std::invalid_argument("Measure the film base through the selected scanner and flat");
    const auto base=state.base()->value.rgb;
    base_=base;
    inverse_.emplace(makeInverse(settings_,*path_,base));
    if (settings_.policy==InversionPolicy::Strict) {
        advice_="Strict depends on near-black host precision. Use full-quality Linear delivery to adjudicate validity and range.";
        return;
    }
    const auto preview=raster_==input.capture ? nullptr : &*mapping_;
    checkMonitoringRange(photographicPeak(settings_,*path_,*inverse_,base,state.processesFullCapture(),preview));
}

void DecoderPlan::checkMonitoringRange(float peak)
{
    float toe=0;
    if (settings_.model==FilmCurve::CalibratedToe) {
        if (settings_.monochrome) toe=settings_.monochrome->scale;
        else for (const auto& c:settings_.color) toe=std::max(toe,c.scale);
    }
    if (settings_.output==PositiveOutput::Linear) {
        rangeWarning_=std::max(peak,toe)>=65520.f;
        advice_=rangeWarning_
            ? "Linear monitoring may overflow in Automatic. Select Intermediate for the graph or use full-quality Linear delivery."
            : "Linear monitoring can lose near-zero separation in Automatic. Use Intermediate for interactive grading.";
    } else if (toe>=65520./10.44426855 || peak>4294967296. || toe>1) {
        rangeWarning_=true;
        advice_="Outside the tested Intermediate monitoring range. Verify a full-quality linear master before grading.";
    }
}

Pixel DecoderPlan::preparePixel(Pixel p,int x,int y) const
{
    if (x<0 || y<0 || x>=raster_.width || y>=raster_.height) throw std::out_of_range("Pixel outside render raster");
    if (!path_) return p;
    const bool invert=inside(picture_,x,y) && settings_.negative;
    // Inverting black padding would turn it into a bright border.
    const Pixel matte{{0,0,0},p.alpha};
    if (!invert && settings_.negative && settings_.flat==FlatMode::Bypass) return matte;
    if (!inside(support_,x,y)) return settings_.negative ? matte : p;
    const auto xy=mapping_->center(x,y);
    const auto g=path_->gains(xy[0],xy[1]);
    const auto s=path_->sample(p,g);
    if (!settings_.negative) return s.pixel();
    if (!invert) return matte;
    auto j=s.pixel();
    if (settings_.policy==InversionPolicy::Photographic) {
        const auto floor=correctedFloor(g);
        for (int c=0;c<3;++c) j.rgb[c]=std::max(j.rgb[c],floor[c]);
    }
    return j;
}

Pixel DecoderPlan::finishPixel(Pixel j,int x,int y,ClipMask unusable) const
{
    if (!inverse_ && !encodeFlat_ && !settings_.reversal) return j;
    if (!inside(picture_,x,y)) return inverse_ ? Pixel{{0,0,0},j.alpha} : j;
    auto output=inverse_ ? inverse_->invert(path_->bind(j),unusable) : j;
    if (settings_.reversal) output=reversal_.apply(output);
    if (settings_.output==PositiveOutput::Intermediate)
        for (auto& v:output.rgb) v=encodeIntermediate(v);
    return output;
}

Pixel DecoderPlan::pixel(Pixel p,int x,int y,ClipMask unusable) const
{
    return finishPixel(preparePixel(p,x,y),x,y,unusable);
}

std::vector<Pixel> DecoderPlan::render(const std::vector<Pixel>& source,
                                       const std::vector<ClipMask>& unusable) const
{
    if (source.size()!=std::size_t(raster_.width)*raster_.height)
        throw std::invalid_argument("Expected the complete render raster");
    if (!path_) return source;
    if (!unusable.empty() && unusable.size()!=source.size())
        throw std::invalid_argument("Invalid per-channel unusable sample mask");
    std::vector<Pixel> output;
    output.reserve(source.size());
    for (int y=0;y<raster_.height;++y) {
        for (int x=0;x<raster_.width;++x) {
            const auto i=output.size();
            output.push_back(pixel(source[i],x,y,unusable.empty() ? ClipMask{} : unusable[i]));
        }
    }
    return output;
}
}
