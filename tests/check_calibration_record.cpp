// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "calibration_record.hpp"
#include <iostream>
#include <limits>

using namespace cineprint;
namespace {
void require(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void reject(F fn) {
    try { fn(); } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("Accepted inconsistent scanner metadata");
}

ReferenceRecord reference(const CalibrationRecord& setup,ReferenceRole role,Geometry g)
{
    ReferenceRecord r;
    r.role=role;
    r.origin=role==ReferenceRole::FilmBase ? ReferenceOrigin::Margin : ReferenceOrigin::Automatic;
    r.raster=g; r.support={1,2,g.width-1,g.height-2};
    r.sourceDigest=contentDigest("synthetic source");
    r.dependency=setup.dependency(role);
    r.time=101.125;
    return r;
}

void corrupt(const std::string& bytes)
{
    const auto offset=CalibrationRecord::header.size()+65;
    const auto body=bytes.substr(offset);
    const auto check=[](const std::string& data) {
        reject([&]{(void)CalibrationRecord::deserialize(data);});
    };
    const auto sign=[](const std::string& payload) {
        return std::string(CalibrationRecord::header)+contentDigest(payload)+"\n"+payload;
    };
    for (std::size_t n=0;n<bytes.size();++n) check(bytes.substr(0,n));
    for (std::size_t n=0;n<body.size();++n) check(sign(body.substr(0,n)));
    for (auto index:{std::size_t(0),std::size_t(1),body.find(managedTechnicalV1),
                     body.find("Current roll"),body.size()-2,body.size()-1}) {
        auto wrong=body;
        wrong.at(index)^=1;
        check(bytes.substr(0,offset)+wrong);
        check(sign(wrong));
    }
    check(sign(body+"x"));
    check(std::string(5*1024*1024+1,'x'));
    check("FILMKORN_DECODER 10\n"+bytes.substr(CalibrationRecord::header.size()));
    reject([&]{(void)DecoderState::deserialize(bytes);});
}
}

int main() try {
    auto film=CalibrationRecord::select({ScannerKind::Filmkorn,"",{}});
    const auto signal=film.signal.reconstruction();
    require(signal.decodedSource==managedTechnicalV1 && signal.scale==.23185391f &&
            signal.blackLevel==BlackLevel::RemovedUpstream && !signal.inverse &&
            film.policy==InversionPolicy::Photographic && film.frame.across==507 &&
            film.frame.down==380 && film.frame.mode.empty(),"Filmkorn identity");
    auto blank=film.serialize();
    require(CalibrationRecord::deserialize(blank).serialize()==blank,"scanner round trip");
    const auto rollKey=film.dependency(ReferenceRole::FilmBase);
    auto gate=reference(film,ReferenceRole::Gate,{0,0,4056,3040});
    gate.quality={Evidence::Verified,Evidence::Verified,Evidence::Verified,ReferenceScale::Native};
    gate.clipping=ClipEvidence::Confirmed;
    film.references={gate,reference(film,ReferenceRole::FilmBase,{0,0,2882,2160}),
                     reference(film,ReferenceRole::White,{0,0,2028,1520})};
    film.references[1].quality.scale=ReferenceScale::Working;
    const auto bytes=film.serialize();
    require(contentDigest(blank)=="fb8defa448010bfba5d43c156bf4ff90020ae4799dda32ba2dd6ed5e39d31136" &&
            contentDigest(bytes)=="f1bf9795637f2be702e76ebf8d933c109b16e70574378f5ea179f45c165c70b3",
            "record layout changed");
    auto copy=CalibrationRecord::deserialize(bytes);
    require(copy.serialize()==bytes && copy.references.size()==3 && copy.references[1].raster.width==2882 &&
            copy.references[1].time==101.125 && copy.references[1].quality.fullPlayback==Evidence::Unknown &&
            copy.references[1].quality.scale==ReferenceScale::Working &&
            copy.references[2].quality.scale==ReferenceScale::Unknown &&
            copy.references[2].quality.original==Evidence::Unknown &&
            copy.references[2].quality.nonDraft==Evidence::Unknown &&
            copy.references[0].quality.scale==ReferenceScale::Native,"quality or reference lattice changed");
    copy.output=PositiveOutput::Linear;
    require(copy.dependency(ReferenceRole::FilmBase)==rollKey,"output changed the measurement key");
    copy.roll="second roll";
    require(copy.dependency(ReferenceRole::Gate)==gate.dependency &&
            copy.dependency(ReferenceRole::FilmBase)!=rollKey,"physical and roll dependencies");
    reject([&]{copy.serialize();});
    corrupt(bytes);
    auto bad=[&](auto edit) {
        auto data=film;
        edit(data);
        reject([&]{data.serialize();});
    };
    bad([](auto& r){r.references.push_back(r.references.front());});
    bad([](auto& r){r.signal.label="other";});
    bad([](auto& r){r.frame.mode="different sensor mode";});
    bad([](auto& r){r.frame.down=379;});
    bad([](auto& r){r.frame.orientation=Evidence::Conflict;});
    bad([](auto& r){r.frame.registration=Evidence::Conflict;});
    bad([](auto& r){r.references[0].clipping=ClipEvidence::Unknown;});
    bad([](auto& r){r.references[1].origin=ReferenceOrigin::ClearFilm;});
    bad([](auto& r){r.references[1].quality.original=Evidence::Conflict;});
    bad([](auto& r){r.references[1].quality.fullPlayback=Evidence::Conflict;});
    bad([](auto& r){r.references[1].quality.nonDraft=Evidence::Conflict;});
    bad([](auto& r){r.references[1].quality.scale=ReferenceScale::Native;});
    bad([](auto& r){r.references[1].quality=r.references[0].quality;});
    bad([](auto& r){r.references[1].sourceDigest.clear();});
    bad([](auto& r){r.references[1].time=std::numeric_limits<double>::infinity();});
    bad([](auto& r){r.references[1].raster={0,0,6001,4000};});
    bad([](auto& r){r.references[1].raster={0,0,3840,2160};});
    bad([](auto& r){r.references[1].support.left=-1;});
    bad([](auto& r){r.references[1].sampler=2;});

    auto custom=CalibrationRecord::select({ScannerKind::Custom,"",{}});
    require(custom.frame.source==FrameSource::Unresolved && custom.policy==InversionPolicy::Strict,
            "custom input inferred geometry or code units");
    custom.policy=InversionPolicy::Photographic;
    reject([&]{custom.serialize();});
    custom.policy=InversionPolicy::Strict;
    custom.references={reference(custom,ReferenceRole::White,{0,0,4056,3040})};
    reject([&]{custom.serialize();});
    custom.frame={FrameSource::UnpaddedReference,3,2};
    custom.references={reference(custom,ReferenceRole::White,{0,0,6000,4000})};
    require(CalibrationRecord::deserialize(custom.serialize()).serialize()==custom.serialize(),"custom frame");
    auto matrix=CalibrationRecord::select({ScannerKind::Custom,"Camera","2 subtract 1 2 3 matrix 1 0 0 0 0.5 0 0 0 1"});
    const auto recipe=CalibrationRecord::deserialize(matrix.serialize()).signal.reconstruction();
    const auto p=ScannerSignalReconstruction(recipe).reconstruct({{2,4,6},1},recipe.decodedSource).pixel();
    require(p.rgb==RGB{2,2,6},"wrong offset, scale or matrix");
    reject([]{CalibrationRecord::select({ScannerKind::Custom,"","1 upstream 0 0 0 identity"});});
    reject([]{CalibrationRecord::select({ScannerKind::Custom,"Camera","1 upstream 0 0 0 matrix 0 0 0 0 0 0 0 0 0"});});
    std::cout<<"Filmkorn setup SHA-256 "<<contentDigest(blank)<<"\nMixed reference SHA-256 "<<contentDigest(bytes)<<"\n";
} catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
