// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include "record_io.hpp"
#include <algorithm>
#include <numeric>

namespace cineprint {
namespace {
std::string evidence(const ReferenceRecord& gate)
{
    return gate.clipping==ClipEvidence::SensorFlags ? "Original sensor clipping flags" :
        blankNegative(gate.origin) ? "Operator confirmed an unclipped original blank negative" :
        "Operator confirmed an unclipped original gate";
}

// The CPF carries a digest of its complete acquisition history. A valid CPF
// from another read cannot be substituted under the same scanner settings.
std::string acquisition(const ReferenceRecord& gate)
{
    record_io::Writer w;
    w.blob(gate.dependency); w.blob(gate.sourceDigest); w.time(gate.time);
    w.byte(gate.sampler); w.byte(unsigned(gate.origin)); w.byte(unsigned(gate.clipping));
    w.geometry(gate.raster); w.rect(gate.support);
    const auto& q=gate.quality;
    w.byte(unsigned(q.original)); w.byte(unsigned(q.fullPlayback));
    w.byte(unsigned(q.nonDraft)); w.byte(unsigned(q.scale));
    return "Centered Fit v1 "+contentDigest(w.bytes);
}

void requireUnpadded(const CaptureMapping& map,Geometry g)
{
    const auto r=map.capturedCenters();
    if (r.left || r.top || r.right!=g.width || r.bottom!=g.height)
        throw std::invalid_argument("Show the full reference frame without added bars, or load a matching correction.");
}
}

CaptureMapping CalibrationRecord::mapping(const PreviewRequest& host) const
{
    const auto g=host.source;
    if (frame.source==FrameSource::Unresolved)
        return CaptureMapping(g.width,g.height,g,host);
    return CaptureMapping(frame.across,frame.down,gate_ ? gate_->profile.config.geometry : g,host);
}

const ReferenceRecord& CalibrationRecord::gateReference() const
{
    const auto found=std::find_if(references.begin(),references.end(),
        [](const auto& r){return r.role==ReferenceRole::Gate;});
    if (found==references.end()) throw std::invalid_argument("Missing flat-field history.");
    return *found;
}

bool CalibrationRecord::hasFilmFlat() const
{
    return gate_ && blankNegative(gateReference().origin);
}

void CalibrationRecord::installGate(std::string bytes)
{
    auto profile=parseFlatProfile(bytes);
    gate_=std::make_shared<const LockedFlat>(LockedFlat{std::move(bytes),std::move(profile)});
}

void CalibrationRecord::validateSpatial() const
{
    validateSetup();
    if (frame.registration==Evidence::Conflict || frame.orientation==Evidence::Conflict)
        throw std::invalid_argument("Check the orientation and alignment of the scan.");
    if ((mode!=FlatMode::FullRGB && mode!=FlatMode::BrightnessOnly) || (enabled && !gate_) ||
        (!matchedGate.empty() && (!gate_ || hasFilmFlat() || matchedGate!=gate_->profile.identity)))
        throw std::invalid_argument("Check the flat field and spatial mode.");
    if (!gate_) return;
    const auto& ref=gateReference();
    const auto& cfg=gate_->profile.config;
    const auto r=cfg.region,s=ref.support;
    if (!(cfg.geometry==ref.raster) || r.left!=s.left || r.top!=s.top || r.right!=s.right || r.bottom!=s.bottom ||
        cfg.acquisition!=acquisition(ref) || cfg.clippingEvidence!=evidence(ref) ||
        (ref.clipping==ClipEvidence::SensorFlags)!=gate_->profile.flat.diagnostics().clippedFraction.has_value() ||
        ref.dependency!=dependency(ReferenceRole::Gate) ||
        (ref.clipping==ClipEvidence::SensorFlags && ref.quality.scale!=ReferenceScale::Native) ||
        filmBaseInputKey(cfg.reconstruction)!=filmBaseInputKey(signal.reconstruction()))
        throw std::invalid_argument("The correction does not match the saved gate or scanner.");
    requireUnpadded(mapping(PreviewRequest::native(ref.raster)),ref.raster);
    if (!matchedGate.empty()) (void)gateScale(*gate_);
}

void CalibrationRecord::replaceGateReference(const ReferenceRecord& ref)
{
    references.erase(std::remove_if(references.begin(),references.end(),[](const auto& item) {
        return item.role==ReferenceRole::Gate;
    }),references.end());
    references.push_back(ref);
    enabled=true;
    matchedGate.clear();
}

CalibrationRecord CalibrationRecord::acquireGate(const PreviewRequest& host,const NativeReference& source,
    ReferenceQuality quality,double time,std::string digest,std::optional<Rectangle> marked,const FilmReread& reread) const
{
    auto next=acquireSpatial({host,source,quality,time,std::move(digest)},marked,
                             marked ? ReferenceOrigin::Marked : ReferenceOrigin::Automatic);
    next.refreshFilm(reread);
    (void)next.serialize();
    source.checkCanceled();
    return next;
}

CalibrationRecord CalibrationRecord::acquireBlankNegative(const FilmRead& read,
    std::optional<Rectangle> marked,const FilmReread& reread) const
{
    if (reversal) throw std::invalid_argument("Select Negative to measure a film mask.");
    if (!marked && gate_) {
        const auto& prior=gateReference();
        if ((prior.origin==ReferenceOrigin::Marked || prior.origin==ReferenceOrigin::MarkedBlankNegative) &&
            prior.time==read.time && prior.sourceDigest==read.digest && prior.raster==read.host.source)
            marked=prior.support;
    }
    // The broad patch gives us the lighting gradient. Measure the mask on
    // the same frame once the new gains are available.
    auto next=acquireSpatial(read,marked,marked ? ReferenceOrigin::MarkedBlankNegative :
                                               ReferenceOrigin::BlankNegative);
    // This action replaces the old mask. Only retained reversal points need replay.
    if (next.film) {
        next.film->base.reset();
        next.film->numeric.reset();
        next.forgetReference(ReferenceRole::FilmBase);
        next.refreshFilm(reread);
    }
    return next.measureFilm(FilmAction::ClearFilm,read);
}

CalibrationRecord CalibrationRecord::acquireSpatial(const FilmRead& read,
    std::optional<Rectangle> marked,ReferenceOrigin origin) const
{
    const auto& [host,source,quality,time,digest]=read;
    const auto g=host.source;
    requireSetupGeometry(g,host);
    quality.validate();
    source.checkCanceled();
    if (!source.read || (source.clipped.empty() ? !source.confirmedUnclipped :
        (quality.scale!=ReferenceScale::Native || source.clipped.size()!=std::size_t(g.width)*g.height)))
        throw std::invalid_argument("Use an unclipped original reference. Sensor flags require the original pixel grid.");
    auto next=*this;
    if (next.frame.source==FrameSource::Unresolved) {
        const int d=std::gcd(g.width,g.height);
        next.frame.source=FrameSource::UnpaddedReference;
        next.frame.across=g.width/d;
        next.frame.down=g.height/d;
    }
    requireUnpadded(next.mapping(host),g);
    if (blankNegative(origin) && marked &&
        (!withinCapture(*marked,g) || 20LL*(marked->right-marked->left)*(marked->bottom-marked->top) <
         std::int64_t(g.width)*g.height))
        throw std::invalid_argument("Mark a broad area for lighting correction. Use Film mask for a small patch.");
    const auto rec=signal.reconstruction();
    const auto selection=marked ? FlatSelection{*marked,{}} : selectAutomaticFlat(g,rec,source);
    ReferenceRecord ref{ReferenceRole::Gate,origin,
        g,selection.region,quality,source.clipped.empty() ? ClipEvidence::Confirmed : ClipEvidence::SensorFlags,
        time,digest,next.dependency(ReferenceRole::Gate)};
    const FlatProfileConfig config{rec.scannerDomain.scannerSetup,acquisition(ref),evidence(ref),g,ref.support,rec};
    next.replaceGateReference(ref);
    const auto flat=selection.checked ? *selection.checked : FlatField::calibrateDecoded(
        [&read](int x,int y){return read.source.pixel(x,y);},g,ref.support,rec,source.clipped,source.confirmedUnclipped);
    next.installGate(makeFlatProfile(config,flat));
    return next;
}

std::string CalibrationRecord::correction() const
{
    if (!gate_) throw std::invalid_argument("Measure a flat field first.");
    // Another roll can share the scanner lighting. Its mask and grade are its own.
    auto only=select(signal);
    only.frame=frame;
    only.references={gateReference()};
    only.gate_=gate_;
    auto bytes=only.serialize();
    if (bytes.size()>maxFlatProfileBytes) throw std::invalid_argument("The correction exceeds the file size limit.");
    return bytes;
}

CalibrationRecord CalibrationRecord::withCorrection(std::string_view bytes,const FilmReread& reread) const
{
    auto imported=deserialize(bytes);
    auto next=*this;
    if (frame.source==FrameSource::Unresolved) {
        next.frame.source=imported.frame.source;
        next.frame.across=imported.frame.across;
        next.frame.down=imported.frame.down;
    }
    if (imported.correction()!=bytes || imported.dependency(ReferenceRole::Gate)!=next.dependency(ReferenceRole::Gate))
        throw std::invalid_argument("Choose a correction from the same scanner setup and framing.");
    next.replaceGateReference(imported.gateReference());
    next.gate_=imported.gate_;
    next.refreshFilm(reread);
    (void)next.serialize();
    return next;
}
}
