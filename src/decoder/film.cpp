// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include "numeric.hpp"
#include "record_io.hpp"
#include "roll_statistics.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>

namespace cineprint {
namespace {
using Role=ReferenceRole;
using Origin=ReferenceOrigin;
using Brightness=FilmCalibration::Brightness;
using Balance=FilmCalibration::Balance;

void require(bool ok,const char* why)
{
    if (!ok) throw std::invalid_argument(why);
}

void checkRead(const FilmRead& read)
{
    const auto g=read.host.source;
    requireSetupGeometry(g,read.host);
    read.quality.validate();
    const auto& flags=read.source.clipped;
    require(read.source.read && (flags.empty() || (flags.size()==std::size_t(g.width)*g.height &&
        read.quality.scale==ReferenceScale::Native)),"Sensor flags must match the original film pixels.");
    read.source.checkCanceled();
}

Rectangle offset(Rectangle r,int x,int y)
{
    return {r.left+x,r.top+y,r.right+x,r.bottom+y};
}

bool contains(Rectangle outer,Rectangle r)
{
    return r.left>=outer.left && r.top>=outer.top && r.right<=outer.right && r.bottom<=outer.bottom &&
        r.right>r.left && r.bottom>r.top;
}

int population(Rectangle r) { return (r.right-r.left)*(r.bottom-r.top); }

void checkFootprint(const CalibrationRecord& state,const ReferenceRecord& ref,const FilmLock& lock)
{
    const auto window=state.mapping(PreviewRequest::native(ref.raster)).capturedCenters();
    require(contains(window,ref.support),"Film samples include padding.");
    const auto count=population(ref.support);
    const bool base=ref.role==Role::FilmBase;
    require(base || count>=16,"Mark at least 16 film pixels.");
    if (ref.origin!=Origin::Marked) {
        const int w=window.right-window.left,h=window.bottom-window.top;
        const int side=std::max(w,h);
        const auto axis=[&](int size,int lo,int hi) {
            const int cells=(size*std::min(side,338)+side/2)/side;
            if (cells<16) return false;
            for (int i=0;i+5<=cells;i+=base?3:1)
                if (i*size/cells==lo && (i+5)*size/cells==hi) return true;
            return false;
        };
        const auto r=offset(ref.support,-window.left,-window.top);
        require(count<=extendedReplayLimit && axis(w,r.left,r.right) && axis(h,r.top,r.bottom),
                "The saved film patch does not match the detector grid.");
    }
    require(lock.samples.size()==std::size_t(count<=extendedReplayLimit?count:0),
            "Incomplete film sample population.");
}
}

const ReferenceRecord* CalibrationRecord::reference(Role role) const
{
    for (const auto& r:references) if (r.role==role) return &r;
    return nullptr;
}

void CalibrationRecord::forgetReference(Role role)
{
    references.erase(std::remove_if(references.begin(),references.end(),
        [&](const auto& r){return r.role==role;}),references.end());
}

void CalibrationRecord::setReference(ReferenceRecord ref)
{
    forgetReference(ref.role);
    references.push_back(std::move(ref));
}

std::string CalibrationRecord::maskKey() const
{
    return contentDigest(dependency(Role::FilmBase)+(enabled ? gate()->profile.identity+std::to_string(int(mode)) : "raw"));
}

CalibrationRecord CalibrationRecord::withNumericMask(RGB value,std::string provenance) const
{
    auto next=*this;
    if (!next.film) next.film.emplace();
    next.forgetReference(Role::FilmBase);
    next.film->base.reset();
    next.film->numeric=NumericMask{value,std::move(provenance),maskKey()};
    (void)next.serialize();
    return next;
}

RGB CalibrationRecord::effectiveBase() const
{
    if (film && film->numeric) {
        require(film->numeric->dependency==maskKey(),"The numeric mask belongs to a different correction.");
        return film->numeric->value;
    }
    require(film && film->base,"Measure the film base first.");
    return enabled ? film->base->corrected : film->base->raw;
}

DecoderSettings CalibrationRecord::filmSettings() const
{
    DecoderSettings s;
    s.output=output;
    s.flat=enabled ? mode : FlatMode::Bypass;
    s.policy=policy;
    s.reversal=reversal;
    if (!film) return s;
    const auto& f=*film;
    s.negative=f.negative;
    s.model=f.model;
    s.weights=f.weights;
    s.reversalMono=f.reversalMono;
    s.reversalStops=f.reversalTrim;
    const auto k=normalizationFromStops(double(f.anchor)+f.trim);
    for (int c=0;c<3;++c) s.color[c]={f.separate ? f.gammas[c] : f.gamma,
        checkedFloat(double(k)*(f.negative && !f.mono ? f.gains[c] : 1.f)),f.minimum};
    if (f.mono) s.monochrome=ChannelCurve{f.gamma,k,f.minimum};
    return s;
}

ReversalTransform CalibrationRecord::filmLevels() const
{
    ReversalTransform transform;
    const bool match=enabled && mode==FlatMode::FullRGB && !matchedGate.empty();
    if (match) transform.gate=gateScale(*gate());
    if (!film) return transform;
    const auto value=[&](const FilmLock& p) { return match ? p.matched : enabled ? p.corrected[0] : p.raw[0]; };
    transform.mono=film->reversalMono;
    if (film->black && !film->bypass) transform.black=value(*film->black);
    require(transform.black>=0,"Choose a black point with measurable signal.");
    const double span=film->white && !film->bypass ? double(value(*film->white))-transform.black : 1.;
    require(span>=1./4096,"White must be above black. Choose another area.");
    transform.gain=checkedFloat(std::exp2(double(film->reversalTrim))/span);
    require(positiveFinite(transform.gain),"Invalid reversal scale.");
    return transform;
}

bool CalibrationRecord::needsOriginalFilm() const
{
    if (!film) return false;
    for (auto slot:{&film->base,&film->black,&film->white})
        if (*slot && (*slot)->samples.empty()) return true;
    return false;
}

void CalibrationRecord::refreshFilm(const FilmReread& reread)
{
    if (!film) return;
    auto update=[&](Role role,std::optional<FilmLock>& lock) {
        if (!lock) return;
        const auto ref=reference(role);
        require(ref,"Missing film measurement history.");
        checkFootprint(*this,*ref,*lock);
        if (lock->identity==lockIdentity(*ref,*lock)) return;
        if (!lock->samples.empty()) {
            lock=calculateLock(*ref,lock->samples,nullptr);
            return;
        }
        // Large patches can outgrow the saved record. A matching time alone
        // can't tell us whether the operator replaced the clip.
        require(bool(reread),"Return to the original frame at Full to update a large marked area.");
        const auto original=reread(*ref);
        checkRead(original);
        require(original.time==ref->time && original.digest==ref->sourceDigest &&
            original.host.source==ref->raster && ref->dependency==dependency(role) &&
            (ref->clipping!=ClipEvidence::SensorFlags || !original.source.clipped.empty()),
            "Use the same original film frame and framing at Full.");
        auto candidate=calculateLock(*ref,{},&original.source);
        require(candidate.raw==lock->raw,"The marked film sample has changed.");
        lock=std::move(candidate);
    };
    update(Role::FilmBase,film->base);
    update(Role::Black,film->black);
    update(Role::White,film->white);
}

void CalibrationRecord::validateFilm() const
{
    if (!film) return;
    const auto& f=*film;
    require(patch.empty() && bool(gate())==bool(reference(Role::Gate)) &&
        !(reversal && f.negative) && !(f.numeric && f.base) &&
        f.brightness<=Brightness::Fallback && f.balance<=Balance::Fallback &&
        f.pending()==(f.balance==Balance::Pending) && (f.pending() || f.hasBase()) &&
        f.anchor>=-4.5f && f.anchor<=-2.5f && (f.brightness==Brightness::RepresentativeFrame || f.anchor==-3.5f) &&
        std::abs(f.reversalTrim)<=6 && positiveFinite(f.gamma),"Invalid roll settings.");
    for (auto v:f.gammas) require(positiveFinite(v),"Invalid film gamma.");
    require((f.balance==Balance::Measured)==bool(reference(Role::Balance)) &&
            (f.brightness==Brightness::RepresentativeFrame)==bool(reference(Role::Brightness)) &&
            ((f.balance!=Balance::Measured && f.balance!=Balance::Fallback) || signal.kind==ScannerKind::Filmkorn),
            "Missing or incompatible roll measurement.");
    for (float v:f.gains) require(f.balance==Balance::Measured ? v>=.25f && v<=4.f : v==1.f,"Invalid color balance.");
    for (const auto& ref:references) {
        if (ref.role==Role::Gate) continue;
        require(ref.role!=Role::Proposal && ref.role!=Role::ScannerWhite &&
            (ref.clipping!=ClipEvidence::SensorFlags || ref.quality.scale==ReferenceScale::Native),
            "Unsupported film reference or sensor evidence.");
        if (ref.role==Role::Balance) {
            require(ref.origin==Origin::Automatic && signal.kind==ScannerKind::Filmkorn,
                    "Invalid balance area.");
            const auto edges=CaptureMapping(507,380,{0,0,2028,1520},PreviewRequest::native(ref.raster))
                .project({250,170,1850,1330});
            const auto r=ref.support;
            require(r.left==int(edges[0]) && r.top==int(edges[1]) && r.right==int(std::ceil(edges[2])) &&
                    r.bottom==int(std::ceil(edges[3])),"Incorrect balance footprint.");
        } else if (ref.role==Role::Brightness) {
            require(ref.origin==Origin::Automatic || ref.origin==Origin::Marked,"Invalid brightness reference.");
        } else {
            require(ref.origin==Origin::Marked || ref.origin==Origin::Picture ||
                (ref.role!=Role::White && ref.origin==Origin::Margin) ||
                (ref.role==Role::FilmBase && ref.origin==Origin::ClearFilm),"Invalid film measurement origin.");
        }
    }
    if (f.numeric) {
        require(!f.numeric->source.empty() && f.numeric->source.find_first_of("\r\n\0",0,3)==std::string::npos,
            "Enter the source of the numeric mask.");
        for (auto v:effectiveBase()) require(positiveFinite(v),"Enter a positive mask color.");
    }
    if (f.statistics) {
        const auto g=f.statistics->raster;
        // A drawing can precede the first Custom read. Recheck it against the
        // fitted scan once an unpadded reference establishes the framing.
        require(supportedRaster(g) &&
                contains(mapping(PreviewRequest::native(g)).capturedCenters(),f.statistics->area),
                "The marked statistics area includes padding.");
    }
    const auto verify=[&](Role role,const std::optional<FilmLock>& lock) {
        const auto ref=reference(role);
        require(bool(ref)==bool(lock),"Incomplete film lock.");
        if (!ref) return;
        checkFootprint(*this,*ref,*lock);
        require(lock->identity==lockIdentity(*ref,*lock),"The film sample belongs to a different correction.");
        if (!lock->samples.empty())
            require(calculateLock(*ref,lock->samples,nullptr).identity==lock->identity,"Film sample replay failed.");
        for (const auto& rgb:{lock->raw,lock->corrected}) for (float v:rgb)
            require(std::isfinite(v),"Invalid film measurement.");
        require(std::isfinite(lock->matched),"Invalid gate normalization.");
        if (role==Role::FilmBase) {
            for (float v:lock->raw) require(v>(signal.kind==ScannerKind::Filmkorn ? float(1./3839) : 0),
                "Unmeasurable film base.");
            if (gate()) for (float v:lock->corrected) require(positiveFinite(v),"Invalid corrected base.");
        }
    };
    verify(Role::FilmBase,f.base); verify(Role::Black,f.black); verify(Role::White,f.white);
    const auto base=reference(Role::FilmBase);
    const auto g=base ? base->raster : gate() ? gate()->profile.config.geometry : Geometry{0,0,1,1};
    auto trial=*this;
    trial.film->negative=false;
    (void)DecoderPlan(trial,PreviewRequest::native(g));
    trial.film->bypass=false;
    (void)trial.filmLevels();
    if (gate() && (f.black || f.white)) {
        trial.enabled=!enabled;
        (void)trial.filmLevels();
        trial.enabled=enabled;
        if (!matchedGate.empty()) {
            trial.matchedGate.clear();
            trial.enabled=true;
            (void)trial.filmLevels();
            trial.enabled=enabled;
        }
    }
    if (!f.hasBase()) return;
    trial.reversal=false;
    trial.film->negative=true;
    if (f.pending()) trial.film->brightness=Brightness::Fallback;
    (void)DecoderPlan(trial,PreviewRequest::native(g));
    if (f.base && gate()) {
        trial.enabled=!enabled;
        (void)DecoderPlan(trial,PreviewRequest::native(g));
    }
}

CalibrationRecord CalibrationRecord::measureFilm(FilmAction action,const FilmRead& read,
                                                  std::optional<Rectangle> marked) const
{
    checkRead(read);
    auto next=*this;
    if (!next.film) next.film.emplace();
    auto& rollState=*next.film;
    const auto& source=read.source;
    const auto g=read.host.source;
    if (next.frame.source==FrameSource::Unresolved) {
        const int d=std::gcd(g.width,g.height);
        next.frame.source=FrameSource::UnpaddedReference;
        next.frame.across=g.width/d;
        next.frame.down=g.height/d;
        if (rollState.numeric) rollState.numeric->dependency=next.maskKey();
    }
    const auto fit=next.mapping(read.host);
    const auto window=fit.capturedCenters();
    const Geometry scan{0,0,window.right-window.left,window.bottom-window.top};
    require(supportedRaster(scan) && (!marked || contains(window,*marked)),"Select an area within the scan.");
    const bool point=action==FilmAction::Black || action==FilmAction::White;
    const bool clear=action==FilmAction::ClearFilm;
    const bool initial=action==FilmAction::Initialize;
    const bool average=action==FilmAction::AverageFrame;
    const bool remeasure=average || action==FilmAction::Brightness;
    require(action<=FilmAction::White && point==reversal &&
            (point || bool(marked)==(action==FilmAction::MarkedBase)) &&
            (!initial || rollState.pending()) && (!remeasure || !rollState.pending()) &&
            (!average || rollState.negative),
            "Choose a measurement for the current film type and roll.");
    const auto evidence=!source.clipped.empty() ? ClipEvidence::SensorFlags :
        source.confirmedUnclipped ? ClipEvidence::Confirmed : ClipEvidence::Unknown;
    if (initial && next.hasFilmFlat() && !rollState.hasBase())
        throw NoRepresentativeArea("Measure this roll’s mask first.");
    if ((initial || remeasure) && next.hasFilmFlat()) {
        const auto mask=next.reference(Role::FilmBase);
        if (next.reference(Role::Gate)->sourceDigest==read.digest ||
            (mask && mask->origin==Origin::ClearFilm && mask->sourceDigest==read.digest))
            throw NoRepresentativeArea("Move to a picture frame before setting brightness.");
    }
    if (clear || action==FilmAction::MarkedBase)
        require(evidence!=ClipEvidence::Unknown,"Confirm the film base is unclipped.");
    const auto history=[&](Role role,Origin origin,Rectangle area) {
        return ReferenceRecord{role,origin,g,area,read.quality,evidence,read.time,read.digest,next.dependency(role),2};
    };
    // Search inside the scan, then save the rectangle in the original raster.
    const auto full=[&](Rectangle r){return offset(r,window.left,window.top);};
    const auto local=[&](Rectangle r){return offset(r,-window.left,-window.top);};
    NativeReference cropped{[&](int x,int y){return source.pixel(x+window.left,y+window.top);},
                            {},source.confirmedUnclipped,source.cancel};
    if (!source.clipped.empty()) {
        cropped.clipped.reserve(std::size_t(scan.width)*scan.height);
        for (int y=window.top;y<window.bottom;++y) {
            const auto row=source.clipped.begin()+y*g.width;
            cropped.clipped.insert(cropped.clipped.end(),row+window.left,row+window.right);
        }
    }
    FilmGrid grid;
    const auto profile=enabled ? &gate()->profile : nullptr;
    if (profile) {
        grid.filmFlat=next.hasFilmFlat();
        const auto origin=fit.center(window.left,window.top);
        const auto adjacent=fit.center(window.left+1,window.top+1);
        for (int i=0;i<4;++i) {
            const int axis=i%2;
            const double edge=profile->flat.diagnostics().validRegion[i]*
                (axis ? profile->config.geometry.height : profile->config.geometry.width);
            grid.valid[i]=(.5+(edge-origin[axis])/(adjacent[axis]-origin[axis]))/(axis ? scan.height : scan.width);
        }
        if (!point) grid.correct=[&](RGB v,int x,int y) {
            const auto xy=fit.center(x+window.left,y+window.top);
            const auto gains=profile->flat.gainsAt(xy[0],xy[1],mode);
            for (int c=0;c<3;++c) v[c]=checkedFloat(double(v[c])*gains[c]);
            return v;
        };
    }
    std::optional<Rectangle> stats;
    if (rollState.statistics && !point && !(clear && grid.filmFlat)) {
        const auto& m=*rollState.statistics;
        stats=CaptureMapping(next.frame.across,next.frame.down,m.raster,read.host).inward(m.area);
        require(contains(window,*stats),"Mark a larger statistics area.");
    }
    const auto discover=[&] {
        return selectFilmReference(scan,signal.reconstruction(),cropped,grid.filmFlat ? nullptr : profile,clear,
            signal.kind==ScannerKind::Filmkorn ? float(1./3839) : 0,
            stats ? std::optional<Rectangle>{local(*stats)} : std::nullopt,&grid);
    };
    if (point) {
        const bool white=action==FilmAction::White;
        Origin origin=Origin::Marked;
        if (!marked) {
            auto probe=next;
            probe.output=PositiveOutput::Linear;
            probe.film->bypass=true;
            probe.film->reversalMono=false;
            probe.film->reversalTrim=0;
            const DecoderPlan plan(probe,read.host);
            cropped.read=[&](int x,int y) {
                x+=window.left; y+=window.top;
                return plan.pixel(source.pixel(x,y),x,y);
            };
            const auto selection=selectReversalPoint(scan,cropped,white,profile,&grid);
            marked=full(selection.area);
            origin=selection.margin ? Origin::Margin : Origin::Picture;
        }
        require(population(*marked)>=16,"Mark at least 16 film pixels.");
        const auto ref=history(white ? Role::White : Role::Black,origin,*marked);
        next.setReference(ref);
        (white ? rollState.white : rollState.black)=next.calculateLock(ref,{},&source);
        rollState.bypass=false;
    } else if (!remeasure && (!initial || !rollState.hasBase())) {
        Origin origin=Origin::Marked;
        if (!marked) {
            const auto selection=discover();
            marked=full(selection.patch);
            stats=full(selection.statistics);
            origin=clear ? Origin::ClearFilm : selection.origin==BaseOrigin::EstimatedMargin ? Origin::Margin : Origin::Picture;
        }
        const auto ref=history(Role::FilmBase,origin,*marked);
        next.setReference(ref);
        rollState.base=next.calculateLock(ref,{},&source);
        rollState.numeric.reset();
    }
    if (initial || remeasure) {
        if (!stats) {
            try { stats=full(discover().statistics); }
            catch (const NoRepresentativeArea&) {}
        }
        if (initial) rollState.negative=true;
        // Start from the same linear exposure on every measurement. Feeding
        // the previous trim or balance back in would make repeated clicks drift.
        auto probe=next;
        probe.output=PositiveOutput::Linear;
        auto& p=*probe.film;
        p.negative=true; p.anchor=-3.5f; p.trim=0;
        p.brightness=Brightness::Fallback;
        p.balance=Balance::Skipped;
        p.gains={1,1,1};
        std::optional<float> anchor;
        if (stats) anchor=areaBrightness(DecoderPlan(probe,read.host),source,g,*stats);
        if (!initial && !anchor) throw NoRepresentativeArea("Choose a frame with visible picture detail.");
        rollState.anchor=anchor.value_or(-3.5f);
        rollState.trim=0;
        rollState.brightness=anchor ? Brightness::RepresentativeFrame : Brightness::Fallback;
        if (anchor) next.setReference(history(Role::Brightness,rollState.statistics ? Origin::Marked : Origin::Automatic,*stats));
        if (initial || average) {
            const bool eligible=signal.kind==ScannerKind::Filmkorn && !p.mono && policy==InversionPolicy::Photographic;
            next.forgetReference(Role::Balance);
            rollState.gains={1,1,1};
            rollState.balance=eligible ? Balance::Fallback : Balance::Skipped;
            if (eligible && anchor) {
                p.anchor=*anchor;
                const CaptureMapping crop(507,380,{0,0,2028,1520},read.host);
                const auto gains=areaBalance(DecoderPlan(probe,read.host),source,g,crop);
                if (gains) {
                    rollState.balance=Balance::Measured;
                    rollState.gains=*gains;
                    const auto edges=crop.project({250,170,1850,1330});
                    next.setReference(history(Role::Balance,Origin::Automatic,{int(edges[0]),int(edges[1]),
                        int(std::ceil(edges[2])),int(std::ceil(edges[3]))}));
                }
            }
        }
    }
    (void)next.serialize();
    source.checkCanceled();
    return next;
}
}
