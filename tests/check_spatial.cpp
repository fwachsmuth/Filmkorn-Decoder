// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>

using namespace cineprint;
namespace {
constexpr Geometry full{0,0,4056,3040},work{0,0,2882,2160},small{0,0,720,540};
const auto digest=contentDigest("original");
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void reject(F f) {
    try { f(); } catch (const std::invalid_argument&) { return; } catch (const std::domain_error&) { return; }
    throw std::runtime_error("Unsafe calibration accepted");
}

void geometry()
{
    const CaptureMapping native(507,380,full,PreviewRequest::native(work));
    require(native.center(0,0)==std::array<double,2>{17./27,19./27},"working offset");
    const CaptureMapping quarter(507,380,work,PreviewRequest::native(small));
    require(quarter.center(0,0)[1]==981./760,"rounded gate offset");
    for (auto g:{work,small,full,{0,0,101,103},{0,0,1,1},{0,0,1,8192},{0,0,8192,1},
                 {0,0,6000,4000},{0,0,3840,2160},{0,0,2434,1824},{0,0,576,324},{0,0,2028,1520}}) {
        auto host=PreviewRequest::native(g);
        const CaptureMapping m(507,380,work,host);
        auto s=m.capturedCenters();
        for (int i=0;i<2;++i) {
            const int size=i?g.height:g.width,unit=i?507:380;
            const int span=std::min(g.width*380,g.height*507);
            for (int x=0;x<size;++x) {
                const int d=(2*x+1-size)*unit;
                require(((i?s.top:s.left)<=x && x<(i?s.bottom:s.right))==(d>=-span && d<span),"Fit membership");
            }
        }
        const Rectangle r{244,276,1843,1838};
        const auto edges=m.project(r);
        const double scale=std::min(g.width/507.,g.height/380.)/(2160./380);
        require(std::abs(edges[0]-(g.width*.5+(r.left-1441)*scale))<1e-10 &&
                std::abs(edges[3]-(g.height*.5+(r.bottom-1080)*scale))<1e-10,"projected overlay");
        host.transformed=true;
        reject([&]{ CaptureMapping bad(507,380,work,host); });
    }
    auto host=PreviewRequest::native(work);
    host.source=host.output=small;
    host.actionScale={double(float(720./2882)),.25};
    CaptureMapping scaled(507,380,work,host);
    require(scaled.center(10,11)==quarter.center(10,11),"scaled action");
    host.actionScale[0]=.25;
    reject([&]{ CaptureMapping bad(507,380,work,host); });
    for (int side:{4,5}) {
        CaptureMapping tie(1,1,{0,0,4,4},PreviewRequest::native({0,0,side,4}));
        require(tie.capturedCenters().left==0 && tie.capturedCenters().right==4,"half-open padding tie");
    }
}

Pixel smooth(Geometry g,int x,int y) {
    const double scale=std::min(g.width/507.,g.height/380.);
    const double u=(x+.5-g.width*.5)/(507*scale),v=(y+.5-g.height*.5)/(380*scale);
    const double falloff=1-.18*u*u-.12*v*v;
    return {{encodeIntermediate(float(.5*falloff)),encodeIntermediate(float(.25*falloff)),
             encodeIntermediate(float(.125*falloff))},-.0f};
}

void holdout(CalibrationRecord record,Geometry g)
{
    record.output=PositiveOutput::Linear;
    const auto host=PreviewRequest::native(g);
    const auto s=record.mapping(host).capturedCenters();
    for (auto mode:{FlatMode::FullRGB,FlatMode::BrightnessOnly}) {
        record.mode=mode;
        DecoderPlan plan(record,host);
        double total[3]{},squares[3]{};
        int count=0;
        for (int y=0;y<g.height;y+=3) for (int x=0;x<g.width;x+=3) {
            const auto source=smooth(g,x,y);
            const auto p=plan.pixel(source,x,y);
            require(std::signbit(p.alpha),"lost signed alpha");
            if (x<s.left || x>=s.right || y<s.top || y>=s.bottom) {
                require(p.rgb==source.rgb,"altered padding");
                continue;
            }
            ++count;
            const auto pos=record.mapping(host).center(x,y);
            const auto gain=record.gate()->profile.flat.gainsAt(pos[0],pos[1],mode);
            for (int c=0;c<3;++c) {
                const float raw=decodeIntermediate(source.rgb[c])*.23185391f;
                require(p.rgb[c]==float(raw*gain[c]),"pixel rounding");
                total[c]+=p.rgb[c]; squares[c]+=double(p.rgb[c])*p.rgb[c];
            }
        }
        std::cout<<"Working gate at "<<g.width<<" mode "<<int(mode)<<" relative RMS";
        for (int c=0;c<3;++c) {
            const double rms=std::sqrt(std::max(0.,count*squares[c]/(total[c]*total[c])-1));
            require(rms<.01,"working holdout exceeds one percent");
            std::cout<<" "<<rms;
        }
        std::cout<<'\n';
    }
}

void spatial()
{
    auto setup=CalibrationRecord::select({ScannerKind::Filmkorn,"",{}});
    auto host=PreviewRequest::native(small);
    NativeReference f{[](int x,int y){return smooth(small,x,y);},{},true};
    const auto acquire=[&] { return setup.acquireGate(host,f,{},21,digest); };
    f.confirmedUnclipped=false;
    reject(acquire);
    f.confirmedUnclipped=true;
    host.thumbnail=true; reject(acquire); host.thumbnail=false;
    host.sourcePAR=2; reject(acquire); host.sourcePAR=1;
    reject([&]{setup.acquireGate(host,f,{Evidence::Unknown,Evidence::Conflict},21,digest);});
    reject([&]{setup.acquireGate(PreviewRequest::native({0,0,960,540}),f,{},21,digest);});
    f.clipped.resize(small.width*small.height);
    reject(acquire);
    f.clipped.clear();
    auto gate=acquire();
    require(gate.references[0].quality.scale==ReferenceScale::Unknown && gate.frame.mode.empty(),"inferred native");
    const auto bytes=gate.serialize();
    gate=CalibrationRecord::deserialize(bytes);
    for (auto g:{full,work,small,{0,0,3840,2160},{0,0,2434,1824},{0,0,313,541}}) holdout(gate,g);
    require(gate.serialize()==bytes,"render changed gate");

    const auto file=gate.correction();
    reject([&]{setup.withCorrection(gate.gate()->bytes);});
    reject([&]{setup.withCorrection(file.substr(1));});
    auto wrong=setup; wrong.frame.mode="different";
    reject([&]{wrong.withCorrection(file);});
    wrong=setup; wrong.signal.label="other light";
    reject([&]{wrong.withCorrection(file);});
    wrong=gate; wrong.references[0].time=23;
    reject([&]{wrong.serialize();});
    wrong=gate; wrong.references[0].quality.original=Evidence::Verified;
    reject([&]{wrong.serialize();});
    wrong=gate; wrong.matchedGate=contentDigest("wrong gate");
    reject([&]{wrong.serialize();});
    auto pair=setup.withCorrection(file);
    pair.enabled=false;
    pair.references.push_back({ReferenceRole::FilmBase,ReferenceOrigin::Marked,work,{311,442,313,443},
        {},ClipEvidence::Confirmed,77,contentDigest("patch"),pair.dependency(ReferenceRole::FilmBase)});
    pair.patch={RGB{.11f,.2f,.032f},RGB{.12f,.09f,.07f}};
    const auto a=pair.replay();
    const auto copy=CalibrationRecord::deserialize(pair.serialize());
    require(copy.replay().corrected==a.corrected && copy.correction()==file,"reopen or correction leaked roll data");
    for (int c=0;c<3;++c) {
        double sum=0;
        for (int i=0;i<2;++i) {
            const double x=360.+(311.5+i-1441.)*(720.*380)/(2160.*507);
            const double y=270.+(442.5-1080.)*(720.*380)/(2160.*507);
            sum+=float(pair.patch[i][c]*pair.gate()->profile.flat.gainsAt(x,y,FlatMode::FullRGB)[c]);
        }
        require(a.corrected[c]==float(sum*.5) && a.raw[c]==float((double(pair.patch[0][c])+pair.patch[1][c])*.5),
                "median of rounded products");
    }
    pair.mode=FlatMode::BrightnessOnly;
    const auto b=pair.replay();
    require(b.rawIdentity==a.rawIdentity && b.correctedIdentity!=a.correctedIdentity,"mode dependencies");
    const auto replacement=pair.acquireGate(host,f,{},25,contentDigest("replacement"));
    require(replacement.replay().rawIdentity==b.rawIdentity &&
            replacement.replay().correctedIdentity!=b.correctedIdentity,"replacement dependencies");
    pair.patch[0][0]=0;
    reject([&]{pair.withCorrection(file);});
    pair.patch.clear();
    auto original=PreviewRequest::native({0,0,507,380});
    f.read=[](int,int){return Pixel{{.3f,.2f,.1f},1};};
    f.clipped.assign(507*380,ClipMask{true,true,true});
    const auto verified=Evidence::Verified;
    reject([&]{setup.acquireGate(original,f,{verified,verified,verified,ReferenceScale::Native},
                                 15,digest,Rectangle{12,12,482,354});});
}

void dust()
{
    const Geometry g{0,0,2028,1520};
    auto custom=CalibrationRecord::select({ScannerKind::Custom,"",{}});
    NativeReference ref{[](int x,int y) {
        if (x<101 || x>=1927 || y<126 || y>=1394) return Pixel{{0,0,0},1};
        const double dx=x+.5-1014,dy=y+.5-756;
        return Pixel{{.5f*float(1-.5*std::exp(-(dx*dx+dy*dy)/(2*4.2*4.2))),.25f,.125f},1};
    },{},true};
    const auto record=custom.acquireGate(PreviewRequest::native(g),ref,{},1,digest);
    const auto map=custom.withCorrection(record.correction());
    require(map.references[0].support.right==1902 &&
        map.gate()->profile.flat.gainsAt(1014.5,756.5,FlatMode::FullRGB)[0]<1.01,"dust imprint");
}
}
int main() try { geometry(); spatial(); dust(); }
catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
