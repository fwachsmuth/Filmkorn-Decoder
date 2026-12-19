// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "numeric.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <cmath>

namespace cineprint {
namespace {
constexpr double minimumSpan=1.0/4096;
}
RGB gateScale(const LockedFlat& flat)
{
    // The flat preserves each channel's mean. Matching an empty gate also
    // divides out those means so the bare light reads as neutral white.
    RGB scale{};
    for (int c=0;c<3;++c) {
        const auto mean=flat.profile.flat.diagnostics().gridMean[c];
        if (!positiveFinite(mean) || mean<minimumSpan)
            throw std::invalid_argument("Unusable empty-gate mean");
        scale[c]=checkedFloat(1/mean);
        if (!positiveFinite(scale[c])) throw std::invalid_argument("Invalid gate scale");
    }
    return scale;
}

namespace {
float average(RGB v)
{
    return checkedFloat((double(v[0])+v[1]+v[2])/3);
}

template<class Visit>
void positions(Rectangle r,Visit visit)
{
    const int w=r.right-r.left,h=r.bottom-r.top;
    const int nx=std::min(w,32),ny=std::min(h,32);
    if (nx*ny<16) throw std::invalid_argument("Mark a larger film area");
    for (int j=0;j<ny;++j) for (int i=0;i<nx;++i)
        visit(r.left+(2*i+1)*w/(2*nx),r.top+(2*j+1)*h/(2*ny));
}

float median(std::vector<float>& values)
{
    std::sort(values.begin(),values.end());
    const auto n=values.size();
    return checkedFloat((double(values[(n-1)/2])+values[n/2])*.5);
}
}

Pixel ReversalTransform::apply(Pixel p) const
{
    for (int c=0;c<3;++c) p.rgb[c]=checkedFloat(double(p.rgb[c])*gate[c]);
    if (mono) p.rgb.fill(average(p.rgb));
    for (auto& v:p.rgb) v=checkedFloat(double(checkedFloat(double(v)-black))*gain);
    return p;
}

const ReversalLevels& DecoderState::levels() const
{
    if (!levels_) throw std::invalid_argument("Select Reversal first");
    return *levels_;
}

bool DecoderState::scannerWBActive() const
{
    return settings_.reversal && !settings_.reversalMono && settings_.scannerWB &&
        (settings_.flat!=FlatMode::FullRGB || levels().gateIdentity.empty());
}

float DecoderState::pointValue(const ReversalPoint& point) const
{
    const auto mode=settings_.flat;
    const bool match=mode==FlatMode::FullRGB && !levels().gateIdentity.empty();
    return point.levels[match ? 3 : (scannerWBActive()?4:0)+unsigned(mode)];
}

ReversalTransform DecoderState::reversalTransform() const
{
    ReversalTransform result;
    if (!settings_.reversal) return result;
    const auto& l=levels();
    result.mono=settings_.reversalMono;
    if (settings_.flat==FlatMode::FullRGB && !l.gateIdentity.empty()) result.gate=gateScale(*flat_);
    else if (scannerWBActive()) result.gate=l.whiteGains[unsigned(settings_.flat)];
    if (!l.bypass && l.black) result.black=pointValue(*l.black);
    const double span=!l.bypass && l.white ? double(pointValue(*l.white))-result.black : 1;
    if (!(span>=minimumSpan)) throw std::invalid_argument("White must be above black. Choose another area.");
    result.gain=checkedFloat(std::exp2(double(settings_.reversalStops))/span);
    if (!positiveFinite(result.gain)) throw std::invalid_argument("Invalid reversal scale");
    return result;
}

void DecoderState::validateReversal() const
{
    if (settings_.scannerWB && (!levels_ || !levels_->scannerWhite))
        throw std::invalid_argument("Measure a scanner white reference first.");
    if (!levels_) {
        if (settings_.reversal || settings_.reversalMono || settings_.reversalStops!=0)
            throw std::invalid_argument("Missing reversal calibration");
        return;
    }
    if (!supportsBalance() || (settings_.reversal && settings_.negative) ||
        !(std::abs(settings_.reversalStops)<=6))
        throw std::invalid_argument("Invalid reversal settings. Use a fresh Decoder.");
    if (!levels_->gateIdentity.empty() && (!flat_ || levels_->gateIdentity!=flat_->profile.identity))
        throw std::invalid_argument("Confirm the matching empty gate again");
    if (levels_->proposingWhite && !levels_->proposal)
        throw std::invalid_argument("Missing white suggestion");
    (void)reversalTransform();
}

// Rebuild every spatial path from the same native positions. Render actions
// only select an already computed scalar. The gate never contains film data.
void DecoderState::deriveLevels(ReversalLevels& l) const
{
    if (l.scannerWhite) deriveScannerWhite(l);
    for (auto* slot:{&l.black,&l.white,&l.proposal}) {
        if (!*slot) continue;
        auto& p=**slot;
        if (!settings_.input || !withinCapture(p.area,settings_.input->capture) ||
            p.inputKey!=dependencyFor(FlatMode::Bypass) || p.source.empty() || p.source.size()>4096 ||
            p.source.find_first_of("\r\n\0",0,3)!=std::string::npos || !std::isfinite(p.frame) ||
            (p.manual && p.margin))
            throw std::invalid_argument("Invalid or incompatible film point");
        std::array<std::vector<float>,7> values;
        const auto add=[&](unsigned mode,RGB rgb) {
            values[mode].push_back(average(rgb));
            if (!l.scannerWhite) return;
            for (int c=0;c<3;++c) rgb[c]=checkedFloat(double(rgb[c])*l.whiteGains[mode][c]);
            values[4+mode].push_back(average(rgb));
        };
        const auto scale=flat_ ? gateScale(*flat_) : RGB{1,1,1};
        std::size_t n=0;
        positions(p.area,[&](int x,int y) {
            if (n>=p.samples.size()) throw std::invalid_argument("Incomplete film sample");
            const auto v=p.samples[n++];
            add(0,v);
            if (!flat_) return;
            for (auto mode:{FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
                const auto g=flat_->profile.flat.gainsAt(x+.5,y+.5,mode);
                RGB out{};
                for (int c=0;c<3;++c) out[c]=checkedFloat(v[c]*g[c]);
                add(unsigned(mode),out);
                if (mode==FlatMode::FullRGB) {
                    for (int c=0;c<3;++c) out[c]=checkedFloat(double(out[c])*scale[c]);
                    values[3].push_back(average(out));
                }
            }
        });
        if (n!=p.samples.size()) throw std::invalid_argument("Unexpected film sample count");
        // All calibration gains are positive. A different WB or flat may change
        // the sign of a mixed patch, but cannot rescue an entirely negative one.
        if (std::all_of(p.samples.begin(),p.samples.end(),[](const RGB& v) {
            return v[0]<0 && v[1]<0 && v[2]<0;
        })) throw std::invalid_argument("Insufficient signal. Select a different film area.");
        for (std::size_t i=0;i<values.size();++i) p.levels[i]=values[i].empty()?0:median(values[i]);
    }
}

DecoderState DecoderState::suggestPoint(const PreviewRequest& host,const NativeReference& ref,
                                        double frame,std::string source,bool white,
                                        std::optional<Rectangle> manual) const
{
    if (!settings_.reversal || !settings_.input || !ref.read)
        throw std::invalid_argument("Select a scanner and Reversal first");
    if (levels().proposal)
        throw std::invalid_argument("Accept or discard the pending film point first.");
    const auto& input=*settings_.input;
    const auto g=input.capture;
    requireNativeReference(g,host);
    if (!ref.clipped.empty() && ref.clipped.size()!=std::size_t(g.width)*g.height)
        throw std::invalid_argument("Invalid clipping data");
    const auto mode=settings_.flat;
    if (mode!=FlatMode::Bypass && !flat_) throw std::invalid_argument("Missing flat");
    const ScannerSignalReconstruction scanner(input.reconstruction);
    const auto sample=[&](int x,int y) {
        auto v=scanner.reconstruct(ref.pixel(x,y),input.reconstruction.decodedSource).pixel();
        if (!(v.alpha>0)) throw std::invalid_argument("Use an opaque scan");
        return v;
    };
    ReversalPoint p;
    p.manual=bool(manual);
    p.frame=frame;
    p.source=std::move(source);
    p.inputKey=dependencyFor(FlatMode::Bypass);
    p.clippingKnown=!ref.clipped.empty() || ref.confirmedUnclipped;
    if (manual) {
        if (!withinCapture(*manual,g)) throw std::invalid_argument("Mark an area inside the scan");
        p.area=*manual;
    } else {
        const auto scale=reversalTransform().gate;
        NativeReference linear;
        linear.cancel=ref.cancel;
        linear.clipped=ref.clipped;
        linear.read=[&](int x,int y) {
            auto v=sample(x,y);
            if (mode!=FlatMode::Bypass) {
                const auto gains=flat_->profile.flat.gainsAt(x+.5,y+.5,mode);
                for (int c=0;c<3;++c) v.rgb[c]=checkedFloat(v.rgb[c]*gains[c]);
            }
            // Rank in the same light as pointValue(), including WB without FFC.
            for (int c=0;c<3;++c) v.rgb[c]=checkedFloat(double(v.rgb[c])*scale[c]);
            return v;
        };
        const auto pick=selectReversalPoint(g,linear,white,mode==FlatMode::Bypass?nullptr:&flat_->profile);
        p.area=pick.area;
        p.margin=pick.margin;
    }
    if (!ref.clipped.empty()) for (int y=p.area.top;y<p.area.bottom;++y) {
        ref.checkCanceled();
        for (int x=p.area.left;x<p.area.right;++x) {
            const auto& c=ref.clipped[std::size_t(y)*g.width+x];
            if (c[0] || c[1] || c[2]) throw std::invalid_argument("Choose an unclipped film area");
        }
    }
    positions(p.area,[&](int x,int y) { p.samples.push_back(sample(x,y).rgb); });
    auto l=std::make_shared<ReversalLevels>(levels());
    l->proposal=std::move(p);
    l->proposingWhite=white;
    deriveLevels(*l);
    const auto v=pointValue(*l->proposal);
    if (!(v>=0) || (white && v<minimumSpan))
        throw std::invalid_argument("Insufficient signal. Select a different film area.");
    ref.checkCanceled();
    DecoderState next=*this;
    next.levels_=std::move(l);
    return next;
}

DecoderState DecoderState::editLevels(LevelEdit action) const
{
    if (!settings_.reversal) throw std::invalid_argument("Select Reversal first");
    auto l=std::make_shared<ReversalLevels>(levels());
    switch (action) {
    case LevelEdit::Accept:
        if (!l->proposal) throw std::invalid_argument("Suggest a film point first");
        (l->proposingWhite ? l->white : l->black)=std::move(l->proposal);
        l->bypass=false;
        break;
    case LevelEdit::Discard: break;
    case LevelEdit::ClearBlack: l->black.reset(); break;
    case LevelEdit::ClearWhite: l->white.reset(); break;
    case LevelEdit::Compare: l->bypass=!l->bypass; break;
    case LevelEdit::MatchGate:
        if (!l->gateIdentity.empty()) l->gateIdentity.clear();
        else {
            if (!flat_ || settings_.flat!=FlatMode::FullRGB)
                throw std::invalid_argument("Enable Full RGB flat-field correction first");
            l->gateIdentity=flat_->profile.identity;
        }
        deriveLevels(*l);
        break;
    default: throw std::invalid_argument("Unknown film level action");
    }
    if (action==LevelEdit::Accept || action==LevelEdit::Discard) {
        l->proposal.reset();
        l->proposingWhite=false;
    }
    DecoderState next=*this;
    next.levels_=std::move(l);
    next.validateReversal();
    return next;
}
} // namespace cineprint
