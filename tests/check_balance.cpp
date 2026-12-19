// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "managed.hpp"
#include <iostream>
#include <algorithm>

using namespace cineprint;
namespace {
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void reject(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("Expected failure");
}
}
int main()
{
    auto start=managed_test::scanner(true);
    const auto retired=managed_test::scanner(false);
    reject([&]{DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(retired.settings());});
    auto s=start.settings();
    auto host=PreviewRequest::native(s.input->capture);
    host.verifiedFullQuality=true;
    s.negative=true;
    s.model=FilmCurve::StraightLine;
    for (auto& curve:s.color) curve.gamma=1;
    auto pending=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(s).supplyBase({.06f,.06f,.06f},"Test").withAnalysisArea({250,170,1850,1330});
    // Independent forward model at gamma one. Entire picture is G = 2R = 4B/3.
    NativeReference scene{[](int x,int){
        const float k=.02f+.04f*(x/2028.f);
        return Pixel{{encodeIntermediate(k*2),encodeIntermediate(k),encodeIntermediate(k*4/3)},1};
    },{},true};
    const auto oldPending=start.configure(s).supplyBase({.06f,.06f,.06f},"Test").withAnalysisArea({250,170,1850,1330});
    const auto unbalanced=DecoderState::deserialize(oldPending.serialize()).enableNegative(host,scene,8,"V6");
    require(pending.serialize().find("FILMKORN_DECODER 7\n")==0,"missing pending version");
    reject([&]{pending.initializeBrightness(host,scene);});
    auto state=pending.enableNegative(host,scene,7,"original");
    require(state.balance().has_value(),"missing balance");
    const auto gains=*state.balance();
    const double g=.2126*.5+.7152+.0722*.75;
    require(std::abs(gains[0]-2*g)<1e-5 && std::abs(gains[1]-g)<1e-5 &&
            std::abs(gains[2]-g/.75)<1e-5,"normalization");
    require(state.brightnessAnchor()==unbalanced.brightnessAnchor(),"anchor changed");
    auto bytes=state.serialize();
    auto copy=DecoderState::deserialize(bytes);
    require(copy.serialize()==bytes && copy.balance()==state.balance(),"reopen");
    const auto old=unbalanced.serialize();
    require(DecoderState::deserialize(old).serialize()==old && !unbalanced.balance(),"V6 changed");
    require(copy.balanceSource()=="original" && copy.balanceFrame()==7,"lost reference");
    auto replaced=copy.supplyBase({.05f,.06f,.07f},"second base");
    require(replaced.balance()==copy.balance() && replaced.balanceSource()=="original" &&
        DecoderState::deserialize(replaced.serialize()).balanceFrame()==7,"base overwrote balance reference");
    auto changed=bytes;
    changed[17]='6';
    reject([&]{DecoderState::deserialize(changed);});
    changed=bytes;
    changed[changed.size()-3]^=1;
    reject([&]{DecoderState::deserialize(changed);});
    changed.replace(changed.size()-5,4,4,'\0');
    changed.replace(19,64,contentDigest(changed.substr(84)));
    reject([&]{DecoderState::deserialize(changed);});
    auto invalid=[&](std::string value) {
        value.replace(19,64,contentDigest(value.substr(84)));
        reject([&]{DecoderState::deserialize(value);});
    };
    changed=bytes;
    changed.back()=6;
    invalid(changed);
    invalid(bytes+"suffix");
    invalid(bytes.substr(0,bytes.size()-1));
    changed=bytes;
    changed.replace(changed.size()-21,8,8,static_cast<char>(0xff));
    invalid(changed); // nonfinite frame
    changed=bytes;
    changed[changed.find("original")]='\n';
    invalid(changed);
    changed=pending.serialize();
    changed[changed.size()-2]=3;
    invalid(changed);
    auto alt=host;
    alt.verifiedFullQuality=false;
    reject([&]{pending.enableNegative(alt,scene,7,"original");});
    auto canceled=scene;
    std::atomic<bool> stop{false};
    canceled.cancel=&stop;
    int count=0;
    canceled.read=[&](int x,int y){ if (++count>10000) stop=true; return scene.read(x,y); };
    reject([&]{pending.enableNegative(host,canceled,7,"original");});
    require(stop && !pending.balance(),"cancel lost");
    auto uniform=scene;
    uniform.read=[&](int,int){return scene.read(900,600);};
    auto fallback=pending.enableNegative(host,uniform,7,"original");
    require(!fallback.balance() && fallback.balanceOrigin()==DecoderState::BalanceOrigin::Fallback,"unsuitable anchor");
    auto retry=DecoderState::deserialize(fallback.serialize()).initializeBrightness(host,scene);
    require(!retry.balance() && retry.balanceOrigin()==DecoderState::BalanceOrigin::Fallback &&
            DecoderState::deserialize(retry.serialize()).serialize()==retry.serialize(),"brightness silently acquired balance");
    auto extreme=scene;
    extreme.read=[](int x,int) {
        const float v=.003f+.008f*(x/2028.f);
        return Pixel{{encodeIntermediate(v*10),encodeIntermediate(v),encodeIntermediate(v)},1};
    };
    require(!pending.enableNegative(host,extreme,7,"original").balance(),"outlier safety");
    // A brighter green base makes green the limiting channel at very low gamma.
    // Probe both sides of the endpoint where K alone overflows but K*g fits.
    auto edge=[&](DecoderState sample){
        const auto g=sample.balance().value()[1];
        const double k=sample.settings().color[1].scale;
        const double l=std::log(double(sample.base()->value.rgb[1])/float(1./3839.));
        const double m=std::log(std::numeric_limits<float>::max()/k);
        require(g<1,"test needs a reducing factor");
        for (double f:{-1.,.5,2.}) {
            auto proposed=sample.settings();
            for(auto& c:proposed.color) c.gamma=float(l/(m-f*std::log(g)));
            if (f>1) { reject([&]{sample.configure(proposed);}); continue; }
            auto valid=sample.configure(proposed);
            auto back=DecoderState::deserialize(valid.serialize());
            require(back.serialize()==valid.serialize(),"extreme grade changed on reopen");
            Pixel black{{0,0,0},1};
            require(DecoderPlan(valid,host).pixel(black,0,0).rgb==DecoderPlan(back,host).pixel(black,0,0).rgb,
                    "extreme grade endpoint drift");
        }
    };
    edge(copy.supplyBase({.03f,.06f,.03f},"numeric"));
    // Paired native reference, with and without a spatial correction.
    NativeReference base{[](int,int){
        return Pixel{{encodeIntermediate(.13f),encodeIntermediate(.26f),encodeIntermediate(.13f)},1};
    },{},true};
    const auto input=*s.input;
    FlatProfileConfig profile{input.reconstruction.scannerDomain.scannerSetup,"Flat","Clear",input.capture,
                              {150,150,1850,1350},input.reconstruction};
    auto pair=copy.measureRegion(host,base,{400,400,432,432},8,"manual");
    edge(pair);
    auto flat=pair.measureFlat(host,profile,base.read,{},true);
    // CL1 regression. A stored, much dimmer empty gate used to exclude
    // all admissible patches even with flat-field correction switched off.
    NativeReference negative{[](int x,int y) {
        const float k=((x/280+y/220)%2) ? .10f : .45f;
        return Pixel{{encodeIntermediate(k),encodeIntermediate(k*.9f),encodeIntermediate(k*.7f)},1};
    },{},false};
    auto plain=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(s);
    auto dim=plain.measureFlat(host,profile,[](int,int){
        const auto v=encodeIntermediate(.02f);
        return Pixel{{v,v,v},1};
    },{},true);
    auto offSettings=dim.settings();
    offSettings.flat=FlatMode::Bypass;
    dim=dim.configure(offSettings);
    auto control=plain.enableNegative(host,negative,9,"scene");
    // Denied first enable must survive an independent mask edit and reopen,
    // including the two paths where the mask was already available.
    auto disabled=plain.settings();
    disabled.negative=false;
    auto scanner=plain.configure(disabled);
    auto denied=negative;
    denied.read=[](int,int)->Pixel { throw std::runtime_error("Source denied"); };
    for (auto initial:{scanner,scanner.supplyBase(control.base()->value.rgb,"numeric"),
                       scanner.analyzeFilm(host,negative,9,"scene")}) {
        DecoderInstance instance;
        instance.publish(instance.snapshot(),initial);
        bool refused=false;
        try { instance.requestNegative(instance.snapshot(),host,denied,9,"scene"); }
        catch (const std::runtime_error& e) { refused=std::string(e.what())=="Source denied"; }
        require(refused,"initial source denial not exercised");
        for (bool reanalyze:{false,true}) {
            const auto prior=instance.snapshot();
            if (reanalyze) instance.publish(prior,prior->analyzeFilm(host,negative,9,"scene"));
            const auto saved=DecoderState::deserialize(instance.snapshot()->serialize());
            require(saved.settings().negative && saved.pendingRollSetup() && !saved.balance(),
                    "lost pending V7 request");
            reject([&]{(void)DecoderPlan(saved,host);});
            reject([&]{saved.initializeBrightness(host,negative);});
            const auto scan=saved.configure(disabled);
            require(DecoderPlan(scan,host).pixel(negative.pixel(20,20),20,20).rgb==
                    DecoderPlan(scanner,host).pixel(negative.pixel(20,20),20,20).rgb,
                    "explicit disable did not restore scanner output");
            instance.publish(instance.snapshot(),saved);
        }
        instance.requestNegative(instance.snapshot(),host,negative,9,"scene");
        require(instance.snapshot()->serialize()==control.serialize(),"retry differs from uninterrupted setup");
        (void)DecoderPlan(*instance.snapshot(),host);
    }
    auto bypass=dim.enableNegative(host,negative,9,"scene");
    auto a=bypass.analysisArea().value(), b=control.analysisArea().value();
    require(bypass.reference()->corrected && bypass.base()->value.rgb==control.base()->value.rgb &&
            a.left==b.left && a.right==b.right && a.top==b.top && a.bottom==b.bottom &&
            bypass.brightnessAnchor()==control.brightnessAnchor() &&
            bypass.balance() && bypass.balance()==control.balance(),"disabled map changed automatic setup");
    auto withMap=bypass.settings();
    withMap.flat=FlatMode::FullRGB;
    auto active=bypass.configure(withMap);
    require(active.base()->value.rgb==*bypass.reference()->corrected &&
            active.configure(bypass.settings()).serialize()==bypass.serialize(),"paired correction lost on toggle");
    reject([&]{active.analyzeFilm(host,negative,9,"scene");});
    auto manual=dim.measureRegion(host,base,{400,400,432,432},8,"manual").enableNegative(host,negative,9,"scene");
    auto noMap=plain.measureRegion(host,base,{400,400,432,432},8,"manual").enableNegative(host,negative,9,"scene");
    require(manual.brightnessOrigin()==DecoderState::BrightnessOrigin::RepresentativeFrame &&
            manual.brightnessAnchor()==noMap.brightnessAnchor() && manual.balance()==noMap.balance(),
            "disabled map changed brightness after manual mask sampling");
    auto corrected=flat.settings(); corrected.flat=FlatMode::FullRGB;
    edge(flat.configure(corrected));
    // The bright band has two competing casts. Only its low-span quarter
    // should influence channel ratios, even when the lower bands disagree.
    NativeReference chart{[](int x,int y){
        int i=std::clamp((x-250)/16,0,99);
        int j=std::clamp((y-174)/16,0,71);
        const double level=.15+.00022*(j*100+i);
        const double r=j<48 ? 1.5 : (i%3==0 ? .8 : .3);
        const double b=j<48 ? .6 : (i%3==0 ? 1.1 : 2.);
        const auto k=float(.06*(.2126*r+.7152+.0722*b)/level);
        return Pixel{{encodeIntermediate(float(k/r)),encodeIntermediate(k),encodeIntermediate(float(k/b))},1};
    },{},true};
    auto ranked=pending.enableNegative(host,chart,42,"ranked");
    auto factors=ranked.balance().value();
    require(std::abs(factors[0]/factors[1]-1/.8)<1e-4 &&
            std::abs(factors[2]/factors[1]-1/1.1)<1e-4,"incorrect patch selection");
    const auto p=scene.pixel(1000,888);
    const auto rgb=DecoderPlan(copy,host).pixel(p,1000,888).rgb;
    require(std::abs(rgb[0]-rgb[1])<1e-5 && std::abs(rgb[2]-rgb[1])<1e-5,"channel application");
    auto edit=copy.settings();
    for (auto& c:edit.color) c.scale*=2;
    auto trim=copy.configure(edit);
    auto twice=DecoderPlan(trim,host).pixel(p,1000,888).rgb;
    for (int c=0;c<3;++c) require(twice[c]==rgb[c]*2,"trim");
    require(trim.initializeBrightness(host,scene).serialize()==bytes,"brightness changed color");
    edit.negative=false;
    auto off=trim.configure(edit);
    require(DecoderPlan(off,host).pixel(p,1000,888).rgb==managed_test::reference(p).rgb,"scanner tinted");
    NativeReference noFrame{};
    require(off.enableNegative(host,noFrame,123,"unused").serialize()==trim.serialize(),"toggle sampled");
    edit.negative=true;
    edit.monochrome=edit.color[0];
    auto skipped=pending.configure(edit).enableNegative(host,scene,7,"original");
    require(!skipped.balance() && skipped.balanceOrigin()==DecoderState::BalanceOrigin::Skipped,"mono acquisition");
    require(!DecoderState::deserialize(skipped.serialize()).configure(s).enableNegative(host,noFrame,8,"unused").balance(),
            "color switch must not acquire B");
    auto strict=s;
    strict.policy=InversionPolicy::Strict;
    for (auto& c:strict.color) c.minimumTransmission=.00001f;
    require(!pending.configure(strict).enableNegative(host,scene,7,"strict").balance(),"Strict acquisition");
    const auto mono=DecoderPlan(trim.configure(edit),host).pixel(p,1000,888).rgb;
    require(mono[0]==mono[1] && mono[1]==mono[2],"mono tinted");
    edit.input->roll="Next";
    require(!trim.configure(edit).balance() && !trim.withoutLocks().balance(),"stale balance");
    std::cout<<"Balance acquisition, persistence, invalid records, fallback, cancellation and edits passed\n";
}
