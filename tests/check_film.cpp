// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include <algorithm>
#include <cmath>
#include <future>
#include <iostream>

using namespace cineprint;
namespace {
constexpr Geometry g{0,0,507,380};
const auto host=PreviewRequest::native(g);
const auto digest=contentDigest("film");
constexpr ReferenceQuality native{Evidence::Verified,Evidence::Verified,Evidence::Verified,ReferenceScale::Native};
using Action=FilmAction;
using Role=ReferenceRole;
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void reject(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("Unsafe film measurement accepted");
}
CalibrationRecord setup(ScannerKind kind=ScannerKind::Filmkorn)
{
    auto s=CalibrationRecord::select({kind,"",{}});
    s.output=PositiveOutput::Linear;
    return s;
}
Pixel encoded(float v)
{
    const auto code=encodeIntermediate(v/.23185391f);
    return {{code,code,code},1};
}
CalibrationRecord reopen(const CalibrationRecord& state)
{
    const auto bytes=state.serialize();
    auto result=CalibrationRecord::deserialize(bytes);
    require(result.serialize()==bytes,"record changed on reopen");
    return result;
}
void blankNegativeCalibration()
{
    auto s=setup(ScannerKind::Custom);
    const RGB tint{.5f,.25f,.125f};
    NativeReference clear{[&](int,int){return Pixel{tint,1};},{},true};
    FilmRead read{host,clear,{},5,digest};
    auto gate=s.acquireGate(host,clear,{},5,digest);
    reject([&]{gate.measureFilm(Action::ClearFilm,read);});
    auto paired=reopen(s.acquireBlankNegative(read));
    require(paired.hasFilmFlat() && paired.enabled && paired.film->pending() &&
        !paired.film->negative && paired.film->base->raw==tint && paired.effectiveBase()==tint,
        "blank negative lost tint or initialized scene settings");
    const auto flat=paired.reference(Role::Gate);
    const auto mask=paired.reference(Role::FilmBase);
    require(flat->origin==ReferenceOrigin::BlankNegative && mask->origin==ReferenceOrigin::ClearFilm &&
            flat->sourceDigest==mask->sourceDigest && flat->time==mask->time &&
            flat->dependency!=mask->dependency,"flat and mask history");
    reject([&]{paired.measureFilm(Action::Initialize,read);});
    auto forged=paired;
    forged.matchedGate=paired.gate()->profile.identity;
    reject([&]{forged.serialize();});
    forged=paired;
    forged.references.front().origin=ReferenceOrigin::Automatic;
    reject([&]{forged.serialize();});
    forged=paired;
    forged.reversal=true;
    reject([&]{forged.acquireBlankNegative(read);});
    require(!gate.hasFilmFlat() && !gate.film,"bare gate measured a mask");
    const auto file=paired.correction();
    auto other=s;
    other.roll="Other stock";
    auto reused=reopen(other.withCorrection(file));
    require(reused.hasFilmFlat() && !reused.film && !reused.reference(Role::FilmBase) &&
            reused.roll==other.roll && reused.correction()==file,"film mask leaked into scanner storage");
    NativeReference picture{[](int x,int) {
        const float k=x<220 ? .25f : .75f;
        return Pixel{{.5f*k,.25f*k,.125f*k},1};
    }};
    FilmRead scene{host,picture,{},6,contentDigest("scene")};
    reject([&]{reused.measureFilm(Action::Initialize,scene);});
    NativeReference different{[](int,int){return Pixel{{.75f,.5f,.25f},1};},{},true};
    auto measured=reused.measureFilm(Action::ClearFilm,{host,different,{},9,contentDigest("new roll")});
    require(measured.effectiveBase()==RGB{.75f,.5f,.25f},"film flat treated as bare light");
    reject([&]{measured.measureFilm(Action::Initialize,{host,different,{},9,contentDigest("new roll")});});
    auto graded=reopen(paired.measureFilm(Action::Initialize,scene));
    require(graded.effectiveBase()==tint && graded.reference(Role::FilmBase)->time==5 &&
            !graded.film->pending() && graded.film->negative,"initialization replaced mask");
    graded.film->trim=.5f;
    const auto saved=graded.serialize();
    for (auto size:{Geometry{0,0,4056,3040},Geometry{0,0,2882,2160},Geometry{0,0,720,540}}) {
        const auto plan=DecoderPlan(graded,PreviewRequest::native(size));
        const auto v=plan.pixel(picture.pixel(0,0),size.width/2,size.height/2);
        const auto want=std::exp2(double(graded.film->anchor)+.5)*(std::pow(4.,1./graded.film->gamma)-1.);
        for (auto c:v.rgb) require(std::abs(c-want)<1e-6+1e-5*want,"wrong signed positive");
    }
    const Rectangle broad{50,20,460,360};
    auto revised=graded.acquireBlankNegative({host,different,{},9,contentDigest("changed")},broad);
    require(revised.film->trim==.5f && revised.film->anchor==graded.film->anchor &&
            revised.film->negative && revised.effectiveBase()==RGB{.75f,.5f,.25f},"replacement changed grade");
    const auto box=revised.reference(Role::FilmBase)->support;
    require(box.left>=50 && box.right<=460 && box.top>=20 && box.bottom<=360,"mask outside measured flat");
    revised=reopen(revised.acquireGate(host,clear,{},11,digest));
    require(!revised.hasFilmFlat() && revised.effectiveBase()==RGB{.75f,.5f,.25f},"empty gate replaced mask");
    auto old=s.acquireGate(host,clear,{},5,digest,broad);
    auto fixed=old.acquireBlankNegative(read);
    require(fixed.reference(Role::Gate)->origin==ReferenceOrigin::MarkedBlankNegative &&
            fixed.reference(Role::Gate)->support.left==50,"same marked frame lost support");
    for (auto otherRead:{FilmRead{host,clear,{},7,digest},FilmRead{host,clear,{},5,contentDigest("other")}})
        require(old.acquireBlankNegative(otherRead).reference(Role::Gate)->origin==ReferenceOrigin::BlankNegative,
                "stale marking carried forward");
    auto bad=clear;
    bad.confirmedUnclipped=false;
    reject([&]{graded.acquireBlankNegative({host,bad,{},5,digest});});
    bad.clipped.assign(g.width*g.height,ClipMask{true,false,false});
    reject([&]{graded.acquireBlankNegative({host,bad,native,5,digest},broad);});
    bad=clear;
    bad.read=[&](int,int){return Pixel{tint,.5f};};
    reject([&]{graded.acquireBlankNegative({host,bad,{},5,digest},broad);});
    reject([&]{graded.acquireBlankNegative(read,Rectangle{30,30,50,50});});
    reject([&]{graded.acquireBlankNegative({host,clear,{Evidence::Conflict},5,digest});});
    require(graded.serialize()==saved,"replacement failure changed grade");
}
void negatives()
{
    auto s=setup();
    NativeReference base{[](int,int){return encoded(.25f);},{},true};
    const auto mark=Rectangle{50,55,120,125};
    auto manual=s.measureFilm(Action::MarkedBase,{host,base,{},3,digest},mark);
    require(manual.film->base->samples.size()==4900 && manual.film->pending(),"incomplete manual lock");
    for (auto quality:{ReferenceQuality{Evidence::Conflict},
                      ReferenceQuality{Evidence::Unknown,Evidence::Conflict},
                      ReferenceQuality{Evidence::Unknown,Evidence::Unknown,Evidence::Conflict}})
        reject([&]{s.measureFilm(Action::MarkedBase,{host,base,quality,3,digest},mark);});
    NativeReference transparent{[](int,int){auto p=encoded(.25f); p.alpha=.9f; return p;},{},true};
    reject([&]{s.measureFilm(Action::MarkedBase,{host,transparent,{},3,digest},mark);});
    NativeReference belowFloor{[](int,int){return encoded(.0001f);},{},true};
    reject([&]{s.measureFilm(Action::MarkedBase,{host,belowFloor,{},3,digest},mark);});
    auto pending=manual;
    pending.film->negative=true;
    pending=reopen(pending);
    reject([&]{DecoderPlan plan(pending,host);});
    manual.film->statistics=StatisticsArea{g,{30,30,480,350}};
    NativeReference scene{[](int x,int){return encoded(x<210 ? .09f : .2f);}};
    auto initialized=manual.measureFilm(Action::Initialize,{host,scene,{},7,digest});
    auto record=reopen(initialized);
    const auto& roll=*record.film;
    require(roll.brightness==FilmCalibration::Brightness::RepresentativeFrame &&
            roll.balance==FilmCalibration::Balance::Measured && roll.gains==RGB{1,1,1},"neutral balance");
    require(record.reference(Role::FilmBase)->time==3 && record.reference(Role::Brightness)->time==7,
            "different measurement times collapsed");
    // Generate a negative with a known positive color ratio of 1 to 2 to 3.
    NativeReference color{[](int x,int) {
        Pixel p{{},1};
        for (int c=0;c<3;++c) {
            const auto response=(x<210 ? 1. : 3.)*(c+1);
            p.rgb[c]=encoded(float(.25/std::pow(1+response,.6))).rgb[c];
        }
        return p;
    }};
    const auto colored=manual.measureFilm(Action::Initialize,{host,color,{},8,digest});
    const auto neutral=.2126*.5+.7152+.0722*1.5;
    for (int c=0;c<3;++c)
        require(std::abs(colored.film->gains[c]-neutral*2/(c+1))<2e-5,"balance normalization");
    const auto expectedAnchor=-3.5+.5*std::log2(.55/(6*std::exp2(-3.5)));
    require(std::abs(colored.film->anchor-expectedAnchor)<2e-5,"positive brightness probe");
    const FilmRead replacementFrame{host,color,{},8,digest};
    reject([&]{manual.measureFilm(Action::AverageFrame,replacementFrame);});
    auto trimmed=record;
    trimmed.film->trim=.75f;
    const auto updated=reopen(trimmed.measureFilm(Action::AverageFrame,replacementFrame));
    require(updated.serialize()==colored.serialize(),"new frame differs from starting on that frame");
    require(updated.measureFilm(Action::AverageFrame,replacementFrame).serialize()==colored.serialize(),
            "repeated frame changed calibration");
    const auto brightOnly=updated.measureFilm(Action::Brightness,{host,scene,{},9,digest});
    require(brightOnly.film->gains==colored.film->gains && brightOnly.reference(Role::Balance)->time==8 &&
            brightOnly.reference(Role::Brightness)->time==9,"brightness-only edit changed balance");
    trimmed.film->negative=false;
    reject([&]{trimmed.measureFilm(Action::AverageFrame,replacementFrame);});
    auto monochrome=colored;
    monochrome.film->mono=true;
    const auto skipped=reopen(monochrome.measureFilm(Action::AverageFrame,{host,scene,{},10,digest}));
    require(skipped.film->balance==FilmCalibration::Balance::Skipped && !skipped.reference(Role::Balance) &&
            skipped.film->gains==RGB{1,1,1},"retained stale balance after monochrome measurement");
    const auto bytes=record.serialize();
    auto corrupt=bytes;
    corrupt[bytes.size()/2]^=1;
    reject([&]{CalibrationRecord::deserialize(corrupt);});
    const auto plan=DecoderPlan(record,host);
    const auto neg=plan.pixel(encoded(.09f),230,130);
    const auto expected=(std::pow(.25/.09,1/.6)-1)*std::exp2(roll.anchor);
    require(std::abs(neg.rgb[1]-expected)<1e-5,"negative response");
    require(plan.pixel(encoded(.31f),30,30).rgb[0]<0,"signed toe lost");
    const auto clipped=plan.pixel(encoded(-.2f),40,110);
    require(clipped.rgb==plan.pixel(encoded(0),40,110).rgb,"one-code floor");
    for (auto size:{Geometry{0,0,4056,3040},Geometry{0,0,2882,2160},Geometry{0,0,3840,2160}}) {
        const DecoderPlan output(record,PreviewRequest::native(size));
        require(output.pixel(encoded(.09f),size.width/2,80).rgb==neg.rgb,"render-size dependent lock");
        if (size.width==3840) require(output.pixel({{1,2,3},.3f},0,0).rgb==RGB{},"negative padding");
    }
    require(bytes==record.serialize(),"render mutated record");
    const auto render=[&](int index) {
        auto independent=CalibrationRecord::deserialize(bytes);
        independent.film->trim=float(index);
        const auto saved=independent.serialize();
        for (auto size:{Geometry{0,0,6000,4000},Geometry{0,0,1441,1080},Geometry{0,0,720,540},g}) {
            const DecoderPlan active(independent,PreviewRequest::native(size));
            const auto v=active.pixel(encoded(.09f),size.width/2,size.height/2);
            require(v.rgb[0]==std::ldexp(neg.rgb[0],index),"concurrent grade changed");
        }
        require(independent.serialize()==saved,"concurrent replay mutated record");
    };
    auto other=std::async(std::launch::async,render,1);
    render(0);
    other.get();
    auto mono=record; mono.film->mono=true;mono.film->model=FilmCurve::StraightLine;
    require(DecoderPlan(reopen(mono),host).pixel(encoded(.25f),51,1).rgb[1]>0,"monochrome response");
    auto unsafe=record; unsafe.film->gamma=.01f;
    reject([&]{unsafe.serialize();});
    auto bright=record; bright.film->trim=6;
    for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
        bright.output=transfer;
        const DecoderPlan monitor(reopen(bright),host);
        require(monitor.outsideMonitoringRange() && !monitor.monitoringAdvice().empty(),"missing range warning");
    }
    unsafe=record; unsafe.film->base->samples[0][0]*=2;
    reject([&]{unsafe.serialize();});
    unsafe=record; unsafe.references.front().time+=1;
    reject([&]{unsafe.serialize();});
    unsafe=record; unsafe.film->gains[0]=5;
    reject([&]{unsafe.serialize();});
    NativeReference uniform{[](int,int){return encoded(.12f);}};
    reject([&]{record.measureFilm(Action::Brightness,{host,uniform,{},8,digest});});
    reject([&]{colored.measureFilm(Action::AverageFrame,{host,uniform,{},8,digest});});
    auto fallback=manual.measureFilm(Action::Initialize,{host,uniform,{},8,digest});
    NativeReference dark{[](int x,int){return encoded(x<210 ? .245f : .224f);}};
    auto dim=manual.measureFilm(Action::Initialize,{host,dark,{},8,digest});
    require(dim.film->brightness==FilmCalibration::Brightness::Fallback &&
            dim.film->anchor==-3.5f && dim.film->gains==RGB{1,1,1},"dark scene fallback");
    require(fallback.film->brightness==FilmCalibration::Brightness::Fallback &&
            fallback.film->balance==FilmCalibration::Balance::Fallback,"missing fallback");
    auto reanchor=fallback.measureFilm(Action::Brightness,{host,scene,{},9,digest});
    require(reanchor.film->balance==FilmCalibration::Balance::Fallback && reanchor.film->anchor==roll.anchor,
            "anchor edit retried balance");
    auto replacement=record.measureFilm(Action::MarkedBase,{host,base,{},16,digest},Rectangle{40,50,80,90});
    require(replacement.film->anchor==roll.anchor && replacement.film->gains==roll.gains &&
            replacement.reference(Role::Balance)->time==7,"replacement changed fixed balance");
    auto numeric=record.withNumericMask({.23f,.25f,.19f},"bench");
    require(reopen(numeric).effectiveBase()[0]==.23f && !numeric.film->base,"numeric lock");
    reject([&]{numeric.withNumericMask({0,.25f,.19f},"bench");});
    reject([&]{numeric.withNumericMask({.23f,.25f,.19f},"");});

    NativeReference noisy{[](int x,int y) {
        const double noise=1+(((x*151+y*89)%113)-56)/240.;
        const float v=float((x<210 ? .09 : .2)*noise);
        return encoded(x%29==0 && y%17==0 ? .0001f : v);
    }};
    auto grain=manual.measureFilm(Action::Initialize,{host,noisy,{},10,digest});
    require(grain.film->brightness==FilmCalibration::Brightness::RepresentativeFrame,"grain and isolated dust");
    noisy.clipped.assign(g.width*g.height,ClipMask{true,false,false});
    auto masked=manual.measureFilm(Action::Initialize,{host,noisy,native,10,digest});
    require(masked.film->brightness==FilmCalibration::Brightness::Fallback,"clipped samples counted");
    auto clear=s.measureFilm(Action::ClearFilm,{host,base,{},3,digest});
    require(clear.reference(Role::FilmBase)->origin==ReferenceOrigin::ClearFilm,"clear film");
    base.confirmedUnclipped=false;
    reject([&]{s.measureFilm(Action::ClearFilm,{host,base,{},3,digest});});
    reject([&]{s.measureFilm(Action::MarkedBase,{host,base,{},3,digest},mark);});
    base.clipped.resize(g.width*g.height); base.clipped[65*g.width+80][1]=true;
    reject([&]{s.measureFilm(Action::MarkedBase,{host,base,native,3,digest},mark);});
    reject([&]{s.measureFilm(Action::MarkedBase,{host,base,{},3,digest},mark);});
    std::cout<<"100 by 80 brightness grid, grain change "<<grain.film->anchor-roll.anchor<<" stops\n";
}

void replay()
{
    const auto plain=setup(ScannerKind::Custom);
    NativeReference source{[](int x,int y){return Pixel{{.3f+.0001f*x,.4f,.35f+.0001f*y},1};},{},true};
    const FilmRead original{host,source,{},45,digest};
    const auto large=plain.measureFilm(Action::MarkedBase,original,Rectangle{20,20,190,170});
    require(large.needsOriginalFilm() && reopen(large).effectiveBase()==large.effectiveBase(),"large patch");
    const auto other=PreviewRequest::native({0,0,720,540});
    NativeReference flat{[](int x,int y){return Pixel{{.8f+.0001f*x,.78f+.0001f*y,.85f},1};},{},true};
    auto gate=plain.acquireGate(host,flat,{},6,contentDigest("gate"));
    auto bytes=gate.correction();
    reject([&]{large.withCorrection(bytes);});
    reject([&]{large.withCorrection(bytes,[&](auto&){auto r=original;r.time+=1;return r;});});
    reject([&]{large.withCorrection(bytes,[&](auto&){auto r=original;r.host=other;return r;});});
    reject([&]{large.withCorrection(bytes,[&](auto&){auto r=original;r.digest=contentDigest("another");return r;});});
    auto reread=large.withCorrection(bytes,[&](auto&){return original;});
    require(reread.film->base->raw==large.effectiveBase() && reread.effectiveBase()!=large.effectiveBase(),
            "large reacquisition");
    auto numeric=plain.withNumericMask({.25f,.21f,.31f},"test");
    reject([&]{numeric.withCorrection(bytes);});
    auto captured=gate.measureFilm(Action::MarkedBase,{other,source,{},4,digest},Rectangle{100,125,225,250});
    auto r=reopen(captured);
    const auto first=r.effectiveBase();
    r.enabled=false; r.mode=FlatMode::BrightnessOnly; r.refreshFilm();
    require(r.effectiveBase()==r.film->base->raw,"bypass replay");
    r.enabled=true;
    require(reopen(r).effectiveBase()!=first,"mode did not change replay");
    auto changed=r.acquireGate(other,flat,{},10,contentDigest("changed"));
    require(changed.film->base->raw==r.film->base->raw &&
            changed.film->base->identity!=r.film->base->identity,"gate replacement lost raw lock");
    auto invalid=changed;invalid.mode=FlatMode::FullRGB;
    reject([&]{invalid.serialize();});
}

void reversal()
{
    auto s=setup(ScannerKind::Custom);s.reversal=true;
    NativeReference black{[](int,int){return Pixel{{.03f,.06f,.09f},1};}};
    NativeReference white{[](int,int){return Pixel{{.6f,.7f,.8f},1};}};
    const Rectangle r{50,40,120,110};
    auto a=s.measureFilm(Action::Black,{host,black,{},10,digest},r);
    NativeReference mixed{[](int x,int) {
        const float v=x<85 ? -.01f : .03f;
        return Pixel{{v,v,v},1};
    }};
    auto signedPoint=s.measureFilm(Action::Black,{host,mixed,{},10,digest},r);
    require(std::abs(signedPoint.film->black->raw[0]-.01f)<1e-7,"signed middle pair");
    NativeReference slope{[](int x,int) {
        const float v=.7f+.0005f*x;
        return Pixel{{v,v,v},1};
    },{},true};
    auto corrected=s.acquireGate(host,slope,{},9,digest);
    corrected=corrected.measureFilm(Action::Black,{host,black,{},10,digest},Rectangle{350,40,420,110});
    // Both raw patches have the same level. The gradient separates them only with correction on.
    reject([&]{corrected.measureFilm(Action::White,{host,black,{},10,digest},r);});
    const auto other=PreviewRequest::native({0,0,720,540});
    auto b=reopen(a.measureFilm(Action::White,{other,white,{},17,contentDigest("white")},r));
    require(b.film->black->samples.size()==4900 && b.reference(Role::White)->time==17 &&
            b.reference(Role::Black)->time==10,"point times and samples");
    const auto before=b.serialize();
    const auto p=DecoderPlan(b,host).pixel({{.06f,-.2f,1.1f},.6f},55,45);
    require(std::abs(p.rgb[0])<1e-6 && p.rgb[1]<0 && p.rgb[2]>1 && p.alpha==.6f,"reversal levels");
    require(b.serialize()==before,"point changed during delivery");
    reject([&]{b.measureFilm(Action::White,{host,black,{},10,digest},r);});
    reject([&]{b.measureFilm(Action::White,{host,white,{},10,digest},Rectangle{1,1,4,4});});
    black.clipped.resize(g.width*g.height);black.clipped[41*g.width+60][2]=true;
    reject([&]{b.measureFilm(Action::Black,{host,black,native,10,digest},r);});
    NativeReference close{[](int x,int) {
        const float v=x<170 ? .042f : x<340 ? .72f : .042001f;
        return Pixel{{v,v,v},1};
    }};
    auto autoBlack=s.measureFilm(Action::Black,{host,close,{},20,digest});
    auto again=s.measureFilm(Action::Black,{host,close,{},20,digest});
    require(autoBlack.serialize()==again.serialize(),"close automatic winner moved");
    auto both=autoBlack.measureFilm(Action::White,{host,close,{},22,digest});
    require(both.film->white->raw[0]>.7f && both.film->black->raw[0]<.05f,"automatic levels");
    const auto frozen=both.serialize();
    const auto nativeValue=DecoderPlan(both,host).pixel({{.1f,.2f,.3f},1},100,100);
    require(DecoderPlan(both,other).pixel({{.1f,.2f,.3f},1},130,150).rgb==nativeValue.rgb &&
            both.serialize()==frozen,"automatic point changed on resize");
}

void splice()
{
    const auto h=PreviewRequest::native({0,0,300,220});
    const auto gate=[](int x,int y){return x>=6 && x<294 && y>=6 && y<214;};
    NativeReference light{[&](int x,int y) {
        const float v=gate(x,y)?1.f:.001f;
        return Pixel{{v,v,v},1};
    },{},true};
    auto s=setup(ScannerKind::Custom).acquireGate(h,light,{},2,digest);
    NativeReference film{[&](int x,int y) {
        float v=gate(x,y)?.16f:.001f;
        if (x>=27 && x<273 && y>=29 && y<192) v=.09f;
        if (x>=10 && x<22 && y>=55 && y<90) v=1;
        if (y==13 || y==14) v=.95f;
        if (y>=99 && y<109 && x>=40 && x<260) return Pixel{{.41f,.42f,.44f},1};
        if (x>=155 && x<166 && y>=70 && y<82) return Pixel{{.35f,.38f,.37f},1};
        return Pixel{{v,v,v},1};
    }};
    auto sample=s.measureFilm(Action::Analyze,{h,film,{},3,digest});
    require(sample.reference(Role::FilmBase)->origin==ReferenceOrigin::Margin &&
            sample.effectiveBase()[0]==.16f,"splice or colored defect won");
}
}
int main() try { blankNegativeCalibration(); negatives(); replay(); reversal(); splice(); }
catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
