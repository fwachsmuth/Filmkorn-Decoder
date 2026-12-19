// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// The same loaded-bundle fixture runs these windows on CPU and, in a Metal build, on both backends.
void familyRecovery() {
    using namespace cineprint;
    for (int version=0;version<=7;++version) {
        TransitionGrade g(version==2 ? 514 : 96,version==2 ? 512 : 64);
        g.edit("outputTransfer",0);
        auto& p=g.host.parameters;
        auto settings=g.state().settings();
        if (version<=2) settings.picture=cineprint::Rectangle{0,0,g.w,g.h};
        DecoderState start;
        if (version>=3) start=DecoderState::fullCapture(version<=4 ? DecoderState::FullCaptureVersion::V4 :
            version==5 ? DecoderState::FullCaptureVersion::V5 :
            version==6 ? DecoderState::FullCaptureVersion::V6 : DecoderState::FullCaptureVersion::V7);
        start=start.configure(settings);
        if (version==2) {
            auto h=PreviewRequest::native(settings.input->capture);h.verifiedFullQuality=true;
            start=start.measureBase(h,{0,0,g.w,g.h},1,"original",[](int,int){return Pixel{{.5,.5,.5},1};},true);
        }
        auto bytes=start.serialize();
        if (version==3) {
            auto body=bytes.substr(bytes.find('\n',bytes.find('\n')+1)+1);
            body.pop_back();bytes="FILMKORN_DECODER 3\n"+contentDigest(body)+"\n"+body;
        }
        std::vector<RGBA> ordinaryReset;
        for (bool protectedGrade:{false,true}) {
            p.at("decoderRecord").value=version ? encodeFlatState(bytes) : std::string{};
            p.at("recordLocked").value=int(version!=0);
            p.at("publicationUnsafe").value=int(protectedGrade && version<5);
            if (protectedGrade && version>=5) {
                g.reopen();change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
                const auto working=g.picture();const auto intact=g.payload();
                require(working.front()[1]>.26 && working.front()[1]<.27,"protected reset setup positive");
                p.at("flatEnabled").refuseWrite=2;
                p.at("decoderRecord").refuseWrite=1;
                change(g.host,"resetLocks");
                require(g.payload()==intact && p.at("publicationUnsafe").value==Value(1),"failed reset did not protect");
                g.warning();
                if (version==5) p.at("outputTransfer").value=1; // Contradictory host mirror on restoration.
            }
            g.reopen();
            if (protectedGrade) g.warning();
            change(g.host,"resetLocks");
            // V2 is the large-patch variant of the historical matte family. Its
            // wire grammar requires that patch; after clearing it the canonical header is V1.
            const int expected=version<=2 ? 1 : version;
            require(g.state().serialize().find("FILMKORN_DECODER "+std::to_string(expected)+"\n")==0,
                    "reset changed saved processing family");
            require(p.at("publicationUnsafe").value==Value(0) && p.at("negative").value==Value(0) &&
                    p.at("flatEnabled").value==Value(0),"reset left contradictory switches");
            const auto resetWindow=g.picture();
            if (protectedGrade) require(resetWindow==ordinaryReset,"protected reset changed full reset window");
            else ordinaryReset=resetWindow;
            if (version<=2) change(g.host,"showProcessed");
            const auto pixels=g.picture();
            for (const auto& px:pixels) {
                const float v=version>=5 ? .441329f : .5f;
                require(std::abs(px[0]-v)<1.e-6f && px[1]==px[0] && px[2]==px[0] && px[3]==1,
                        "reset changed scanner transfer");
            }
            g.reopen();require(g.picture()==pixels,"reopened reset output");
        }
        if (version>=6) {
            g.measure(32,16);g.edit("negative",1);
            require(g.state().brightnessOrigin()==DecoderState::BrightnessOrigin::Fallback &&
                    g.picture()[0][0]>.26 && g.picture()[0][0]<.27,"roll reset lost first initialization");
        }
    }
    TransitionGrade g;
    g.host.parameters.at("decoderRecord").value=std::string{"invalid"};
    g.reopen();change(g.host,"resetLocks");
    require(g.payload()=="invalid" && g.host.parameters.at("publicationUnsafe").value==Value(1),"unreadable family guessed");
    g.warning();g.reopen();g.warning();
}

void readRecovery() {
    for (bool second:{false,true}) {
        TransitionGrade g;
        g.edit("outputTransfer",int(second));
        change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
        const auto before=g.picture();const auto record=g.payload();auto& p=g.host.parameters;
        p.at("linkedGamma").failRead=second ? 3 : 1;
        if (second) p.at("decoderRecord").refuseWrite=1;
        p.at("negative").value=0;
        (void)notifyChange(g.host,"negative");
        require(!p.at("linkedGamma").failRead && g.payload()==record && p.at("negative").value==Value(1) &&
                p.at("publicationUnsafe").value==Value(0) && g.picture()==before,"getter changed verified positive");
        g.reopen();require(g.picture()==before,"getter changed reopened positive");
        g.edit("negative",0);require(g.picture()!=before,"host did not recover after getter refusal");
    }
    {
        TransitionGrade g;
        g.measure(32,16);g.edit("negative",1);
        auto& p=g.host.parameters;
        // A host restore installs a different valid envelope before a failing
        // edit. Its identity cannot justify reusing the old verified mirrors.
        auto other=g.state().settings();other.output=cineprint::PositiveOutput::Intermediate;
        const auto bytes=cineprint::encodeFlatState(g.state().configure(other).serialize());
        p.at("decoderRecord").value=bytes;
        p.at("negative").value=0;p.at("linkedGamma").failRead=1;
        (void)notifyChange(g.host,"negative");
        require(g.payload()==bytes && p.at("publicationUnsafe").value==Value(1),"unmatched identity not protected");
        g.warning();g.reopen();g.warning();change(g.host,"resetLocks");
        require(g.state().usesConfiguredScanner() && std::abs(g.picture()[0][0]-.441329f)<1.e-6f,
                "protected external record did not recover its transfer");
    }
    {
        TransitionGrade g;
        auto& p=g.host.parameters;
        p.at("decoderRecord").value=std::string{};p.at("recordLocked").value=0;
        g.reopen();
        p.at("recordLocked").value=1;p.at("linkedGamma").failRead=1;
        p.at("negative").value=1;(void)notifyChange(g.host,"negative");
        require(p.at("recordLocked").value==Value(1) && p.at("publicationUnsafe").value==Value(1),
                "entry failure erased evidence of a missing envelope");
        g.warning();g.reopen();g.warning();
    }
    // If even identity reads and protective writes keep failing, only the live
    // instance can enforce protection. A later successful reset restores use.
    TransitionGrade g;
    g.edit("outputTransfer",0);g.measure(32,16);g.edit("negative",1);
    auto& p=g.host.parameters;
    p.at("decoderRecord").failRead=-1;p.at("publicationUnsafe").refuseWrite=-1;
    g.edit("negative",0);g.warning();
    p.at("decoderRecord").failRead=0;p.at("publicationUnsafe").refuseWrite=0;
    require(p.at("publicationUnsafe").value==Value(0),"fixture unexpectedly persisted a refused guard");
    g.warning();change(g.host,"resetLocks");
    require(g.state().usesConfiguredScanner() && std::abs(g.picture()[0][0]-.441329f)<1.e-6f,
            "could not recover after protective writes became available");
}

void spatialGuardRecovery() {
    for (bool flat:{true,false}) for (bool after:{false,true}) for (int nth:{1,2}) {
        TransitionGrade g;
        change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
        g.edit("flatEnabled",int(flat));
        const auto before=g.picture();const auto record=g.payload();auto& p=g.host.parameters;
        require(g.state().reference()->samples.empty(),"spatial failure control retained its source");
        (after ? p.at("publicationUnsafe").failWrite : p.at("publicationUnsafe").refuseWrite)=nth;
        g.edit("flatMode",1);
        require(p.at("publicationUnsafe").value==Value(0) && p.at("flatMode").value==Value(0) &&
                p.at("flatEnabled").value==Value(int(flat)) && g.payload()==record && g.picture()==before,
                "temporary mode rollback stranded the grade");
        g.reopen();require(g.picture()==before,"temporary mode restoration failed after reopen");
        g.edit("flatMode",1);require(g.payload()!=record && p.at("flatMode").value==Value(1),"mode retry failed");
    }
}

void externalDiagnosticRecovery() {
    TransitionGrade g;
    auto store=cineprint::PreviousCorrection::forUser();
    const auto input=*g.state().settings().input;
    if (store.available(input)) store.forget(input);
    g.measure(32,16);g.edit("negative",1);
    g.source.back()[0]=-1;g.warning();syncIfRequested(g.host);
    auto& p=g.host.parameters;
    require(!g.host.persistent.empty() && std::get<std::string>(p.at("status").value).find("failed")!=std::string::npos,
            "primary failure was not displayed");
    p.at("negative").value=0;
    Properties args{{kOfxPropTime,{1.}}, {kOfxImageEffectPropRenderScale,{1.,1.}},
        {kOfxPropChangeReason,{std::string{kOfxChangePluginEdited}}},{kOfxPropType,{std::string{kOfxTypeParameter}}},
        {kOfxPropName,{std::string{"negative"}}}};
    valueWrites.clear();
    require(action(g.host,kOfxActionInstanceChanged,args)==kOfxStatReplyDefault,"external change");
    g.source.back()[0]=.5f;
    require(g.picture()==g.source && valueWrites.empty(),"unexpected external recovery output or setter");
    syncIfRequested(g.host);
    require(g.host.persistent.empty() && p.at("lastError").value==Value(std::string{}) &&
            p.at("status").value==Value(std::string{"Scanner · Linear"}),"obsolete displayed primary failure");
    // A user edit arriving before sync cannot use the old host-restored
    // controls for rollback, even when the envelope itself is identical.
    p.at("negative").value=1;
    require(action(g.host,kOfxActionInstanceChanged,args)==kOfxStatReplyDefault,"second external change");
    p.at("negative").value=0;p.at("linkedGamma").failRead=1;
    (void)notifyChange(g.host,"negative");
    require(p.at("publicationUnsafe").value==Value(1),"reused obsolete host-restored controls");
    g.warning();g.reopen();g.warning();change(g.host,"resetLocks");
    require(g.picture()==g.source,"protected external change failed to recover");
}

void upgradeCacheRecovery() {
    namespace fs=std::filesystem;
    const auto parent=action_cache::current;
    fs::create_directories(parent);
    const auto rejected=parent/"shared-upgrade";
    action_cache::makeShared(rejected);
    const auto originalPermissions=action_cache::permissions(rejected);
    action_cache::selectDirectory(rejected);
    TransitionGrade g;
    change(g.host,"manualFlat");
    const auto bytes=g.state().flat()->bytes;
    auto& p=g.host.parameters;
    const auto detail=std::get<std::string>(p.at("lastError").value);
    require(detail.find(rejected.u8string())!=std::string::npos &&
            detail.find("Project-local")!=std::string::npos && detail.find("FILMKORN_CORRECTION_DIRECTORY")!=std::string::npos,
            "rejected cache lacks actionable recovery location");
    g.measure(32,16);g.edit("negative",1);
    const auto positive=g.picture();g.reopen();
    require(g.state().flat()->bytes==bytes && g.picture()==positive && positive[0][1]>.08 &&
            fs::is_empty(rejected) && action_cache::permissions(rejected)==originalPermissions,
            "rejection changed local calibration or existing permissions");
    const auto fresh=parent/"fresh-private";
    action_cache::selectDirectory(fresh);
    g.reopen();change(g.host,"manualFlat");
    auto store=cineprint::PreviousCorrection::forUser();
    require(store.read(*g.state().settings().input)==g.state().flat()->bytes && g.picture()==positive,
            "fresh capture did not restore optional reuse");
    action_cache::selectDirectory(parent);
}

using SavedControls=std::map<std::string,Value>;

SavedControls effectiveControls(TransitionGrade& g) {
    SavedControls values;
    for (auto key:{"decoderRecord","recordLocked","negative","flatEnabled","flatMode","scannerInput","customInput","scannerPreset",
                   "acquisition","curve","filmResponse","policy","outputTransfer","referenceView","viewerRectangle",
                   "rollStops","exposure","brightness","linkedGamma","nativeWidth","nativeHeight"})
        values[key]=g.host.parameters.at(key).value;
    return values;
}

void transactionMatrix() {
    // Record a successful call sequence first. Select read ordinals from the
    // actual sequence so changes to harmless formatting/inspector reads do not
    // move the readback fault to the wrong side of publication.
    const std::vector<std::string> ops{"resetLocks","flatEnabled","negative","scannerPreset","policy","flatMode",
        "manualFlat","usePrevious","measureBase","first enable","recalculateBrightness"};
    for (const auto& op:ops) {
        TransitionGrade g(160,32);
        auto& p=g.host.parameters;
        g.edit("outputTransfer",0);
        for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x)
            g.source[y*g.w+x]={.4f+.15f*x/g.w,.6f-.15f*x/g.w,.5f,1};
        if (op!="manualFlat" && op!="scannerPreset" && op!="policy") change(g.host,"manualFlat");
        if (op=="usePrevious") change(g.host,"resetLocks");
        std::fill(g.source.begin(),g.source.end(),RGBA{.5f,.5f,.5f,1});
        if (op=="scannerPreset") {
            p.at("scannerInput").value=0;p.at("scannerPreset").value=0;
            savedV7(g.host);
            g.reopen();
        } else if (op!="manualFlat" && op!="policy") {
            g.measure(32,16);
            change(g.host,"usePicture");
            if (op!="first enable") g.edit("negative",1);
        }
        // Establish reference and target from different signals; scanner RGB,
        // spatially corrected RGB and the positive have distinct full windows.
        for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x) {
            const float v=x<g.w/2 ? .35f : .0125f;
            g.source[y*g.w+x]={v,1.1f*v,.9f*v,1};
        }
        auto run=[&](bool injected=false) {
            const auto key=op=="first enable" ? "negative" : op;
            if (op=="negative" || op=="flatEnabled" || op=="policy") p.at(key).value=0;
            else if (op=="first enable" || op=="flatMode") p.at(key).value=1;
            else if (op=="scannerPreset") p.at(key).value=3;
            const auto status=notifyChange(g.host,key.c_str());
            if (!injected) require(status==kOfxStatReplyDefault,"successful reference action");
        };
        SavedControls initial;
        for (const auto& [key,parameter]:p) initial[key]=parameter.value;
        const auto old=effectiveControls(g);
        const auto oldPixels=g.picture();
        const auto previousBase=op=="first enable" ? g.state().base()->value.rgb : cineprint::RGB{};
        AccessTrace trace;
        traceAccess=&trace;run();traceAccess=nullptr;
        const auto committed=effectiveControls(g);
        const auto newPixels=g.picture();
        change(g.host,"resetLocks");
        const auto resetPixels=g.picture();
        if (committed==old) throw std::runtime_error(op+" missing successful control: "+std::get<std::string>(p.at("lastError").value));
        if (op=="negative" || op=="first enable" || op=="resetLocks" || op=="scannerPreset")
            require(oldPixels!=newPixels,"degenerate processing switch");
        auto reset=[&] {
            for (const auto& [key,value]:initial) p.at(key).value=value;
            g.reopen();
            require(effectiveControls(g)==old && g.picture()==oldPixels,"could not recreate matrix control");
        };
        // Include entry and proposed reads, both possible setter failures, and
        // readback of the record after each distinct publication (intent/final).
        struct Fault { const char* key;int kind,nth; };
        std::vector<Fault> faults{{"linkedGamma",0,1}};
        auto accesses=[&](const char* key,bool write) {
            return std::count(trace.begin(),trace.end(),std::make_pair(&p.at(key),write));
        };
        if (accesses("linkedGamma",false)>=2) faults.push_back({"linkedGamma",0,2});
        int reads=0,writes=0;
        bool awaitingReadback=false;
        for (auto [param,write]:trace) if (param==&p.at("decoderRecord")) {
            if (write) {
                ++writes;
                faults.push_back({"decoderRecord",1,writes});
                faults.push_back({"decoderRecord",2,writes});
                awaitingReadback=true;
            } else {
                ++reads;
                if (awaitingReadback) {
                    faults.push_back({"decoderRecord",0,reads});
                    awaitingReadback=false;
                }
            }
        }
        for (auto key:{"recordLocked","flatEnabled","negative","flatMode","scannerInput","policy","rollStops","brightness"}) {
            if (accesses(key,true)) {
                faults.push_back({key,1,1});
                faults.push_back({key,2,1});
            }
        }
        require(writes>0,"matrix operation did not publish");
        std::cout<<op<<" targeted boundaries: "<<faults.size()<<"\n";
        for (const auto& fault:faults) {
            reset();
            auto& target=p.at(fault.key);
            auto& count=fault.kind==0 ? target.failRead : fault.kind==1 ? target.refuseWrite : target.failWrite;
            count=fault.nth;
            run(true);
            if (count) throw std::runtime_error(op+" did not exercise chosen boundary");
            const auto immediatePixels=g.picture();
            // A committed brightness acquisition can defer its inspector mirrors.
            // Keep the original immediate-control oracle at all other boundaries.
            const bool brightnessAcquisition=op=="first enable" || op=="recalculateBrightness";
            if (brightnessAcquisition && std::string(fault.key)=="rollStops" &&
                g.payload()==std::get<std::string>(committed.at("decoderRecord"))) {
                const auto immediate=effectiveControls(g);
                for (const auto& [key,value]:committed)
                    if (key!="rollStops" && key!="brightness" && key!="exposure")
                        require(immediate.at(key)==value,"mixed authoritative controls before inspector sync");
                syncIfRequested(g.host);
            }
            const auto outcome=effectiveControls(g);
            const bool blocked=p.at("publicationUnsafe").value==Value(1);
            const bool pending=op=="first enable" && g.state().settings().negative &&
                g.state().brightnessOrigin()==cineprint::DecoderState::BrightnessOrigin::Pending;
            if (blocked || pending) {
                if (pending) require(p.at("negative").value==Value(1) && p.at("recordLocked").value==Value(1) &&
                    g.state().base()->value.rgb==previousBase,"pending intent lost its measured base");
                g.warning();g.reopen();g.warning();
                if (blocked) change(g.host,"resetLocks"); else change(g.host,"negative");
                require(p.at("publicationUnsafe").value==Value(0) && g.picture()==(blocked ? resetPixels : newPixels),"protected matrix retry");
                continue;
            }
            if (outcome!=old && outcome!=committed)
                throw std::runtime_error(op+" inconsistent controls after "+fault.key+" fault "+std::to_string(fault.kind));
            const auto& expected=outcome==old ? oldPixels : newPixels;
            require(immediatePixels==expected && g.picture()==expected,"matrix full window disagrees with effective controls");
            g.reopen();require(effectiveControls(g)==outcome && g.picture()==expected,"matrix reopen changed output");
            if (outcome==old) {run();require(effectiveControls(g)==committed && g.picture()==newPixels,"matrix retry mismatch");}
        }
    }
}
