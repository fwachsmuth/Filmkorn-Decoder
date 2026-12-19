// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include "record_io.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <cmath>
#include <utility>
#include <numeric>

namespace cineprint {
void ReferenceQuality::validate() const
{
    for (auto value:{original,fullPlayback,nonDraft})
        if (value!=Evidence::Unknown && value!=Evidence::Verified)
            throw std::invalid_argument("Use original media at Full playback resolution with draft quality off.");
    if (scale>ReferenceScale::Native ||
        (scale==ReferenceScale::Native &&
         (original!=Evidence::Verified || fullPlayback!=Evidence::Verified || nonDraft!=Evidence::Verified)))
        throw std::invalid_argument("The reference lacks evidence for its recorded quality.");
}

namespace {
using record_io::Writer;
using record_io::Reader;
constexpr unsigned schema=1;
constexpr unsigned centeredFit=1;
constexpr unsigned referenceCount=1+unsigned(ReferenceRole::ScannerWhite);

bool digest(std::string_view value)
{
    return value.size()==64 && value.find_first_not_of("0123456789abcdef")==std::string_view::npos;
}

void checkText(std::string_view value)
{
    if (value.size()>4096 || value.find_first_of("\r\n\0",0,3)!=std::string_view::npos)
        throw std::invalid_argument("Enter a single line of up to 4096 characters.");
}

void writeFrame(Writer& w,const OpticalFrame& f)
{
    checkText(f.mode);
    if (f.registration>Evidence::Verified || f.orientation>Evidence::Verified)
        throw std::invalid_argument("The scanner alignment or orientation has changed.");
    if (f.source==FrameSource::Unresolved) {
        if (f.across || f.down || f.registration!=Evidence::Unknown || f.orientation!=Evidence::Unknown)
            throw std::invalid_argument("Unresolved framing contains an aspect or alignment claim.");
    } else if (f.source>FrameSource::UnpaddedReference || f.across<=0 || f.down<=0 ||
               f.across>maxCaptureSide || f.down>maxCaptureSide || std::gcd(f.across,f.down)!=1) {
        throw std::invalid_argument("Invalid optical frame aspect.");
    }
    w.byte(schema); w.byte(unsigned(f.source)); w.u32(f.across); w.u32(f.down);
    w.byte(unsigned(f.registration)); w.byte(unsigned(f.orientation)); w.blob(f.mode);
}

void writeReference(Writer& w,const ReferenceRecord& ref)
{
    w.byte(unsigned(ref.role)); w.byte(ref.sampler); w.byte(unsigned(ref.origin));
    w.byte(centeredFit); w.geometry(ref.raster); w.rect(ref.support);
    w.byte(schema);
    w.byte(unsigned(ref.quality.original)); w.byte(unsigned(ref.quality.fullPlayback));
    w.byte(unsigned(ref.quality.nonDraft)); w.byte(unsigned(ref.quality.scale));
    w.byte(unsigned(ref.clipping)); w.time(ref.time);
    w.blob(ref.sourceDigest,64); w.blob(ref.dependency,64);
}

void checkReference(const ReferenceRecord& ref,const OpticalFrame& frame)
{
    ref.quality.validate();
    if (frame.source==FrameSource::Unresolved || !supportedRaster(ref.raster) ||
        !withinCapture(ref.support,ref.raster) || !digest(ref.sourceDigest) ||
        !std::isfinite(ref.time) || (ref.sampler!=1 && ref.sampler!=2) ||
        ref.origin>ReferenceOrigin::MarkedBlankNegative || unsigned(ref.clipping)>unsigned(ClipEvidence::SensorFlags))
        throw std::invalid_argument("Invalid reference geometry, source or measurement history.");
    const bool gate=ref.role==ReferenceRole::Gate;
    const bool base=ref.role==ReferenceRole::FilmBase;
    if ((blankNegative(ref.origin) && !gate) ||
        (gate && !blankNegative(ref.origin) && ref.origin!=ReferenceOrigin::Marked && ref.origin!=ReferenceOrigin::Automatic) ||
        (ref.origin==ReferenceOrigin::ClearFilm && !base) ||
        (ref.clipping==ClipEvidence::Unknown &&
         (gate || (base && (ref.origin==ReferenceOrigin::ClearFilm || ref.origin==ReferenceOrigin::Marked)))))
        throw std::invalid_argument("Check the reference type and clipping evidence.");
    // Test the first and last included centers against the exact fitted edges.
    const std::int64_t a=frame.across, b=frame.down;
    const std::int64_t w=ref.raster.width, h=ref.raster.height;
    if (ref.quality.scale==ReferenceScale::Native && w*b!=h*a)
        throw std::invalid_argument("The claimed native raster disagrees with the optical frame.");
    const auto span=std::min(w*b,h*a);
    const auto r=ref.support;
    if ((2*r.left+1-w)*b < -span || (2*r.right-1-w)*b >= span ||
        (2*r.top+1-h)*a < -span || (2*r.bottom-1-h)*a >= span)
        throw std::invalid_argument("The reference includes padding outside the scan.");
}
}

ReconstructionSettings ScannerRecipe::reconstruction() const
{
    checkText(label);
    if (kind!=ScannerKind::Filmkorn && kind!=ScannerKind::Custom)
        throw std::invalid_argument("Unknown scanner input.");
    const bool managed=kind==ScannerKind::Filmkorn;
    if (managed && transform) throw std::invalid_argument("A custom transform requires Custom Linear Input.");
    if (transform) checkText(*transform);
    const auto preset=managed ? ScannerInputPreset::FilmkornTechnicalV1 :
        transform ? ScannerInputPreset::Custom : ScannerInputPreset::Native;
    auto r=scannerInput(preset,scannerSetupName(preset,label),transform.value_or(""));
    if (managed) r.decodedSource=managedTechnicalV1;
    const ScannerSignalReconstruction checked(r);
    return r;
}

std::string CalibrationRecord::dependency(ReferenceRole role) const
{
    if (unsigned(role)>=referenceCount || roll.empty()) throw std::invalid_argument("Missing roll or reference type.");
    checkText(roll);
    Writer w;
    w.byte(11); w.byte(schema); w.byte(unsigned(signal.kind)); w.signal(signal.reconstruction());
    writeFrame(w,frame);
    w.byte(unsigned(role));
    if (role!=ReferenceRole::Gate && role!=ReferenceRole::ScannerWhite) w.blob(roll);
    return contentDigest(w.bytes);
}

CalibrationRecord CalibrationRecord::select(ScannerRecipe recipe)
{
    (void)recipe.reconstruction();
    const bool managed=recipe.kind==ScannerKind::Filmkorn;
    OpticalFrame frame;
    if (managed) frame={FrameSource::Filmkorn,507,380};
    CalibrationRecord result;
    result.signal=std::move(recipe);
    result.frame=frame;
    result.policy=managed ? InversionPolicy::Photographic : InversionPolicy::Strict;
    return result;
}

namespace {
void writeLock(Writer& w,const FilmLock& lock)
{
    w.rgb(lock.raw); w.rgb(lock.corrected); w.real(lock.matched);
    w.u32(unsigned(lock.samples.size()));
    for (auto v:lock.samples) w.rgb(v);
}

void writeFilm(Writer& w,const FilmCalibration& f)
{
    w.byte(f.negative); w.byte(f.mono); w.byte(f.separate); w.byte(unsigned(f.model));
    w.real(f.gamma); w.real(f.minimum); w.real(f.trim); w.rgb(f.gammas); w.rgb(f.weights);
    w.byte(f.reversalMono); w.byte(f.bypass); w.real(f.reversalTrim);
    w.byte(unsigned(f.brightness)); w.byte(unsigned(f.balance)); w.real(f.anchor); w.rgb(f.gains);
    w.byte(bool(f.statistics));
    if (f.statistics) { w.geometry(f.statistics->raster); w.rect(f.statistics->area); }
    w.byte(bool(f.numeric));
    if (f.numeric) { w.rgb(f.numeric->value); w.blob(f.numeric->source); w.blob(f.numeric->dependency,64); }
    for (const auto* lock:{&f.base,&f.black,&f.white}) {
        w.byte(lock->has_value());
        if (*lock) { writeLock(w,**lock); w.blob((*lock)->identity,64); }
    }
}

FilmCalibration readFilm(Reader& r)
{
    FilmCalibration f;
    f.negative=r.flag(); f.mono=r.flag(); f.separate=r.flag(); f.model=FilmCurve(r.byte());
    f.gamma=r.real(); f.minimum=r.real(); f.trim=r.real(); f.gammas=r.rgb(); f.weights=r.rgb();
    f.reversalMono=r.flag(); f.bypass=r.flag(); f.reversalTrim=r.real();
    f.brightness=FilmCalibration::Brightness(r.byte()); f.balance=FilmCalibration::Balance(r.byte());
    f.anchor=r.real(); f.gains=r.rgb();
    if (r.flag()) f.statistics=StatisticsArea{r.geometry(),r.rect()};
    if (r.flag()) f.numeric=NumericMask{r.rgb(),r.blob(),r.blob(64)};
    for (auto* slot:{&f.base,&f.black,&f.white}) if (r.flag()) {
        auto& lock=slot->emplace();
        lock.raw=r.rgb(); lock.corrected=r.rgb(); lock.matched=r.real();
        const auto count=r.u32();
        if (count>extendedReplayLimit) throw std::invalid_argument("Oversized film reference.");
        for (unsigned i=0;i<count;++i) lock.samples.push_back(r.rgb());
        lock.identity=r.blob(64);
    }
    return f;
}
}

std::string CalibrationRecord::lockIdentity(const ReferenceRecord& ref,const FilmLock& lock) const
{
    // Switching the flat off keeps both medians valid. Replacing the map
    // or changing its mode requires a new corrected measurement.
    Writer key;
    writeReference(key,ref);
    if (gate()) { key.byte(unsigned(mode)); key.blob(gate()->profile.identity); }
    writeLock(key,lock);
    return contentDigest(key.bytes);
}

std::string CalibrationRecord::patchIdentity(const ReferenceRecord& ref) const
{
    checkReference(ref,frame);
    if (ref.dependency!=dependency(ref.role)) throw std::invalid_argument("The roll or scanner has changed.");
    Writer key;
    writeReference(key,ref);
    for (auto sample:patch) key.rgb(sample);
    return contentDigest(key.bytes);
}

void CalibrationRecord::validateSetup() const
{
    const bool managed=signal.kind==ScannerKind::Filmkorn;
    if ((managed && (frame.source!=FrameSource::Filmkorn || frame.across!=507 || frame.down!=380)) ||
        (!managed && (frame.source==FrameSource::Filmkorn || policy!=InversionPolicy::Strict)) ||
        (policy!=InversionPolicy::Photographic && policy!=InversionPolicy::Strict) ||
        (output!=PositiveOutput::Linear && output!=PositiveOutput::Intermediate))
        throw std::invalid_argument("The scanner, framing and black policy disagree.");
}

std::string CalibrationRecord::serialize() const
{
    validateSetup();
    Writer w;
    const bool spatial=film || !patch.empty() || gate_ || reversal || enabled || !matchedGate.empty() || mode!=FlatMode::FullRGB;
    w.byte(11); w.byte(film ? 3 : spatial ? 2 : schema);
    w.byte(unsigned(signal.kind)); w.blob(signal.label,400);
    w.byte(signal.transform.has_value());
    if (signal.transform) w.blob(*signal.transform);
    w.signal(signal.reconstruction());
    writeFrame(w,frame);
    w.blob(roll); w.byte(unsigned(policy)); w.byte(unsigned(output));
    w.blob(dependency(ReferenceRole::FilmBase),64);
    if (references.size()>referenceCount) throw std::invalid_argument("Too many reference entries.");
    w.byte(unsigned(references.size()));
    std::array<bool,referenceCount> seen{};
    for (const auto& ref:references) {
        const auto role=unsigned(ref.role);
        if (role>=referenceCount || seen[role] || ref.dependency!=dependency(ref.role))
            throw std::invalid_argument("Duplicate or incompatible scanner reference.");
        seen[role]=true;
        if (ref.sampler!=(film && ref.role!=ReferenceRole::Gate ? 2 : 1))
            throw std::invalid_argument("Unsupported measurement method.");
        if (blankNegative(ref.origin) && !gate_)
            throw std::invalid_argument("Missing blank negative correction.");
        checkReference(ref,frame);
        writeReference(w,ref);
    }
    if (spatial) {
        validateSpatial();
        w.byte(unsigned(mode)); w.byte(enabled); w.byte(reversal);
        w.blob(matchedGate,64); w.byte(bool(gate_));
        if (gate_) w.blob(gate_->bytes,maxFlatProfileBytes);
        w.byte(!patch.empty());
        if (!patch.empty()) {
            const auto pair=replay();
            w.u32(unsigned(patch.size()));
            for (auto sample:patch) w.rgb(sample);
            w.blob(pair.rawIdentity,64); w.rgb(pair.raw);
            w.blob(pair.correctedIdentity,64); w.rgb(pair.corrected);
        }
    }
    if (film) { validateFilm(); writeFilm(w,*film); }
    w.byte(11);
    if (header.size()+65+w.bytes.size()>record_io::maxRecord)
        throw std::invalid_argument("The calibration exceeds the project storage limit.");
    return std::string(header)+contentDigest(w.bytes)+"\n"+w.bytes;
}

CalibrationRecord CalibrationRecord::deserialize(std::string_view bytes)
{
    constexpr auto offset=header.size()+65;
    if (bytes.size()>record_io::maxRecord || bytes.size()<=offset || bytes.substr(0,header.size())!=header ||
        bytes[offset-1]!='\n' || bytes.substr(header.size(),64)!=contentDigest(bytes.substr(offset)))
        throw std::invalid_argument("Invalid scanner record version, length or checksum.");
    Reader r(bytes.substr(offset));
    const auto expect=[&](unsigned value) {
        if (r.byte()!=value) throw std::invalid_argument("Unsupported scanner record layout.");
    };
    expect(11);
    const auto layout=r.byte();
    if (layout!=schema && layout!=2 && layout!=3) throw std::invalid_argument("Unsupported scanner record layout.");
    CalibrationRecord result{};
    result.signal.kind=ScannerKind(r.byte()); result.signal.label=r.blob(400);
    if (r.flag()) result.signal.transform=r.blob();
    // Rebuild the recipe on write and compare the entire binary representation below.
    (void)r.signal();
    expect(schema);
    auto& frame=result.frame;
    frame.source=FrameSource(r.byte()); frame.across=r.coordinate(); frame.down=r.coordinate();
    frame.registration=Evidence(r.byte()); frame.orientation=Evidence(r.byte()); frame.mode=r.blob();
    result.roll=r.blob(); result.policy=InversionPolicy(r.byte()); result.output=PositiveOutput(r.byte());
    (void)r.blob(64);
    const auto count=r.byte();
    if (count>referenceCount) throw std::invalid_argument("Too many reference entries.");
    for (unsigned i=0;i<count;++i) {
        ReferenceRecord ref;
        ref.role=ReferenceRole(r.byte()); ref.sampler=std::uint8_t(r.byte());
        ref.origin=ReferenceOrigin(r.byte());
        expect(centeredFit); ref.raster=r.geometry(); ref.support=r.rect();
        expect(schema);
        ref.quality={Evidence(r.byte()),Evidence(r.byte()),Evidence(r.byte()),ReferenceScale(r.byte())};
        ref.clipping=ClipEvidence(r.byte()); ref.time=r.time();
        ref.sourceDigest=r.blob(64); ref.dependency=r.blob(64);
        result.references.push_back(std::move(ref));
    }
    if (layout>=2) {
        result.mode=FlatMode(r.byte()); result.enabled=r.flag(); result.reversal=r.flag();
        result.matchedGate=r.blob(64);
        if (r.flag()) result.installGate(r.blob(maxFlatProfileBytes));
        if (r.flag()) {
            const auto size=r.u32();
            if (!size || size>legacyReplayLimit) throw std::invalid_argument("Invalid retained patch size.");
            for (unsigned i=0;i<size;++i) result.patch.push_back(r.rgb());
            // Canonical serialization below verifies both keys and both rounded medians.
            for (int i=0;i<2;++i) { (void)r.blob(64); (void)r.rgb(); }
        }
    }
    if (layout==3) result.film=readFilm(r);
    expect(11);
    if (!r.empty() || result.serialize()!=bytes)
        throw std::invalid_argument("The saved scanner recipe or reference identity is inconsistent.");
    return result;
}
}
