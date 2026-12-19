// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// These controls distinguish the positive, flat-only and scanner-only windows.
void measuredIntermediate(TransitionGrade& g) {
    g.edit("outputTransfer",0);
    for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x)
        g.source[y*g.w+x]={.35f+.24f*x/g.w,.62f-.18f*x/g.w,.4f+.16f*y/g.h,1};
    change(g.host,"manualFlat");
    std::fill(g.source.begin(),g.source.end(),RGBA{.5f,.5f,.5f,1});
    g.measure(96,64);
    g.edit("negative",1);
}

void committedReset() {
    TransitionGrade control;
    measuredIntermediate(control);
    const auto positive=control.picture();
    change(control.host,"resetLocks");
    const auto reset=control.picture();
    const auto record=control.payload();
    require(std::abs(positive.front()[1]-.280106f)<1.e-6f &&
            std::abs(reset.front()[1]-.441329f)<1.e-6f,"protected reset control signals");
    for (int fault=0;fault<3;++fault) {
        TransitionGrade g;
        measuredIntermediate(g);
        auto& p=g.host.parameters;
        require(g.picture()==positive,"protected reset starting window");
        const auto prior=g.payload();
        p.at("negative").refuseWrite=2;
        p.at("decoderRecord").refuseWrite=1;
        change(g.host,"resetLocks");
        require(g.payload()==prior && g.state().settings().negative && p.at("negative").value==Value(0) &&
                p.at("flatEnabled").value==Value(1) && p.at("publicationUnsafe").value==Value(1),"protected reset starting state");
        g.warning();g.reopen();g.warning();
        if (fault) p.at("exposure").value=12.; // Stale inspector alias, independent of V6 delivery.
        auto& refusal=fault==0 ? p.at("status").failRead :
                      fault==1 ? p.at("exposure").refuseWrite : p.at("exposure").failWrite;
        refusal=1;
        change(g.host,"resetLocks");
        const auto live=g.picture();
        require(!refusal && live==reset && g.payload()==record && p.at("recordLocked").value==Value(1) &&
                p.at("negative").value==Value(0) && p.at("flatEnabled").value==Value(0) &&
                p.at("publicationUnsafe").value==Value(0),"late inspector failure revoked verified reset");
        require(g.host.paramProps[kOfxPropParamSetNeedsSyncing]==std::vector<Value>{1},"missing deferred reset refresh");
        syncIfRequested(g.host);
        require(p.at("exposure").value==p.at("rollStops").value && g.picture()==reset,"reset mirror synchronization");
        g.reopen();require(g.payload()==record && g.picture()==reset,"recreated committed reset");
    }
}

void supersededMeasurement() {
    for (int schedule=0;schedule<3;++schedule) {
        TransitionGrade g;
        measuredIntermediate(g);
        const auto old=g.payload();
        const auto positive=g.picture();
        g.measure(32,16);g.edit("negative",0);
        const auto replacement=g.payload();
        const auto flat=g.picture();
        require(g.state().reference()->samples.size()==512 && flat!=positive &&
                std::abs(flat.front()[1]-.425438f)<1.e-6f,"replacement control");
        g.measure(96,64);g.edit("negative",1);
        require(g.payload()==old && g.state().reference()->samples.empty(),"large starting reference");
        auto& p=g.host.parameters;
        const auto notifyReplacement=[&] {
            for (auto key:{"decoderRecord","negative"}) {
                Properties args{{kOfxPropTime,{1.}},{kOfxImageEffectPropRenderScale,{1.,1.}},
                    {kOfxPropChangeReason,{std::string{kOfxChangePluginEdited}}},{kOfxPropType,{std::string{kOfxTypeParameter}}},
                    {kOfxPropName,{std::string(key)}}};
                require(action(g.host,kOfxActionInstanceChanged,args)==kOfxStatReplyDefault,"restore notification");
            }
        };
        bool nestedSync=false;
        g.host.source.nextFetch=[&] {
            p.at("decoderRecord").value=replacement;
            if (schedule!=2) p.at("negative").value=0;
            if (schedule==1) {
                g.host.paramProps[kOfxPropParamSetNeedsSyncing]={0};
                notifyReplacement();
                nestedSync=g.host.paramProps[kOfxPropParamSetNeedsSyncing]==std::vector<Value>{1};
            }
            // Even a failed Source read cannot give an old action ownership back.
            if (schedule==2) g.host.source.available=false;
        };
        change(g.host,"measureBase");
        g.host.source.available=true;
        require(!g.host.source.nextFetch && (schedule!=1 || nestedSync),"missing fetch or nested notification");
        for (int instance=0;instance<2;++instance) {
            if (instance) {
                if (schedule==0) { notifyReplacement();syncIfRequested(g.host); }
                g.reopen();
            }
            const auto pixels=g.picture();
            require(g.payload()==replacement && g.state().reference()->samples.size()==512 &&
                    p.at("recordLocked").value==Value(1) && p.at("flatEnabled").value==Value(1) &&
                    p.at("negative").value==Value(int(schedule==2)) &&
                    p.at("publicationUnsafe").value==Value(int(schedule==2)),"obsolete acquisition changed external state");
            if (schedule==2) g.warning();
            else require(pixels==flat,"obsolete acquisition changed external window");
        }
    }
}

void notifyHostRestore(TransitionGrade& g,const char* key) {
    Properties args{{kOfxPropTime,{1.}},{kOfxImageEffectPropRenderScale,{1.,1.}},
        {kOfxPropChangeReason,{std::string{kOfxChangePluginEdited}}},{kOfxPropType,{std::string{kOfxTypeParameter}}},
        {kOfxPropName,{std::string(key)}}};
    require(action(g.host,kOfxActionInstanceChanged,args)==kOfxStatReplyDefault,"restore notification");
}

void changeBracket(TransitionGrade& g,bool begin,bool user=true) {
    Properties args{{kOfxPropChangeReason,{std::string(user ? kOfxChangeUserEdited : kOfxChangePluginEdited)}}};
    const auto status=action(g.host,begin ? kOfxActionBeginInstanceChanged : kOfxActionEndInstanceChanged,args);
    require(status==kOfxStatReplyDefault || status==kOfxStatOK,"group boundary");
}

// A host setter can precede both its callback and the replacement record.
void switchFirstMeasurement(bool flatSwitch,bool restoreGrade,bool incomingClear=false,bool user=false,bool grouped=true) {
    TransitionGrade g;
    measuredIntermediate(g);
    auto& p=g.host.parameters;
    const char* key=flatSwitch ? "flatEnabled" : "negative";
    const auto old=g.payload();
    const auto positive=g.picture();
    if (restoreGrade) g.measure(32,16);
    g.edit(key,0);
    const auto expectedRecord=g.payload();
    const auto expectedWindow=g.picture();
    require(expectedWindow!=positive,"switch-first control is degenerate");
    g.measure(32,16);
    const auto retryWindow=g.picture();
    const auto retryRecord=g.payload();
    g.measure(96,64);
    g.edit(key,1);
    require(g.payload()==old && g.picture()==positive,"switch-first starting control");

    g.host.source.nextFetch=[&] { p.at(key).value=0; };
    change(g.host,"measureBase");
    const bool switchSurvived=p.at(key).value==Value(0);
    const bool baseSurvived=g.payload()==old;
    require(p.at("publicationUnsafe").value==Value(1),"split edit lost delivery protection");
    g.warning();
    notifyHostRestore(g,"linkedGamma");
    syncIfRequested(g.host);
    g.warning();
    notifyHostRestore(g,"publicationUnsafe"); // Deferred acknowledgment of our protective write.
    if (grouped) changeBracket(g,true,user);
    if (restoreGrade) {
        p.at("decoderRecord").value=expectedRecord;
        if (incomingClear) p.at("publicationUnsafe").value=0;
        if (grouped) changeBracket(g,true,user);
        if (user) { change(g.host,key); change(g.host,"decoderRecord"); }
        else { notifyHostRestore(g,"decoderRecord"); notifyHostRestore(g,key); }
        if (grouped) {
            changeBracket(g,false,user);
            action(g.host,kOfxActionSyncPrivateData);
            g.warning();
        }
    } else change(g.host,key);
    if (grouped) changeBracket(g,false,user);
    if (restoreGrade && !incomingClear) {
        notifyHostRestore(g,"publicationUnsafe");
        action(g.host,kOfxActionSyncPrivateData);
        g.warning();
        const int fetches=g.host.source.fetched;
        changeBracket(g,true);
        change(g.host,"resumeDelivery");
        require(p.at("publicationUnsafe").value==Value(1),"released inside an open action group");
        changeBracket(g,false);
        require(g.payload()==expectedRecord && g.host.source.fetched==fetches,"resume changed calibration or fetched Source");
    }
    syncIfRequested(g.host);
    const auto running=g.picture();
    const auto coherent=[&] {
        return g.payload()==expectedRecord && g.state().reference()->samples.size()==(restoreGrade ? 512u : 0u) &&
            p.at("negative").value==Value(int(flatSwitch)) && p.at("flatEnabled").value==Value(int(!flatSwitch)) &&
            p.at("recordLocked").value==Value(1) && p.at("publicationUnsafe").value==Value(0);
    };
    const bool runningState=coherent();
    g.reopen();
    const auto reopened=g.picture();
    require(switchSurvived && baseSurvived && runningState && coherent() && running==expectedWindow && reopened==expectedWindow,
            "older measurement overrode a switch-first edit");
    g.measure(32,16);
    require(g.state().reference()->samples.size()==512 && p.at(key).value==Value(0) &&
            p.at("publicationUnsafe").value==Value(0),"new measurement did not recover");
    require(g.payload()==retryRecord && g.picture()==retryWindow,"new measurement disagrees with control");
    g.reopen();
    require(g.payload()==retryRecord && g.picture()==retryWindow,"new measurement changed on recreation");
}

// A failed publication and an interrupted restore can persist the same guard bit.
void guardOwnership() {
    for (bool recreate:{false,true}) {
        TransitionGrade g;
        measuredIntermediate(g);
        auto& p=g.host.parameters;
        g.measure(32,16);g.edit("negative",0);
        const auto replacement=g.payload();
        g.measure(96,64);g.edit("negative",1);
        g.host.source.nextFetch=[&] { p.at("negative").value=0; };
        change(g.host,"measureBase");
        g.warning();
        if (recreate) g.reopen(); // The local evidence for finishing the split is gone.
        else {
            p.at("decoderRecord").refuseWrite=1;
            change(g.host,"negative"); // A genuine failed guarded publication.
            require(!p.at("decoderRecord").refuseWrite,"did not exercise failed publication");
        }
        p.at("decoderRecord").value=replacement; // Now even the envelope and switches agree.
        notifyHostRestore(g,"linkedGamma");
        notifyHostRestore(g,"decoderRecord");
        notifyHostRestore(g,"negative");
        syncIfRequested(g.host);
        require(g.payload()==replacement && p.at("publicationUnsafe").value==Value(1),"cleared an unowned guard");
        g.warning();g.reopen();g.warning();
        change(g.host,"resetLocks");
        require(p.at("publicationUnsafe").value==Value(0) && !g.state().flat(),"explicit verified reset failed");
        for (const auto& pixel:g.picture())
            require(std::abs(pixel[1]-.441329f)<1.e-6f && pixel[0]==pixel[1] && pixel[2]==pixel[1] && pixel[3]==1,
                    "guard recovery did not deliver the scanner window");
    }
}

void idleGradeRestore(bool flatSwitch,bool user) {
    TransitionGrade g;
    measuredIntermediate(g);
    auto& p=g.host.parameters;
    const char* key=flatSwitch ? "flatEnabled" : "negative";
    const auto positive=g.payload();
    const auto positivePixels=g.picture();
    g.measure(32,16);
    g.edit(key,0);
    const auto other=g.payload();
    const auto otherPixels=g.picture();
    for (bool on:{true,false}) {
        const auto& record=on ? positive : other;
        p.at(key).value=int(on);
        p.at("decoderRecord").value=record;
        const int fetches=g.host.source.fetched;
        changeBracket(g,true,user);
        if (user) { change(g.host,key); change(g.host,"decoderRecord"); }
        else { notifyHostRestore(g,"decoderRecord"); notifyHostRestore(g,key); }
        changeBracket(g,false,user);
        action(g.host,kOfxActionSyncPrivateData);
        require(g.payload()==record && g.host.source.fetched==fetches &&
                g.picture()==(on ? positivePixels : otherPixels),"idle restoration changed record or delivery");
    }
}

void validatedResume() {
    TransitionGrade g;
    measuredIntermediate(g);
    auto& p=g.host.parameters;
    const auto record=g.payload();
    const auto pixels=g.picture();
    p.at("publicationUnsafe").value=1;
    g.reopen();
    const auto refuses=[&](const char* key,Value invalid) {
        const auto good=p.at(key).value;
        p.at(key).value=invalid;
        const int fetches=g.host.source.fetched;
        change(g.host,"resumeDelivery");
        require(p.at(key).value==invalid && p.at("publicationUnsafe").value==Value(1) &&
                g.host.source.fetched==fetches,"validation accepted or modified an invalid proposal");
        g.warning();
        p.at(key).value=good;
    };
    refuses("decoderRecord",std::string{"corrupt"});
    refuses("recordLocked",0);
    refuses("negative",0);
    // A restore carrying a button notification cannot confer operator consent.
    notifyHostRestore(g,"resumeDelivery");
    changeBracket(g,true);
    change(g.host,"resumeDelivery");change(g.host,"decoderRecord");
    changeBracket(g,false);
    g.warning();
    p.at("publicationUnsafe").refuseWrite=-1;
    change(g.host,"resumeDelivery");
    g.warning();
    p.at("publicationUnsafe").refuseWrite=0;
    p.at("publicationUnsafe").failWrite=1; // Guard readback proves the reported failure applied.
    const int fetches=g.host.source.fetched;
    AccessTrace accesses;
    traceAccess=&accesses;
    change(g.host,"resumeDelivery");
    change(g.host,"resumeDelivery");
    traceAccess=nullptr;
    for (const auto& [slot,write]:accesses)
        require(!write || (slot!=&p.at("decoderRecord") && slot!=&p.at("recordLocked") && slot!=&p.at("flatEnabled") &&
                slot!=&p.at("negative") && slot!=&p.at("outputTransfer") && slot!=&p.at("referenceView")),
                "validation rewrote the grade");
    require(g.host.source.fetched==fetches && g.payload()==record && p.at("publicationUnsafe").value==Value(0) &&
            g.picture()==pixels,"explicit validation failed to recover the complete positive");
    g.reopen();
    require(g.payload()==record && g.picture()==pixels,"validated delivery did not survive reopening");

    TransitionGrade pending;
    pending.host.source.available=false;
    pending.edit("negative",1);
    require(pending.state().brightnessOrigin()==cineprint::DecoderState::BrightnessOrigin::Pending,
            "missing pending first-enable control");
    const auto intent=pending.payload();
    pending.host.parameters.at("publicationUnsafe").value=1;
    pending.reopen();
    const int pendingFetches=pending.host.source.fetched;
    change(pending.host,"resumeDelivery");
    require(pending.host.parameters.at("publicationUnsafe").value==Value(1) && pending.payload()==intent &&
            pending.host.source.fetched==pendingFetches,"resume accepted or retried pending Negative");
}

void committedBrightness() {
    auto prepare=[](TransitionGrade& g) {
        g.measure(32,16);
        change(g.host,"usePicture");
        for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x) {
            const float v=x<g.w/2 ? .4f : .03f;
            g.source[y*g.w+x]={v,v,v,1};
        }
    };
    TransitionGrade control;
    prepare(control);control.edit("negative",1);
    require(control.state().brightnessOrigin()==cineprint::DecoderState::BrightnessOrigin::RepresentativeFrame,
            "representative anchor control");
    const auto positive=control.picture();
    const auto record=control.payload();
    const auto ready=control.host.parameters.at("status").value;
    for (bool after:{false,true}) {
        TransitionGrade g;
        prepare(g);
        auto& p=g.host.parameters;
        auto& fault=after ? p.at("rollStops").failWrite : p.at("rollStops").refuseWrite;
        fault=1;
        g.edit("negative",1);
        require(!fault && g.payload()==record && g.picture()==positive && p.at("publicationUnsafe").value==Value(0),
                "mirror fault changed initialized positive");
        require(std::get<std::string>(p.at("status").value).find("saved")!=std::string::npos &&
                std::get<std::string>(p.at("lastError").value).find("Inspector")!=std::string::npos,
                "initialized anchor presented as a failed acquisition");
        const int fetches=g.host.source.fetched;
        syncIfRequested(g.host);
        require(p.at("status").value==ready && p.at("rollStops").value==control.host.parameters.at("rollStops").value &&
                g.host.source.fetched==fetches,"brightness synchronization did not restore readiness");
        g.reopen();require(g.payload()==record && g.picture()==positive,"recreated committed brightness");
    }
}
