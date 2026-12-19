// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "reversal_fixture.hpp"
#include <iostream>
#include <limits>
#include <cstring>

using namespace reversal_test;
using E=DecoderState::LevelEdit;
namespace {
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void reject(F f) {
    try { f(); } catch(const std::exception&) { return; }
    throw std::runtime_error("Expected rejection");
}
void compare(Pixel a,Pixel b) {
    require(a.alpha==b.alpha,"alpha");
    for(int c=0;c<3;++c) require(std::abs(a.rgb[c]-b.rgb[c])<=1.e-6+1.e-5*std::abs(b.rgb[c]),"oracle");
}
void selectionBasis() {
    const auto s=initial();
    NativeReference lamp{[](int,int){return Pixel{{.125f,.5f,.5f},1};}};
    const auto wb=s.measureScannerWhite(host(),lamp,1,"neutral");
    const auto off=wb.measureFlat(host(),{"Reversal","unity","clean",g,{2,2,318,238},
        s.settings().input->reconstruction},uniform(.5f).read,{},true);
    auto cfg=off.settings();
    cfg.flat=FlatMode::FullRGB;
    const auto on=off.configure(cfg);
    // Unbalanced green is brighter. WB makes red brighter at both ends.
    NativeReference scene{[](int x,int y) {
        float v=x<12 || x>=308 || y<8 || y>=232 ? 0.f : .1f+.025f*(y/24);
        if (y>70 && y<170) {
            if (x>=60 && x<130) return Pixel{{.55f,.08f,.08f},1};
            if (x>=190 && x<260) return Pixel{{.08f,.79f,.25f},1};
        }
        if (y>=48 && y<65) {
            if (x>=60 && x<130) return Pixel{{.055f,.008f,.008f},1};
            if (x>=190 && x<260) return Pixel{{.008f,.079f,.025f},1};
        }
        return Pixel{{v,v,v},1};
    }};
    cfg=wb.settings();
    cfg.reversalMono=true;
    for (bool white:{false,true}) {
        for (const auto& test:{wb,off,on,s,wb.configure(cfg),on.editLevels(E::MatchGate)}) {
            const auto picked=test.suggestPoint(host(),scene,1,"colors",white);
            const auto& p=*picked.levels().proposal;
            const bool red=white==test.scannerWBActive();
            require(p.area.left==(red?60:190),"picker used a different color basis");
            require(p.samples.front()==scene.read(p.area.left,p.area.top).rgb,"retained corrected sample");
            if (test.scannerWBActive())
                require(std::abs(picked.pointValue(p)-(white?.59f:.034f))<1e-6f,"WB point value");
        }
    }
}

void savedPoints() {
    const Rectangle r{16,16,48,48};
    // A real reference may turn negative after changing processing paths.
    // Only the stored all-negative case is impossible on every path.
    NativeReference mixed{[](int,int){return Pixel{{.25f,-.5f,.125f},1};}};
    auto signedPoint=balanced(initial()).suggestPoint(host(),mixed,1,"mixed",false,r).editLevels(E::Accept);
    auto cfg=signedPoint.settings();
    cfg.scannerWB=false;
    const auto signedBytes=signedPoint.configure(cfg).serialize();
    const auto signedCopy=DecoderState::deserialize(signedBytes);
    require(signedCopy.reversalTransform().black<0 && signedCopy.serialize()==signedBytes,
            "changed WB invalidated a legitimate signed reference");
    for (const auto& start:{initial(),balanced(initial())}) for (bool white:{false,true}) {
        auto draft=start.suggestPoint(host(),uniform(.25f),3,"draft",white,r);
        const auto mapped=flat(draft);
        for (const auto& updated:{draft.editLevels(E::Compare),draft.editLevels(E::ClearBlack),
                draft.editLevels(E::ClearWhite),mapped,mapped.editLevels(E::MatchGate)}) {
            auto copy=DecoderState::deserialize(updated.serialize());
            const auto& l=copy.levels();
            require(l.proposal && l.proposingWhite==white && !l.black && !l.white &&
                    l.proposal->samples==draft.levels().proposal->samples,"lost or applied legacy proposal");
            require(!copy.editLevels(E::Discard).levels().proposal,"discard failed");
            require(!copy.editLevels(E::Accept).levels().proposal,"accept failed");
        }
        reject([&]{draft.suggestPoint(host(),uniform(.4f),4,"new",!white,r);});
        auto changed=draft.settings();
        changed.input->roll="different";
        reject([&]{draft.configure(changed);});
        // Replace the exact run of little-endian 0.25 triples with -0.25.
        // Rehash the body so the semantic checks must reject it.
        for (const auto& state:{draft,draft.editLevels(E::Accept)}) {
            auto bytes=state.serialize();
            std::string run;
            for (int i=0;i<3*1024;++i) run.append("\0\0\x80\x3e",4);
            const auto pos=bytes.find(run);
            require(pos!=std::string::npos,"missing reference samples");
            for (size_t i=3;i<run.size();i+=4) bytes[pos+i]=char(0xbe);
            const auto hash=bytes.find('\n')+1;
            bytes.replace(hash,64,contentDigest(bytes.substr(hash+65)));
            reject([&]{DecoderState::deserialize(bytes);});
        }
    }
}
}
int main() {
    selectionBasis();
    savedPoints();
    auto s=initial();
    auto cfg=s.settings();
    cfg.reversal=false;
    const auto old=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).configure(cfg);
    require(!old.hasReversal() && old.serialize().find("FILMKORN_DECODER 7\n")==0,"legacy bytes");
    for (const auto& test:{old,flat(old)}) {
        cfg=test.settings();
        cfg.reversal=true;
        const DecoderPlan before(test,host()),after(test.configure(cfg),host());
        for (int x=0;x<g.width;++x) {
            auto a=before.pixel(source(x,51),x,51),b=after.pixel(source(x,51),x,51);
            require(std::memcmp(&a,&b,sizeof(Pixel))==0,"neutral FFC");
        }
    }
    auto locked=points(s);
    const auto wb=balanced(s);
    const auto bytesWB=wb.serialize();
    require(bytesWB.find("FILMKORN_DECODER 9\n")==0 &&
            DecoderState::deserialize(bytesWB).serialize()==bytesWB,"scanner white roundtrip");
    const auto dim=s.measureScannerWhite(host(),whiteReference(.25f),3,"dim",Rectangle{20,20,60,60});
    require(dim.reversalTransform().gate==wb.reversalTransform().gate,"reference exposure changed gains");
    // On this native grid, each cell is 8 x 8. Half the cells deviate by
    // 12.5%, yet all sixteen regional medians match the known reference.
    const Rectangle road{32,24,288,216};
    auto grain=whiteReference();
    grain.read=[](int x,int) {
        constexpr float offsets[]{-.03125f,0,0,.03125f};
        const float delta=offsets[(x/8)%4];
        return Pixel{{.25f+delta,.75f,.5f-2*delta},1};
    };
    reject([&]{s.measureScannerWhite(host(),grain,3,"frame");});
    const auto marked=locked.measureScannerWhite(host(),grain,3,"street",road);
    require(marked.reversalTransform().gate==wb.reversalTransform().gate,"grain changed balance");
    const auto roadReplay=DecoderState::deserialize(marked.serialize());
    require(roadReplay.serialize()==marked.serialize() &&
            roadReplay.reversalTransform().gate==wb.reversalTransform().gate,"grain replay");
    require(flat(roadReplay).scannerWBActive(),"marked WB lost after FFC");
    reject([&]{s.measureScannerWhite(host(),grain,3,"too little support",Rectangle{32,24,56,48});});
    auto mixed=grain;
    mixed.read=[](int x,int){return Pixel{{x<160?.25f:.28125f,.75f,.5f},1};};
    reject([&]{s.measureScannerWhite(host(),mixed,3,"two surfaces",road);});
    mixed.read=[](int x,int){return Pixel{{.25f,.75f,(x/8)%2?.5f:.25f},1};};
    reject([&]{s.measureScannerWhite(host(),mixed,3,"mixed colors",road);});
    grain.clipped.resize(g.width*g.height,ClipMask{false,false,true});
    reject([&]{s.measureScannerWhite(host(),grain,3,"clipped street",road);});
    const DecoderPlan wbPlan(wb,host());
    for (int x=0;x<g.width;++x) compare(wbPlan.pixel(source(x,55),x,55),whiteOracle(source(x,55)));
    compare(wbPlan.pixel(whiteReference().read(1,1),1,1),{{.5f,.5f,.5f},1});
    auto replay=balanced(locked);
    require(replay.serialize()==points(wb).serialize(),"white balance must replay locked points");
    cfg=replay.settings();
    cfg.scannerWB=false;
    require(replay.configure(cfg).reversalTransform().gain==2 &&
            replay.configure(cfg).reversalTransform().black==.125f,"bypass restores film levels");
    cfg=replay.settings(); cfg.reversalMono=true;
    require(!replay.configure(cfg).scannerWBActive() && replay.configure(cfg).reversalTransform().gain==2,"WB in mono");
    cfg.reversalMono=false;
    require(replay.configure(cfg).scannerWBActive(),"WB lost");
    cfg.input->roll="another roll";
    auto changed=replay.configure(cfg);
    require(!changed.scannerWBActive() && !changed.levels().scannerWhite,"implicit reuse");
    require(changed.withScannerWhite(*wb.levels().scannerWhite).scannerWBActive(),"explicit reuse");
    auto matched=flat(wb).editLevels(E::MatchGate);
    require(!matched.scannerWBActive() && matched.reversalTransform().gate==
            flat(s).editLevels(E::MatchGate).reversalTransform().gate,"gate normalization applied twice");
    require(matched.editLevels(E::MatchGate).scannerWBActive(),"gate bypass lost WB");
    reject([&]{balanced(matched);});
    reject([&]{wb.measureScannerWhite(host(),uniform(0),0,"dark");});
    reject([&]{wb.measureScannerWhite(host(),uniform(.5f),0,"tiny",Rectangle{0,0,3,3});});
    auto wbRef=whiteReference();
    wbRef.clipped.resize(g.width*g.height,ClipMask{false,true,false});
    reject([&]{wb.measureScannerWhite(host(),wbRef,0,"clipped");});
    wbRef.clipped.clear();
    auto preview=host(); preview.verifiedFullQuality=false;
    reject([&]{wb.measureScannerWhite(preview,wbRef,0,"preview");});
    auto damaged=*wb.levels().scannerWhite;
    auto serialized=damaged.serialize();
    serialized.back()^=1;
    reject([&]{ScannerWhite::deserialize(serialized);});
    damaged.cells[2].index=0;
    reject([&]{wb.withScannerWhite(damaged);});
    damaged=*wb.levels().scannerWhite;
    damaged.cells[2].samples[0][1]=std::numeric_limits<float>::quiet_NaN();
    reject([&]{wb.withScannerWhite(damaged);});
    damaged.scannerKey="wrong"; reject([&]{wb.withScannerWhite(damaged);});
    require(wb.serialize()==bytesWB,"failed acquisition replaced previous reference");
    for (bool mono:{false,true}) for (bool encoded:{false,true}) {
        cfg=locked.settings();
        cfg.reversalMono=mono;
        cfg.reversalStops=1;
        cfg.output=encoded?PositiveOutput::Intermediate:PositiveOutput::Linear;
        auto bytes=locked.configure(cfg).serialize();
        const auto copy=DecoderState::deserialize(bytes);
        require(copy.serialize()==bytes && bytes.find("FILMKORN_DECODER 8\n")==0,"V8 roundtrip");
        const DecoderPlan plan(copy,host());
        for(int x=0;x<g.width;++x) for(int y=0;y<g.height;y+=11)
            compare(plan.pixel(source(x,y),x,y),oracle(source(x,y),mono,encoded));
        bytes.back()=7;
        reject([&]{DecoderState::deserialize(bytes);});
    }
    auto paired=flat(locked);
    auto norm=paired.editLevels(E::MatchGate);
    auto other=norm.measureFlat(host(),{"Reversal","replacement","unclipped",g,{8,8,312,232},
                                 norm.settings().input->reconstruction},uniform(.8f).read,{},true);
    require(other.levels().gateIdentity.empty() && other.reversalTransform().gain==2 &&
            other.reversalTransform().black==.125f,"replacement must replay both points and clear gate match");
    require(!norm.levels().gateIdentity.empty(),"mutation leaked into prior snapshot");
    reject([&]{norm.withFlat("invalid");});
    cfg=other.settings();
    cfg.flat=FlatMode::BrightnessOnly;
    require(other.configure(cfg).reversalTransform().gain==2,"scalar spatial mode");
    reject([&]{other.configure(cfg).editLevels(E::MatchGate);});
    auto gateOnly=norm.editLevels(E::Compare);
    auto restored=DecoderState::deserialize(gateOnly.serialize());
    for (int x:{50,160,270}) {
        auto v=DecoderPlan(restored,host()).pixel(gate(x,120),x,120);
        for (auto c:v.rgb) require(std::abs(c-1)<.003,"matched gate");
    }
    cfg=norm.settings();
    cfg.flat=FlatMode::Bypass;
    require(norm.configure(cfg).reversalTransform().gain==2,"raw replay");
    require(locked.editLevels(E::ClearBlack).reversalTransform().black==0,"clear black");
    require(locked.editLevels(E::ClearWhite).reversalTransform().gain==1,"clear white");
    cfg=locked.settings();
    cfg.negative=true;
    reject([&]{locked.configure(cfg);});
    cfg.negative=false;
    cfg.input->roll="other";
    require(!locked.configure(cfg).levels().white,"roll reset");
    cfg.reversalStops=7;
    reject([&]{locked.configure(cfg);});
    const Rectangle r{8,8,92,92};
    auto bad=locked.suggestPoint(host(),uniform(.125f),4,"bad",true,r);
    reject([&]{bad.editLevels(E::Accept);});
    require(bad.editLevels(E::Discard).serialize()==locked.serialize(),"discard");
    auto mask=uniform(.5f);
    mask.clipped.resize(g.width*g.height);
    mask.clipped[9*g.width+9][1]=true;
    reject([&]{s.suggestPoint(host(),mask,0,"clip",false,r);});
    reject([&]{s.suggestPoint(host(),uniform(.5f),0,"empty",true);});
    NativeReference ref{[](int x,int y){
        float v=(x<8 || y<8 || x>311 || y>231)?0.f:(x<26 || x>=294)?.02f:y<48?.8f:.2f+.1f*(x/64);
        if (x==40 && y==78) v=10;
        return Pixel{{v,v,v},1};
    },{},true};
    const auto w=s.suggestPoint(host(),ref,0,"sky",true);
    require(!w.levels().white && w.levels().proposal && w.reversalTransform().gain==1,"pending");
    require(w.pointValue(*w.levels().proposal)==.8f,"sky");
    auto b=s.suggestPoint(host(),ref,0,"black",false);
    require(b.pointValue(*b.levels().proposal)<.1f,"dense margin");
    auto half=host(); half.verifiedFullQuality=false;
    reject([&]{s.suggestPoint(half,ref,1,"bad",true);});
    std::atomic<bool> cancel{true}; ref.cancel=&cancel;
    reject([&]{s.suggestPoint(host(),ref,0,"cancel",true);});
    const DecoderPlan plan(locked,host());
    for (const auto v:{std::numeric_limits<float>::max(),std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()})
        reject([&]{plan.pixel({{v,0,0},1},0,0);});
    std::cout<<"Reversal fixtures passed\n";
}
