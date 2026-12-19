// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "managed.hpp"
#include <iostream>
#include <cstring>
using namespace cineprint;
void require(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
template<class F> void reject(F f){try{f();}catch(const std::exception&){return;}throw std::runtime_error("expected rejection");}
int main(){
    auto a=managed_test::scanner(true),b=managed_test::scanner(false);
    const auto g=a.settings().input->capture;
    auto h=PreviewRequest::native(g);h.verifiedFullQuality=true;
    const DecoderPlan plan(a,h);
    for(int y=0;y<g.height;y+=7)for(int x=0;x<g.width;++x) {
        auto p=managed_test::fixture(x,y),expected=managed_test::reference(p),got=plan.pixel(p,x,y);
        require(!std::memcmp(&expected,&got,sizeof p),"linear reference or alpha");
    }
    for(float code:{10.f,INFINITY,-INFINITY,NAN})reject([&]{plan.pixel({{.1f,code,.2f},1},0,0);});
    require(a.baseDependency()!=b.baseDependency(),"input identity");
    auto s=a.settings();s.input->acquisition=Acquisition::Other;
    reject([&]{a.configure(s);});
    reject([&]{DecoderState{}.configure(a.settings());});
    auto measure=[&](DecoderState st,bool managed) {
        auto input=*st.settings().input;
        auto sample=[=](int x,int y){
            float v=.23f+.14f*float(x)/g.width+.025f*float(y)/g.height;
            return managed?v:managed_test::linear(v);
        };
        NativeReference ref{[=](int x,int y){
            float v=sample(x,y);return Pixel{{v,v,v},1};
        },{},true};
        FlatProfileConfig config{input.reconstruction.scannerDomain.scannerSetup,"Test frame","Unclipped",g,
                                 {150,150,1850,1350},input.reconstruction};
        auto flat=st.measureFlat(h,config,ref.read,{},true);
        auto pair=flat.measureRegion(h,ref,{400,400,472,472},42,"A",FlatMode::FullRGB);
        require(pair.reference()->samples.empty(),"stress reference");
        auto alt=pair.changePairedMode(FlatMode::BrightnessOnly,&h,&ref,"A");
        NativeReference scene{[=](int x,int){
            float e=(x%37<14)?.09f:.21f;
            float v=managed?e:managed_test::linear(e);
            return Pixel{{v,v,v},1};
        },{},true};
        auto state=alt.withAnalysisArea({128,128,1756,1162}).enableNegative(h,scene,43,"B");
        auto again=state.initializeBrightness(h,scene);
        require(again.brightnessAnchor()==state.brightnessAnchor(),"brightness reset");
        auto copy=DecoderState::deserialize(state.serialize());
        require(copy.serialize()==state.serialize(),"reopen");
        return copy;
    };
    auto u=measure(a,true),v=measure(b,false);
    require(u.brightnessAnchor()==v.brightnessAnchor() && u.reference()->raw.value.rgb==v.reference()->raw.value.rgb &&
        u.reference()->corrected==v.reference()->corrected,"reference acquisition");
    reject([&]{a.withFlat(v.flat()->bytes);});
    auto next=u.configure(b.settings());
    require(!next.base()&&!next.flat()&&!next.reference()&&next.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending,"stale locks");
    for(bool neg:{false,true})for(auto mode:{FlatMode::Bypass,FlatMode::BrightnessOnly})
        for(auto output:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
            auto change=[&](DecoderState state){auto edit=state.settings();edit.negative=neg;edit.flat=mode;edit.output=output;
                return state.configure(edit);};
            auto m=change(u),l=change(v);
            DecoderPlan managed(m,h),linear(l,h);
            for(int y=2;y<g.height;y+=31)for(int x=0;x<g.width;x+=29) {
                auto p=managed_test::fixture(x,y),q=p;
                for(auto& c:q.rgb)c=managed_test::linear(c);
                auto left=managed.pixel(p,x,y),right=linear.pixel(q,x,y);
                require(!std::memcmp(&left,&right,sizeof p),"double decode or active path mismatch");
            }
        }
    std::cout<<"Managed input, signed range, locks, replacement, brightness and four switch states passed\n";
}
