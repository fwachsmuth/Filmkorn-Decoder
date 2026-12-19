// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// Included by the OFX action fixture so these cases exercise the loaded bundle.
#ifdef FILMKORN_ACTION_METAL
void metalActionPixels(const void*,void*,size_t,const std::function<void(void*,void*,void*)>&);
#endif
struct TransitionGrade {
    Instance host{false};
    int w,h;
    std::vector<RGBA> source,output;
    explicit TransitionGrade(int width=96,int height=64,bool historical=false)
        : w(width),h(height),source(w*h),output(w*h) {
        populate(host);populateDecoder(host);
        auto& p=host.parameters;
        p.at("scannerInput").value=historical ? 2 : 0;
        p.at("nativeWidth").value=p.at("flatRight").value=p.at("pictureRight").value=w;
        p.at("nativeHeight").value=p.at("flatBottom").value=p.at("pictureBottom").value=h;
        host.props[kOfxImageEffectPropProjectSize]={double(w),double(h)};
        host.source.canonical={0,0,double(w),double(h)};
        for (auto* image:{&host.source,&host.output}) {
            image->props[kOfxImagePropData]={static_cast<void*>((image==&host.source ? source : output).data())};
            image->props[kOfxImagePropBounds]=image->props[kOfxImagePropRegionOfDefinition]={0,0,w,h};
            image->props[kOfxImagePropRowBytes]={w*16};
        }
        if (!historical) savedV7(host);
        require(action(host,kOfxActionCreateInstance)==kOfxStatOK,"transition fixture create");
        if (!historical) {
            edit("scannerPreset",3); edit("policy",1);
        }
        edit("outputTransfer",1);
        std::fill(source.begin(),source.end(),RGBA{.5f,.5f,.5f,1});
    }
    ~TransitionGrade() { action(host,kOfxActionDestroyInstance); }
    void reopen() {
        require(action(host,kOfxActionDestroyInstance)==kOfxStatOK,"transition fixture close");
        require(action(host,kOfxActionCreateInstance)==kOfxStatOK,"transition fixture reopen");
    }
    void edit(const char* key,Value v) { host.parameters.at(key).value=std::move(v); change(host,key); }
    std::string payload() {return std::get<std::string>(host.parameters.at("decoderRecord").value);}
    cineprint::DecoderState state() {return cineprint::DecoderState::deserialize(cineprint::decodeFlatState(payload()));}
    std::vector<RGBA> picture(bool checkSign=false) {
        std::fill(output.begin(),output.end(),RGBA{-123,-123,-123,-123});
        require(render(host,{0,0,w,h})==kOfxStatOK,"full-window render");
#ifdef FILMKORN_ACTION_METAL
        std::vector<RGBA> gpu(output.size());
        metalActionPixels(source.data(),gpu.data(),gpu.size()*sizeof(RGBA),[&](void* in,void* out,void* queue){
            host.source.props[kOfxImagePropData]={in};host.output.props[kOfxImagePropData]={out};
            const auto result=render(host,{0,0,w,h},{1,1},queue);
            host.source.props[kOfxImagePropData]={static_cast<void*>(source.data())};
            host.output.props[kOfxImagePropData]={static_cast<void*>(output.data())};
            require(result==kOfxStatOK,"Metal OFX window");
        });
        for (size_t i=0;i<gpu.size();++i) {
            require(!std::memcmp(&gpu[i][3],&output[i][3],sizeof(float)),"Metal transition alpha");
            for (int c=0;c<3;++c) {
                const auto ref=output[i][c], got=gpu[i][c];
                require(std::abs(got-ref)<=1.e-6+1.e-5*std::abs(ref),"Metal transition pixels");
                if (checkSign)
                    require(ref==0 ? got==0 : got!=0 && std::signbit(got)==std::signbit(ref),"Metal transition sign");
            }
        }
#else
        (void)checkSign;
#endif
        return output;
    }
    void warning() {
        picture();
        for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
            const float m=((x+y)*12/w)%2 ? 0.f : 1.f;
            require(output[y*w+x]==RGBA{m,0,m,1},"ordinary pixels delivered after explicit failure");
        }
    }
    void measure(int right,int bottom) {
        host.parameters.at("baseRight").value=right; host.parameters.at("baseBottom").value=bottom;
        change(host,"measureBase");
    }
};

void freshSize(TransitionGrade& g) {
    auto& p=g.host.parameters;
    for (auto key:{"scannerPreset","scannerInput","policy","nativeWidth","nativeHeight","recordLocked",
                   "customInput","outputTransfer"}) p.at(key).value=0;
    p.at("acquisition").value=2;
    p.at("setup").value=std::string{};
    savedV7(g.host);
    g.reopen();
}

void sizeTransitions() {
    TransitionGrade g(97,65);
    auto& host=g.host;
    auto& p=host.parameters;
    freshSize(g);
    const auto unconfigured=g.payload();
    const auto visible=[&](const char* key) {return p.at(key).properties.at(kOfxParamPropSecret).at(0)==Value(0);};
    const auto label=[&]{return std::get<std::string>(p.at("scanSize").value);};
    require(g.picture()==g.source && g.payload()==unconfigured,"render configured fresh roll");
    change(host,"detectFilmkorn");
    require(visible("confirmSize") && g.payload()==unconfigured,"premature scanner selection");
    change(host,"confirmSize");
    require(g.payload()==unconfigured && p.at("scannerInput").value==Value(0),"unsupported managed source");
    g.edit("scannerPreset",3);
    const auto draft=g.payload();
    require(visible("detectCustom") && !g.state().settings().input,"expected a custom draft");
    change(host,"detectCustom");
    require(label().find("97 × 65")!=std::string::npos && visible("confirmSize") && g.payload()==draft,"size proposal");
    change(host,"cancelSize");
    require(!visible("confirmSize") && g.payload()==draft,"cancelled size committed");
    for (auto field:{"kOfxImageClipPropThumbnail",kOfxImagePropBounds,kOfxImageEffectPropRenderScale,
                     kOfxImageEffectPropRenderQualityDraft,kOfxImagePropRowBytes,kOfxImagePropField,
                     kOfxImagePropPixelAspectRatio,kOfxImageClipPropConnected}) {
        change(host,"detectCustom");
        require(visible("confirmSize"),"no retry after rejected size");
        auto old=host.source.props;
        auto& value=host.source.props[field];
        if (field==std::string(kOfxImagePropBounds)) value={0,0,96,65};
        else if (field==std::string(kOfxImageEffectPropRenderScale)) value={.5,.5};
        else if (field==std::string(kOfxImagePropField)) value={std::string(kOfxImageFieldLower)};
        else if (field==std::string(kOfxImagePropPixelAspectRatio)) value={2.};
        else value={int(field!=std::string(kOfxImageClipPropConnected))};
        change(host,"confirmSize");
        host.source.props=old;
        require(g.payload()==draft && !visible("confirmSize"),"invalid source committed");
    }
    change(host,"detectCustom");
    host.props[kOfxImageEffectPropProjectPixelAspectRatio]={1.5};
    change(host,"confirmSize");
    host.props[kOfxImageEffectPropProjectPixelAspectRatio]={1.};
    require(g.payload()==draft && !visible("confirmSize"),"project PAR changed during size check");
    change(host,"detectCustom");
    host.source.nextFetch=[&]{change(host,"cancelSize");};
    change(host,"confirmSize");
    syncIfRequested(host);
    require(g.payload()==draft && !visible("confirmSize") && p.at("publicationUnsafe").value==Value(0),
            "nested cancellation lost");
    change(host,"detectCustom");
    require(visible("confirmSize"),"nested cancellation blocked retry");
    host.source.canonical.x2=96;
    host.source.props[kOfxImagePropBounds]=host.source.props[kOfxImagePropRegionOfDefinition]={0,0,96,65};
    host.props[kOfxImageEffectPropProjectSize]={96.,65.};
    change(host,"confirmSize");
    require(g.payload()==draft && !visible("confirmSize"),"replacement source silently accepted");
    host.source.canonical.x2=97;
    host.source.props[kOfxImagePropBounds]=host.source.props[kOfxImagePropRegionOfDefinition]={0,0,97,65};
    host.props[kOfxImageEffectPropProjectSize]={97.,65.};
    for (auto field:{"nativeWidth","nativeHeight","decoderRecord"}) {
        change(host,"detectCustom");
        p.at(field).refuseWrite=1;
        change(host,"confirmSize");
        require(g.payload()==draft && p.at("publicationUnsafe").value==Value(0) &&
                p.at("nativeWidth").value==Value(0) && p.at("nativeHeight").value==Value(0),"partial size retained");
    }
    change(host,"detectCustom");
    host.cancel=true;
    change(host,"confirmSize");
    host.cancel=false;
    require(g.payload()==draft,"abort changed size");
    change(host,"detectCustom");
    g.reopen();
    require(!visible("confirmSize") && g.payload()==draft,"persisted size candidate");
    change(host,"detectCustom");
    change(host,"confirmSize");
    const auto size=g.payload();
    g.edit("scanSize",std::string{"Saved 4056 × 3040"});
    require(g.state().settings().input->capture==cineprint::Geometry{0,0,97,65} &&
            g.state().settings().input->acquisition==cineprint::Acquisition::Other &&
            label().find("Saved 97 × 65")!=std::string::npos,"confirmed native dimensions");
    g.reopen();
    const auto scanned=g.picture();
    require(g.payload()==size && scanned!=g.source,"saved automatic scanner");
    g.edit("policy",1);
    g.measure(20,20);
    const auto locked=g.payload();
    host.props[kOfxImageEffectPropProjectSize]={96.,65.};
    g.warning();
    change(host,"detectCustom");
    require(!visible("confirmSize") && g.payload()==locked,"timeline change rewrote size");
    host.props[kOfxImageEffectPropProjectSize]={97.,65.};
    change(host,"detectCustom");
    change(host,"confirmSize");
    require(g.payload()==locked && g.picture()==scanned,"repeat check reset locks");

    TransitionGrade managed(2028,1520);
    freshSize(managed);
    change(managed.host,"detectFilmkorn");
    require(managed.payload()==unconfigured,"managed draft persisted");
    change(managed.host,"confirmSize");
    const auto input=managed.state().settings().input;
    require(input && input->acquisition==cineprint::Acquisition::Filmkorn2K12 &&
            input->reconstruction.decodedSource==cineprint::managedTechnicalV1 &&
            managed.host.parameters.at("scannerPreset").value==Value(2),"managed confirmation");
}

// Optional full-size workload. Requires space for multiple 384 MB host and device buffers.
void capacityActions() {
    TransitionGrade g(6000,4000);
    freshSize(g);
    g.edit("scannerPreset",3);
    change(g.host,"detectCustom");
    change(g.host,"confirmSize");
    require(g.state().settings().input->capture==cineprint::Geometry{0,0,g.w,g.h},"24 MP acquisition");
    g.edit("policy",1);
    g.edit("outputTransfer",1);
    change(g.host,"manualFlat");
    require(g.state().flat()!=nullptr,"24 MP gate");
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.2f,.15f,1});
    change(g.host,"analyzeClear");
    require(g.state().reference() && g.state().reference()->samples.size()>4096,"24 MP extended patch");
    g.edit("negative",1);
    require(g.state().settings().negative && !g.state().pendingRollSetup(),"24 MP negative setup");
    const auto saved=g.payload();
    g.reopen();
    const auto p=g.picture().back();
    require(g.payload()==saved && p[0]>.08 && p[0]<.09 && p[3]==1,"24 MP reopened pixels");
    g.source.back()[0]=std::numeric_limits<float>::quiet_NaN();
    g.warning();
    require(g.payload()==saved,"24 MP failure mutated calibration");
    g.source.back()[0]=.25f;
    g.edit("filmPolarity",1);
    g.source.back()={-.25f,1.5f,.5f,.625f};
    require(g.picture().back()==g.source.back(),"24 MP reversal or alpha");
}

void resetTransitions() {
    TransitionGrade g;
    change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
    const auto saved=g.payload();
    const auto positive=g.picture();
    require(positive!=g.source && positive[0][1]>.08 && positive[0][1]<.09,"reset control positive");
    auto& p=g.host.parameters;
    for (auto field:{"flatEnabled","negative","recordLocked","decoderRecord","publicationUnsafe"})
        p.at(field).notify=[&,field]{change(g.host,field);};
    for (auto field:{"flatEnabled","negative","recordLocked","decoderRecord","publicationUnsafe"}) for (bool after:{false,true}) {
        (after ? p.at(field).failWrite : p.at(field).refuseWrite)=1;
        change(g.host,"resetLocks");
        require(g.payload()==saved && p.at("negative").value==Value(1) && p.at("flatEnabled").value==Value(1) &&
                p.at("recordLocked").value==Value(1) && p.at("publicationUnsafe").value==Value(0),"reset lost verified controls");
        require(g.picture()==positive,"failed reset changed delivered pixels");
        g.reopen();require(g.picture()==positive,"failed reset changed reopened pixels");
    }
    for (auto field:{"flatEnabled","negative","recordLocked","decoderRecord"}) {
        // A nonempty verified payload can also be present with an unset marker.
        // This forces marker restoration to change a value in the marker case.
        if (std::string(field)=="recordLocked") p.at(field).value=0;
        p.at(field).refuseWrite=2;
        if (std::string(field)=="recordLocked") p.at(field).failWrite=1;
        else if (std::string(field)=="decoderRecord") p.at("recordLocked").refuseWrite=1;
        else p.at("decoderRecord").refuseWrite=1;
        change(g.host,"resetLocks");
        require(p.at("publicationUnsafe").value==Value(1),"unverified rollback was not saved");
        g.warning();g.reopen();g.warning();
        change(g.host,"resetLocks");
        require(g.picture()==g.source && p.at("publicationUnsafe").value==Value(0),"explicit reset did not recover");
        change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
        require(g.picture()==positive,"reset recovery grade");
    }
}
void brightnessTransitions() {
    for (bool numeric:{false,true}) for (int failure=0;failure<4;++failure) {
        TransitionGrade g;
        auto& p=g.host.parameters;
        if (numeric) { p.at("baseProvenance").value=std::string{"known base"};change(g.host,"lockNumeric"); }
        else g.measure(32,16);
        const auto base=g.state().base()->value.rgb;
        g.host.source.available=failure!=0;
        if (failure==1) g.host.source.props[kOfxImageEffectPropRenderScale]={.5,.5};
        if (failure==2) g.host.cancel=true;
        if (failure==3) g.source[0][0]=std::numeric_limits<float>::quiet_NaN();
        g.edit("negative",1);
        g.host.cancel=false;g.host.source.available=true;
        g.host.source.props[kOfxImageEffectPropRenderScale]={1.,1.};
        g.source[0][0]=.5f;
        const auto pending=g.state();
        require(pending.settings().negative && pending.brightnessOrigin()==cineprint::DecoderState::BrightnessOrigin::Pending &&
                pending.base()->value.rgb==base && p.at("recordLocked").value==Value(1) && p.at("negative").value==Value(1),
                "failed first-enable record, marker or base");
        const std::string cause=std::get<std::string>(p.at("lastError").value);
        require(!cause.empty(),"failed first acquisition lost its original cause");
        g.warning();g.reopen();g.warning();syncIfRequested(g.host);
        require(std::get<std::string>(p.at("lastError").value).find(cause)!=std::string::npos,"reopened first-enable cause lost");
        g.edit("negative",0);require(g.picture()==g.source,"disable after unsuccessful acquisition");
        if (!numeric) for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x) {
            float v=x<g.w/2 ? .4f : .03f; g.source[y*g.w+x]={v,v,v,1};
        }
        if (!numeric) change(g.host,"usePicture");
        g.edit("negative",1);
        const auto initialized=g.state();
        require(initialized.brightnessOrigin()==(numeric ? cineprint::DecoderState::BrightnessOrigin::Fallback :
            cineprint::DecoderState::BrightnessOrigin::RepresentativeFrame),"retry initializer origin");
        const auto positive=g.picture();
        require(positive!=g.source && positive.front()[1]>0,"retry produced warning or scanner RGB");
        g.reopen();require(g.picture()==positive,"reopened initialized output");
        const int count=g.host.source.fetched;
        g.edit("negative",0);g.edit("negative",1);
        require(count==g.host.source.fetched && g.picture()==positive,"repeat enable fetched or changed positive");
        g.edit("filmPolarity",1);
        require(g.picture()==g.source && !g.state().settings().negative,"negative lock leaked into reversal");
        g.edit("filmPolarity",0);
        require(g.picture()==g.source && !g.state().settings().negative,"unexpected inversion");
        const auto before=g.host.source.fetched;
        g.edit("negative",1);
        require(before==g.host.source.fetched && g.picture()==positive,"return lost negative calibration");
    }
}
void spatialTransitions() {
    for (auto size:{std::pair{64,64},std::pair{241,17},std::pair{96,64}}) {
        TransitionGrade g(256,64);
        for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x)
            g.source[y*g.w+x]={.4f+.2f*x/g.w,.6f-.2f*x/g.w,.5f,1};
        change(g.host,"manualFlat");
        std::fill(g.source.begin(),g.source.end(),RGBA{.5,.5,.5,1});
        g.measure(size.first,size.second);
        g.edit("negative",1);
        auto& p=g.host.parameters;
        const bool large=size.first*size.second>4096;
        require(g.state().reference()->samples.empty()==large,"sample retention boundary");
        for (bool flat:{true,false}) {
            g.edit("flatEnabled",int(flat));
            for (int mode:{1,0}) {
                const auto working=g.picture();
                const auto saved=g.payload();
                if (large) for (int failure=0;failure<3;++failure) {
                    g.host.source.available=failure!=0;
                    if (failure==1) g.source.front()[0]=.49f;
                    if (failure==2) g.host.cancel=true;
                    g.edit("flatMode",mode);
                    g.host.source.available=true;g.host.cancel=false;g.source.front()[0]=.5f;
                    require(p.at("flatMode").value==Value(1-mode) && p.at("flatEnabled").value==Value(int(flat)) &&
                        g.payload()==saved && g.picture()==working,"rejected mode changed positive or controls");
                    g.reopen();require(g.picture()==working,"rejected spatial mode reopened differently");
                }
                const int reads=g.host.source.fetched;
                g.edit("flatMode",mode);
                auto state=g.state();
                require(state.reference()->correctedMode==(mode ? cineprint::FlatMode::BrightnessOnly : cineprint::FlatMode::FullRGB) &&
                    g.host.source.fetched==reads+int(large),"mode change did not replay or reacquire the intended region");
                const auto actual=g.picture();
                require((actual!=working)==flat && actual[0][1]>0,"accepted spatial-mode pixels");
                g.reopen();require(g.picture()==actual,"accepted spatial mode reopened differently");
            }
        }
        const int before=g.host.source.fetched;
        g.measure(size.first,size.second);
        require(g.host.source.fetched==before+1 && g.picture().front()[1]>0,"explicit remeasurement unavailable");
    }
}
void staleTransitions() {
    TransitionGrade g;
    change(g.host,"manualFlat");g.measure(96,64);g.edit("negative",1);
    auto overlap=[&](auto work) {
        g.host.pause=true;g.host.rendering=false;
        auto stale=std::async(std::launch::async,work);
        const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (!g.host.rendering && std::chrono::steady_clock::now()<limit) std::this_thread::yield();
        const bool reached=g.host.rendering;
        if (reached) g.edit("negative",0);
        g.host.pause=false;stale.get();require(reached,"overlapping action never reached the barrier");
    };
    overlap([&]{g.edit("flatMode",1);});
    require(g.state().settings().negative==false && g.host.parameters.at("flatMode").value==Value(0) &&
            g.picture()==g.source,"obsolete acquisition changed a later edit");
    g.edit("negative",1);g.source.back()[0]=-1;
    overlap([&]{require(render(g.host,{0,0,g.w,g.h})==kOfxStatOK,"obsolete render action");});
    syncIfRequested(g.host);
    require(g.host.persistent.empty() && g.host.parameters.at("status").value==Value(std::string("Flat only · Linear")),
            "obsolete render replaced current diagnostic");
}

void protectedRenderSync() {
    TransitionGrade g;
    g.host.parameters.at("publicationUnsafe").value=1;
    g.reopen();
    std::future<OfxStatus> mainThread;
    bool completedDuringRequest=false;
    onSyncRequest=[&] {
        mainThread=std::async(std::launch::async,[&]{return action(g.host,kOfxActionSyncPrivateData);});
        completedDuringRequest=mainThread.wait_for(std::chrono::seconds(4))==std::future_status::ready;
    };
    g.warning();
    require(mainThread.valid(),"protected render did not request host sync");
    (void)mainThread.get();
    require(completedDuringRequest,"render held the instance lock across a host sync request");
}
void syncTransitions() {
    TransitionGrade g;
    g.measure(32,16);g.edit("negative",1);
    const auto positive=g.picture();
    auto& p=g.host.parameters;
    const auto prior=p.at("status").value;
    g.source.back()[0]=-1;
    g.host.paramProps[kOfxPropParamSetNeedsSyncing]={0};
    valueWrites.clear();
    g.warning();
    require(valueWrites.empty() && p.at("status").value==prior,"render wrote an inspector parameter");
    require(g.host.paramProps[kOfxPropParamSetNeedsSyncing]==std::vector<Value>{1} &&
            !g.host.props.count(kOfxPropParamSetNeedsSyncing),"sync requested on wrong property set");
    require(!g.host.persistent.empty(),"persistent render message missing");
    action(g.host,kOfxActionBeginInstanceEdit);
    require(valueWrites.empty(),"inspector open wrote parameter values");
    syncIfRequested(g.host);
    require(!valueWrites.empty() && std::all_of(valueWrites.begin(),valueWrites.end(),[](auto& a){
        return a==kOfxActionSyncPrivateData;}),"unexpected inspector value-writing context");
    require(std::get<std::string>(p.at("lastError").value).find("transmission")!=std::string::npos,"missing deferred failure");
    g.source.back()[0]=.5f;
    require(g.picture()==positive && g.host.persistent.empty(),"persistent error survived recovery");
    syncIfRequested(g.host);
    require(p.at("lastError").value==Value(std::string{}) && p.at("status").value==prior,"deferred error survived recovery");
}
void rangeTransitions() {
    TransitionGrade g(507,380);
    g.edit("acquisition",2);g.edit("policy",0);
    g.host.source.canonical={0,0,4056,3040};
    g.host.props[kOfxImageEffectPropProjectSize]={4056.,3040.};
    auto historical=cineprint::DecoderState::fullCapture(cineprint::DecoderState::FullCaptureVersion::V5)
        .configure(g.state().settings()).supplyBase({1,1,1},"known base");
    g.host.parameters.at("decoderRecord").value=cineprint::encodeFlatState(historical.serialize());
    g.reopen();g.edit("negative",1);
    auto check=[&](const std::string& expected) {
        require(render(g.host,{0,0,g.w,g.h},{.125,.125})==kOfxStatOK && g.output.front()[1]>0,"range control pixels");
        syncIfRequested(g.host);
        require(std::get<std::string>(g.host.parameters.at("status").value).find(expected)!=std::string::npos,
                "missing or obsolete monitoring range qualification");
    };
    g.edit("rollStops",-3.5);check("Mask color locked");
    g.edit("rollStops",22.);check("Linear monitoring may overflow");
    g.edit("outputTransfer",0);check("Outside the tested Intermediate");
    g.source.front()[0]=std::numeric_limits<float>::quiet_NaN();
    require(render(g.host,{0,0,g.w,g.h},{.125,.125})==kOfxStatOK && g.output.front()==RGBA{1,0,1,1},"range failure pixels");
    syncIfRequested(g.host);
    require(std::get<std::string>(g.host.parameters.at("status").value).find("failed")!=std::string::npos,
            "monitoring advice hid a render error");
    g.source.front()[0]=.5f;g.edit("rollStops",-3.5);check("Mask color locked");
}
void historicalCacheTransitions() {
    using namespace cineprint;
    TransitionGrade g(514,512);
    change(g.host,"manualFlat");
    const auto seeded=g.state();
    auto store=PreviousCorrection::forUser();
    const auto input=*seeded.settings().input;
    const auto original=store.read(input);
    require(original==seeded.flat()->bytes,"new capture did not seed global map");
    auto& p=g.host.parameters;
    for (int version=0;version<=7;++version) {
        auto setup=seeded.settings();setup.flat=FlatMode::Bypass;setup.negative=false;
        DecoderState start;
        if (version>=3) start=DecoderState::fullCapture(version<=4 ? DecoderState::FullCaptureVersion::V4 :
            version==5 ? DecoderState::FullCaptureVersion::V5 :
            version==6 ? DecoderState::FullCaptureVersion::V6 : DecoderState::FullCaptureVersion::V7);
        start=start.configure(setup);
        if (version==2) {
            auto h=PreviewRequest::native(input.capture);h.verifiedFullQuality=true;
            start=start.measureBase(h,{0,0,g.w,g.h},1,"original",[](int,int){return Pixel{{.5,.5,.5},1};},true);
        }
        auto bytes=start.serialize();
        if (version==3) {
            auto body=bytes.substr(bytes.find('\n',bytes.find('\n')+1)+1);
            body.pop_back();
            bytes="FILMKORN_DECODER 3\n"+contentDigest(body)+"\n"+body;
        }
        p.at("decoderRecord").value=version ? encodeFlatState(bytes) : std::string{};
        p.at("recordLocked").value=int(version!=0);
        p.at("negative").value=0;p.at("flatEnabled").value=0;
        g.reopen();
        std::fill(g.source.begin(),g.source.end(),RGBA{.65f,.7f,.55f,1});
        change(g.host,version<=2 ? "captureFlat" : "manualFlat");
        const auto result=g.state();
        require(result.flat() && result.flat()->bytes!=original &&
                result.serialize().find("FILMKORN_DECODER "+std::to_string(std::max(1,version))+"\n")==0,
                "historical capture failed to embed locally");
        require(store.read(input)==(version>=6 ? result.flat()->bytes : original),"wrong global publication family");
        const auto record=g.payload();
        const auto expected=g.picture();
        p.at("publicationUnsafe").value=1;
        g.reopen();
        change(g.host,"resumeDelivery");
        require(p.at("publicationUnsafe").value==Value(0) && record==g.payload() && g.picture()==expected,
                "validated resume changed historical grade or window");
    }
}
#include "decoder_transaction_faults.hpp"
#include "decoder_commit_actions.hpp"

void customInputRecovery() {
    using namespace cineprint;
    const std::string identity="1 upstream 0 0 0 identity";
    const std::string halfRed="1 upstream 0 0 0 matrix 0.5 0 0 0 1 0 0 0 1";
    const std::string broken="1 upstream 0 0 0 matrix 1 1";
    const std::string label="Custom setup";
    for (bool heightFirst:{false,true}) for (bool named:{false,true}) for (bool malformed:{false,true}) {
        TransitionGrade g;
        auto& p=g.host.parameters;
        for (auto key:{"scannerPreset","scannerInput","policy","nativeWidth","nativeHeight",
                       "recordLocked","customInput","outputTransfer"}) p.at(key).value=0;
        p.at("acquisition").value=2;
        p.at("custom").value=identity;
        p.at("setup").value=std::string{};
        savedV7(g.host);
        g.reopen();
        auto edit=[&](const char* key,Value value) {
            changeBracket(g,true);
            g.edit(key,value);
            changeBracket(g,false);
            syncIfRequested(g.host);
            require(p.at("publicationUnsafe").value==Value(0),"draft triggered publication guard");
        };
        edit("scannerPreset",3);
        const auto empty=g.payload();
        auto draft=[&](const char* hint) {
            require(g.payload()==empty && g.state().supportsBalance() && !g.state().settings().input,
                    "draft changed calibration family or published incomplete settings");
            require(std::get<std::string>(p.at("lastError").value).find(hint)!=std::string::npos,
                    "draft did not identify the missing field");
            g.warning();
        };
        edit("customInput",1);
        if (named) edit("setup",label);
        const auto& transform=named ? identity : halfRed;
        if (malformed || !named) edit("custom",malformed ? broken : transform);
        edit(heightFirst?"nativeHeight":"nativeWidth",heightFirst?64:96);
        auto checkMatrix=[&] {
            require(p.at("scannerPreset").value==Value(3) && p.at("scannerInput").value==Value(3) &&
                    p.at("customInput").value==Value(1) &&
                    p.at("custom").properties.at(kOfxParamPropSecret).at(0)==Value(0),
                    "custom matrix selection and field visibility disagree");
        };
        if (!named) {
            edit("scannerPreset",0);
            checkMatrix();
            edit("scannerPreset",3);
            checkMatrix();
            if (malformed) {
                p.at("acquisition").refuseWrite=1;
                edit("scannerPreset",2);
                checkMatrix();
            }
        }
        g.reopen();
        checkMatrix();
        draft("width and height");
        edit(heightFirst?"nativeWidth":"nativeHeight",heightFirst?96:64);
        if (!named) {
            g.reopen();
            draft("setup label");
            edit("setup",label);
        }
        if (malformed) {
            g.reopen();
            draft("nine");
            edit("custom",transform);
        }
        checkMatrix();
        const auto complete=g.payload();
        const auto image=g.picture();
        require(g.state().supportsBalance() && g.state().settings().input &&
                image[48]==RGBA{encodeIntermediate(named ? .5f : .25f),encodeIntermediate(.5f),
                                encodeIntermediate(.5f),1},"corrected custom transform not applied");
        g.reopen();
        checkMatrix();
        require(g.payload()==complete && g.picture()==image,"custom reopen");
        edit("scannerPreset",3);
        require(g.payload()==complete && g.picture()==image,"reselection changed completed transform");
        edit("custom",broken);
        require(g.payload()==complete && p.at("custom").value==Value(transform) && g.picture()==image,
                "invalid replacement changed a completed transform");
        edit("nativeWidth",0);
        g.reopen(); g.warning();
        edit("nativeWidth",96);
        require(g.payload()==complete && g.picture()==image,"interrupted dimension changed setup");

        // Simulate host history restoring a partial draft, then the completed grade.
        for (bool undo:{true,false}) {
            changeBracket(g,true,false);
            p.at("decoderRecord").value=undo?empty:complete;
            notifyHostRestore(g,"decoderRecord");
            p.at("nativeHeight").value=undo?0:64;
            notifyHostRestore(g,"nativeHeight");
            changeBracket(g,false,false);
            syncIfRequested(g.host);
            if (undo) draft("width and height");
            else require(g.payload()==complete && g.picture()==image,"redo did not restore custom setup");
        }
        edit("nativeHeight",0);
        edit("scannerPreset",1);
        require(g.state().settings().input->acquisition==Acquisition::Filmkorn4K12,"could not leave draft");
        edit("scannerPreset",3);
        require(p.at("scannerInput").value==Value(2) && p.at("customInput").value==Value(0) &&
                p.at("custom").properties.at(kOfxParamPropSecret).at(0)==Value(1),
                "return from Raw Scanner did not start in verified linear RGB");
        g.reopen();
        edit("nativeHeight",64);
        const auto completed=g.state();
        require(completed.settings().input && completed.settings().input->acquisition==Acquisition::Other &&
                completed.settings().input->capture==Geometry{0,0,96,64},
                "last dimension failed to complete Custom after Raw Scanner");
    }

    TransitionGrade g;
    measuredIntermediate(g);
    const auto working=g.payload();
    const auto positive=g.picture();
    g.edit("nativeWidth",0);
    g.reopen();
    g.warning();
    auto& p=g.host.parameters;
    p.at("decoderRecord").refuseWrite=1;
    g.edit("nativeWidth",97);
    require(p.at("decoderRecord").refuseWrite==0 && g.payload()==working &&
            p.at("nativeWidth").value==Value(0) && p.at("publicationUnsafe").value==Value(0),
            "refused publication lost prior calibration or draft");
    g.edit("nativeWidth",96);
    require(g.payload()==working && g.picture()==positive,"draft lost calibrated output");
}

// Loaded regular bundle, with no private media or calibration fixtures.
void balancedTransitions() {
    using namespace cineprint;
    TransitionGrade g(2028,1520);
    auto& p=g.host.parameters;
    auto edit=[&](const char* key,Value value) {
        changeBracket(g,true);
        g.edit(key,value);
        changeBracket(g,false);
    };
    edit("scannerPreset",2);
    edit("policy",0);
    edit("linkedGamma",1.);
    edit("filmResponse",0);
    edit("outputTransfer",0);
    require(g.state().supportsBalance(),"fresh scanner did not persist V7");
    p.at("numericBaseR").value=.03;
    p.at("numericBaseG").value=.06;
    p.at("numericBaseB").value=.03;
    p.at("baseProvenance").value=std::string{"known base"};
    change(g.host,"lockNumeric");
    change(g.host,"usePicture");
    for(int y=0;y<g.h;++y) for(int x=0;x<g.w;++x) {
        const float k=.02f+.04f*(x/2028.f);
        g.source[y*g.w+x]={encodeIntermediate(k),encodeIntermediate(k),encodeIntermediate(k*2/3),1};
    }
    g.host.source.available=false;
    edit("negative",1);
    g.host.source.available=true;
    const auto pending=g.payload();
    const int reads=g.host.source.fetched;
    change(g.host,"recalculateBrightness");
    require(g.payload()==pending && g.host.source.fetched==reads &&
            g.state().brightnessOrigin()==DecoderState::BrightnessOrigin::Pending,"pending setup consumed");
    g.reopen();
    edit("negative",0);
    edit("negative",1);
    auto state=g.state();
    require(state.balance() && state.balance()->at(1)<1,"retry lost balance");
    edit("brightness",1.75);
    state=g.state();
    const double k=state.settings().color[1].scale;
    const double green=state.balance()->at(1);
    const double l=std::log(double(state.base()->value.rgb[1])/float(1./3839.));
    const double m=std::log(std::numeric_limits<float>::max()/k);
    const double valid=float(l/(m-.5*std::log(green)));
    edit("linkedGamma",valid);
    const auto working=g.payload();
    require(g.state().settings().color[1].gamma==valid,"valid low gamma rejected");
    auto pixel=[&]{
        g.output[0]={-1,-1,-1,-1};
        require(render(g.host,{0,0,8,8})==kOfxStatOK && g.output[0][1]>0 && g.output[0][3]==1,
                "low gamma render warning");
        return g.output[0];
    };
    const auto result=pixel();
    g.reopen();
    require(pixel()==result && working==g.payload(),"low gamma changed after reopen");
    edit("linkedGamma",double(float(l/(m-2*std::log(green)))));
    require(g.payload()==working && p.at("linkedGamma").value==Value(valid) && pixel()==result &&
            p.at("publicationUnsafe").value==Value(0),"overflow displaced working grade");
    g.reopen();
    require(pixel()==result,"rejected edit broke reopen");
}

void scannerWhiteTransitions() {
    TransitionGrade g;
    auto& p=g.host.parameters;
    auto reference=[&] {return std::get<std::string>(p.at("wbStatus").value);};
    auto detailsHidden=[&] {return p.at("wbDetails").properties.at(kOfxParamPropSecret).at(0)==Value(1);};
    require(detailsHidden(),"WB details visible in Negative");
    g.edit("filmPolarity",1);
    require(reference()=="Not set" && detailsHidden(),"initial WB reference");
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.75f,.5f,1});
    const auto before=g.payload();
    p.at("scannerWB").refuseWrite=1;
    change(g.host,"captureWB");
    require(g.payload()==before && g.picture()==g.source,"failed WB enable replaced calibration");
    change(g.host,"captureWB");
    const auto calibrated=g.payload();
    require(g.state().scannerWBActive() && g.picture().front()==RGBA{.5f,.5f,.5f,1},"WB acquisition");
    const auto details=std::get<std::string>(p.at("wbDetails").value);
    require(reference()=="Frame sample" && !detailsHidden() && details.find(" patches\nR ")!=std::string::npos &&
            details.find("Clipping unknown")!=std::string::npos,"frame WB reference and diagnostics");
    g.edit("scannerWB",0);
    require(g.picture()==g.source && reference()=="Frame sample","WB bypass");
    g.edit("scannerWB",1);g.reopen();
    require(calibrated==g.payload() && g.picture().front()==RGBA{.5f,.5f,.5f,1},"WB reopen");
    p.at("scannerWB").value=0;
    g.warning();
    p.at("scannerWB").value=1;
    change(g.host,"drawWB");
    p.at("baseRight").value=36;p.at("baseBottom").value=36;
    change(g.host,"markedWB");
    require(g.state().levels().scannerWhite->manual && reference()=="Marked area","manual WB");
    const auto manual=g.payload();
    std::fill(g.source.begin(),g.source.end(),RGBA{0,0,0,1});
    change(g.host,"captureWB");
    require(g.payload()==manual,"bad reference replaced WB");
    change(g.host,"resetLocks");
    require(p.at("scannerWB").value==Value(0) && !g.state().levels().scannerWhite &&
            reference()=="Not set" && detailsHidden(),"WB reset");
    change(g.host,"previousWB");
    require(g.state().scannerWBActive() && g.state().levels().scannerWhite->manual,"WB reuse");
    change(g.host,"forgetWB");
    g.reopen();
    require(g.state().scannerWBActive() && reference()=="Marked area" && !detailsHidden(),
            "forget removed embedded reference");
    g.edit("reversalMono",1);
    require(detailsHidden(),"WB details visible in B&W");
    g.edit("reversalMono",0);
    require(reference()=="Marked area" && !detailsHidden(),"restored color WB");
}

void reversalHistory() {
    // Undo and redo can arrive as user edits, with every value installed up
    // front or with the setters interleaved with their notifications.
    for (bool installed:{false,true}) for (bool fourth:{false,true}) {
        std::vector<int> order{0,1,2};
        if (fourth) order.push_back(3);
        do {
            TransitionGrade g;
            auto& p=g.host.parameters;
            g.measure(32,16);
            g.edit("negative",1);
            const auto v7=g.payload();
            const auto positive=g.picture();
            require(positive!=g.source,"history needs a converted control");
            changeBracket(g,true);
            g.edit("filmPolarity",0);
            changeBracket(g,false);
            require(g.payload()==v7 && g.picture()==positive,"redundant polarity disabled inversion");
            changeBracket(g,true);
            g.edit("filmPolarity",1);
            changeBracket(g,false);
            if (fourth) g.edit("outputTransfer",0);
            const auto v8=g.payload();
            const auto reversed=g.picture();
            require(g.state().settings().reversal && !g.state().settings().negative,"real polarity switch");
            for (bool undo:{true,false}) {
                const auto& record=undo?v7:v8;
                const char* keys[]={"decoderRecord","negative","filmPolarity","outputTransfer"};
                const Value values[]={record,int(undo),int(!undo),int(undo)};
                changeBracket(g,true);
                if (installed) for (int i:order) p.at(keys[i]).value=values[i];
                bool received=installed;
                for (int i:order) {
                    if (!installed) p.at(keys[i]).value=values[i];
                    if (installed && i==3) notifyHostRestore(g,keys[i]);
                    else change(g.host,keys[i]);
                    received|=i==0;
                    if (received) require(g.payload()==record,"history callback replaced incoming bytes");
                    g.warning();
                }
                changeBracket(g,false);
                syncIfRequested(g.host);
                g.reopen();
                require(g.payload()==record && p.at("negative").value==Value(int(undo)) &&
                        p.at("publicationUnsafe").value==Value(0) &&
                        g.picture()==(undo?positive:reversed),"polarity history lost saved grade");
            }
        } while (std::next_permutation(order.begin(),order.end()));
    }
    // The host ended the restore without supplying the inversion switch.
    for (bool recordOnly:{false,true}) {
        TransitionGrade partial;
        partial.measure(32,16);
        partial.edit("negative",1);
        const auto saved=partial.payload();
        const auto positive=partial.picture();
        partial.edit("filmPolarity",1);
        changeBracket(partial,true);
        partial.edit("decoderRecord",saved);
        if (recordOnly) partial.host.parameters.at("filmPolarity").value=0;
        else {
            partial.edit("filmPolarity",0);
            partial.edit("linkedGamma",1.);
        }
        changeBracket(partial,false);
        require(partial.payload()==saved && partial.host.parameters.at("publicationUnsafe").value==Value(1),
                "incomplete history silently downgraded V7");
        partial.warning();
        partial.reopen();
        change(partial.host,"resumeDelivery");
        partial.warning();
        partial.edit("negative",1);
        change(partial.host,"resumeDelivery");
        require(partial.payload()==saved && partial.picture()==positive,"completed history did not recover");
    }
}

void dormantGradeControls() {
    for (bool mono:{false,true}) {
        TransitionGrade g;
        auto& p=g.host.parameters;
        if (mono) {
            g.edit("channelResponse",1);
            for (auto k:{"gammaR","gammaG","gammaB"}) g.edit(k,1.);
            g.edit("filmType",1);
            g.edit("linkedGamma",.75);
        }
        g.measure(32,16);
        g.edit("negative",1);
        const auto positive=g.picture();
        g.edit("filmPolarity",1);
        change(g.host,"markedWhite");
        const auto record=g.payload();
        const char* stale=mono?"channelResponse":"linkedGamma";
        p.at(stale).value=mono?Value(0):Value(1.3);
        notifyHostRestore(g,stale);
        syncIfRequested(g.host);
        for (auto key:{"nativeWidth","setup","acquisition","scannerInput"}) {
            changeBracket(g,true);
            change(g.host,key);
            changeBracket(g,false);
            require(g.payload()==record,"scanner callback adopted another grade's response");
        }
        g.reopen();
        g.edit("filmPolarity",0);
        g.edit("negative",1);
        g.reopen();
        require(g.picture()==positive && g.state().settings().negative,"negative gamma changed on return");
    }
    for (auto key:{"nativeWidth","setup","measureBase","negative","outputTransfer","filmPolarity"}) {
        TransitionGrade g;
        auto& p=g.host.parameters;
        g.measure(32,16);
        g.edit("filmPolarity",1);
        change(g.host,"markedWhite");
        const auto saved=g.payload();
        std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.25f,.25f,1});
        const auto pixels=g.picture();
        const bool active=std::string(key)=="nativeWidth" || std::string(key)=="setup";
        if (!active) g.edit("filmPolarity",0);
        p.at("reversalStops").value=2.;
        notifyHostRestore(g,"reversalStops");
        syncIfRequested(g.host);
        changeBracket(g,true);
        if (std::string(key)=="negative") g.edit(key,1);
        else if (std::string(key)=="filmPolarity") g.edit(key,1);
        else change(g.host,key);
        changeBracket(g,false);
        require(g.state().settings().reversalStops==0,"callback saved an unrequested two-stop change");
        if (active) {
            require(g.payload()==saved,"stale active trim changed record");
            g.warning();
            p.at("reversalStops").value=0.;
            notifyHostRestore(g,"reversalStops");
        } else if (std::string(key)!="filmPolarity") g.edit("filmPolarity",1);
        g.reopen();
        require(g.picture()==pixels && p.at("reversalStops").value==Value(0.),"return adopted inactive trim");
    }
}

void reversalPartialRestore() {
    for (const auto* key:{"reversalStops","nativeWidth","filmPolarity","recordLocked","linkedGamma"}) {
        TransitionGrade g;
        auto& p=g.host.parameters;
        g.measure(32,16);
        g.edit("negative",1);
        const auto positive=g.picture();
        g.edit("filmPolarity",1);
        change(g.host,"markedWhite");
        const auto record=g.payload();
        require(bool(g.state().levels().white),"missing white for restore check");
        const std::string field=key;
        const auto before=p.at(key).value;
        const auto scanner=p.at("scannerInput").value;
        p.at(key).value=field=="linkedGamma"?Value(1.3):field=="reversalStops"?Value(2.):
                        field=="nativeWidth"?Value(g.w+1):Value(0);
        notifyHostRestore(g,key);
        if (field=="filmPolarity") {
            p.at("scannerInput").value=0;
            notifyHostRestore(g,"scannerInput");
        }
        syncIfRequested(g.host);
        if (field!="linkedGamma") g.warning();
        std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.25f,.25f,1});
        for (auto action:{"markedBlack","captureWB","compareLevels","clearWhite"}) {
            const auto fetched=g.host.source.fetched;
            change(g.host,action);
            require(g.payload()==record && fetched==g.host.source.fetched,"action consumed stale controls");
        }
        g.reopen();
        if (field!="linkedGamma") {
            g.warning();
            p.at(key).value=before;
            p.at("scannerInput").value=scanner;
            notifyHostRestore(g,key);
            syncIfRequested(g.host);
        }
        g.edit("filmPolarity",0);
        g.edit("negative",1);
        g.reopen();
        std::fill(g.source.begin(),g.source.end(),RGBA{.5f,.5f,.5f,1});
        require(g.picture()==positive && g.state().settings().negative,"hidden response changed on return");
    }
}

void editOwnership() {
    auto seed=[](TransitionGrade& g,int version) {
        g.measure(32,16);
        g.edit("negative",1);
        if (version>=8) {
            g.edit("filmPolarity",1);
            change(g.host,"markedWhite");
            if (version==9) {
                std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.5f,.75f,1});
                change(g.host,"captureWB");
            }
            g.edit("filmPolarity",0);
            g.edit("negative",1);
        }
        std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.25f,.25f,1});
        require(g.state().serialize()[17]=='0'+version && g.state().settings().negative,"edit fixture version");
    };
    // The host can echo the current Scanner on either side of an Output edit.
    // Compare the entire saved calibration and reopened image to Output alone.
    for (bool reversal:{false,true}) {
        TransitionGrade g;
        seed(g,9);
        if (reversal) g.edit("filmPolarity",1);
        const auto linear=g.payload();
        auto transfer=[&](int echo) {
            changeBracket(g,true);
            if (echo<0) change(g.host,"scannerPreset");
            g.edit("outputTransfer",0);
            if (echo>0) change(g.host,"scannerPreset");
            changeBracket(g,false);
            syncIfRequested(g.host);
            g.reopen();
        };
        transfer(0);
        const auto intermediate=g.payload();
        const auto pixels=g.picture();
        require(intermediate!=linear && pixels.front()[1]>0 &&
                g.state().settings().output==cineprint::PositiveOutput::Intermediate,"transfer-only control");
        for (int echo:{-1,1}) {
            g.edit("outputTransfer",1);
            require(g.payload()==linear,"Linear control changed calibration");
            transfer(echo);
            require(g.payload()==intermediate && g.picture()==pixels,"redundant Scanner dropped Output edit");
        }
    }
    for (int version:{7,8,9}) for (bool gamma:{false,true}) for (int order=0;order<4;++order) {
        TransitionGrade g;
        seed(g,version);
        auto& p=g.host.parameters;
        const auto saved=g.payload();
        const auto pixels=g.picture();
        const auto key=gamma?"linkedGamma":"outputTransfer";
        const auto original=p.at(key).value;
        g.edit("negative",0);
        g.edit(key,gamma?Value(1.3):Value(0));
        const auto reads=g.host.source.fetched;
        changeBracket(g,true);
        p.at("decoderRecord").value=saved;
        if (order==2) p.at(key).value=original;
        g.edit("negative",1);
        require(g.payload()==saved && g.host.source.fetched==reads,"early enable rewrote incoming grade");
        change(g.host,"decoderRecord");
        if (order==1 || order==2) g.edit(key,original);
        if (order!=3) changeBracket(g,false);
        g.reopen();
        require(g.payload()==saved,"restore replaced original recipe");
        if (order==0 || order==3) {
            g.warning();
            p.at(key).value=original;
            change(g.host,"resumeDelivery");
        }
        require(g.payload()==saved && g.picture()==pixels,"restore lost calibrated pixels");
    }
    for (bool reversal:{false,true}) for (auto key:{"nativeWidth","acquisition","scannerInput","customInput","measure"}) {
        TransitionGrade g;
        seed(g,9);
        if (reversal) g.edit("filmPolarity",1);
        auto& p=g.host.parameters;
        const auto saved=g.payload();
        const auto pixels=g.picture();
        const auto label=p.at("setup").value;
        p.at("setup").value=std::string{"Stale label"};
        notifyHostRestore(g,"setup");
        syncIfRequested(g.host);
        const auto reads=g.host.source.fetched;
        changeBracket(g,true);
        change(g.host,std::string(key)=="measure"?(reversal?"markedWB":"measureBase"):key);
        changeBracket(g,false);
        require(g.payload()==saved && g.host.source.fetched==reads,"unrelated edit adopted scanner label");
        g.reopen();
        g.warning();
        g.edit("setup",label);
        require(g.payload()==saved && g.picture()==pixels,"restoring label lost calibration");
        g.edit("setup",std::string{"New scanner"});
        const auto next=g.state();
        require(!next.base() && !next.levels().white && !next.levels().scannerWhite,
                "genuine scanner change kept incompatible calibration");
    }
    for (bool separate:{false,true}) {
        TransitionGrade g;
        if (separate) { g.edit("channelResponse",1); g.edit("gammaR",.7); }
        seed(g,9);
        const auto saved=g.payload();
        const auto pixels=g.picture();
        const auto key=separate?"gammaR":"linkedGamma";
        g.host.parameters.at(key).value=1.3;
        notifyHostRestore(g,key);
        syncIfRequested(g.host);
        const auto reads=g.host.source.fetched;
        change(g.host,"measureBase");
        require(g.payload()==saved && reads==g.host.source.fetched,"measurement adopted unrelated negative gamma");
        g.edit("filmPolarity",1);
        require(g.state().settings().reversal,"stale negative gamma blocked polarity switch");
        g.edit("filmPolarity",0);
        g.edit("negative",1);
        g.reopen();
        require(g.payload()==saved && g.picture()==pixels,"polarity switch persisted stale negative gamma");
    }
    for (bool reversal:{false,true}) {
        TransitionGrade g;
        seed(g,9);
        if (reversal) g.edit("filmPolarity",1);
        const auto before=g.picture();
        changeBracket(g,true);
        if (reversal) { g.edit("reversalStops",1.);g.edit("reversalMono",1); }
        else { g.edit("linkedGamma",1.3);g.edit("outputTransfer",0); }
        changeBracket(g,false);
        g.reopen();
        const auto s=g.state().settings();
        require(reversal ? s.reversalStops==1 && s.reversalMono :
                s.color[0].gamma==1.3f && s.output==cineprint::PositiveOutput::Intermediate,
                "grouped user edits lost");
        const auto after=g.picture();
        require(after!=before && after.front()[1]>0,"grouped edit did not render");
    }
    // Both switches changed, but the host omitted the negative record.
    TransitionGrade partial;
    seed(partial,9);
    const auto saved=partial.payload();
    const auto pixels=partial.picture();
    partial.edit("filmPolarity",1);
    const auto reversed=partial.payload();
    changeBracket(partial,true);
    partial.edit("negative",1);
    partial.edit("filmPolarity",0);
    changeBracket(partial,false);
    partial.reopen();
    partial.warning();
    require(partial.payload()==reversed,"incomplete restore overwrote the prior grade");
    partial.edit("decoderRecord",saved);
    change(partial.host,"resumeDelivery");
    require(partial.payload()==saved && partial.picture()==pixels,"resupplied record did not recover");

    for (bool gamma:{false,true}) {
        TransitionGrade g;
        seed(g,9);
        const auto record=g.payload();
        changeBracket(g,true);
        if (gamma) g.edit("linkedGamma",1.3);
        else g.edit("outputTransfer",0);
        for (auto& item:g.host.parameters) item.second.refuseWrite=-1;
        Properties args{{kOfxPropChangeReason,{std::string{kOfxChangeUserEdited}}}};
        (void)action(g.host,kOfxActionEndInstanceChanged,args);
        for (auto& item:g.host.parameters) item.second.refuseWrite=0;
        g.warning();
        g.reopen();
        require(record==g.payload(),"refused End writes changed calibration");
        g.warning();
    }

    // A real grouped edit during a WB fetch supersedes the older measurement.
    TransitionGrade nested;
    seed(nested,8);
    nested.edit("filmPolarity",1);
    nested.host.source.nextFetch=[&] {
        changeBracket(nested,true);
        nested.edit("reversalStops",1.);
        nested.edit("reversalMono",1);
        changeBracket(nested,false);
    };
    changeBracket(nested,true);
    change(nested.host,"markedWB");
    changeBracket(nested,false);
    nested.reopen();
    const auto state=nested.state();
    require(!state.levels().scannerWhite && state.settings().reversalStops==1 &&
            state.settings().reversalMono && nested.picture().front()==RGBA{1,1,1,1},
            "interrupted WB measurement displaced a newer edit");
}

void reversalTransitions() {
    editOwnership();
    reversalHistory();
    dormantGradeControls();
    reversalPartialRestore();
    scannerWhiteTransitions();
    TransitionGrade g;
    auto& p=g.host.parameters;
    auto text=[&](const char* key) {return std::get<std::string>(p.at(key).value);};
    auto hidden=[&](const char* key) {
        return p.at(key).properties.at(kOfxParamPropSecret).at(0)==Value(1);
    };
    auto compareLabel=[&] {
        return std::get<std::string>(p.at("compareLevels").properties.at(kOfxPropLabel).at(0));
    };
    const auto v7=g.payload();
    require(hidden("levelDetails"),"film level details visible in Negative");
    g.edit("filmPolarity",1);
    require(g.state().settings().reversal && !g.state().settings().negative,"switch reversal");
    require(!hidden("levelDetails") && text("blackStatus")=="Not set" && text("whiteStatus")=="Not set",
            "initial film point labels");
    require(g.picture()==g.source,"neutral Reversal");
    g.edit("negative",1);
    require(g.state().settings().reversal && p.at("negative").value==Value(0),"inactive negative");
    g.edit("reversalStops",1.);
    g.edit("reversalMono",1);
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.5f,.75f,1});
    require(g.picture().front()==RGBA{1,1,1,1},"manual B&W");
    p.at("baseRight").value=24;p.at("baseBottom").value=24;
    const auto ungraded=g.payload();
    change(g.host,"markedWhite");
    const auto applied=g.payload();
    require(!g.state().levels().proposal && g.state().levels().white &&
            g.picture().front()==RGBA{2,2,2,1},"white should apply immediately");
    require(text("whiteStatus")=="Manually selected" && text("whiteDetails").find("Linear 0.5\nOFX time ")==0 &&
            text("whiteDetails").find("Clipping unknown")!=std::string::npos &&
            text("status")=="B&W reversal · Levels set" && compareLabel()=="Disable film levels",
            "manual point status and measurement details");
    require(hidden("pointStatus") && hidden("acceptPoint") && hidden("discardPoint") &&
            !hidden("showWhite") && hidden("showBlack"),"unexpected point controls");
    p.at("baseRight").value=17;
    change(g.host,"showWhite");
    require(p.at("baseRight").value==Value(24) && p.at("viewerRectangle").value==Value(2),"inspect patch");
    change(g.host,"markedBlack");
    require(g.payload()==applied && !g.state().levels().black,"invalid span replaced white");
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.25f,.25f,1});
    change(g.host,"markedBlack");
    require(g.state().levels().black && !g.state().levels().proposal &&
            g.picture().front()==RGBA{0,0,0,1},"black should apply immediately");
    const auto both=g.payload();
    require(text("blackStatus")=="Manually selected","marked black label");
    change(g.host,"showBlack");
    require(g.payload()==both && p.at("viewerRectangle").value==Value(2),"inspect applied black");
    // Simulate host restoration of the previous and current records.
    for (const auto& record:{applied,both}) {
        p.at("decoderRecord").value=record;
        notifyHostRestore(g,"decoderRecord");
        require(g.picture().front()[0]==(record==applied?1.f:0.f),"point history");
    }
    // An earlier saved proposal still requires an explicit decision.
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.5f,.75f,1});
    const auto old=cineprint::DecoderState::deserialize(cineprint::decodeFlatState(ungraded));
    auto h=cineprint::PreviewRequest::native(old.settings().input->capture);
    h.verifiedFullQuality=true;
    cineprint::NativeReference ref;
    ref.read=[](int,int){return cineprint::Pixel{{.25f,.5f,.75f},1};};
    auto pending=old.suggestPoint(h,ref,1,g.state().levels().white->source,true,cineprint::Rectangle{0,0,24,24});
    p.at("decoderRecord").value=cineprint::encodeFlatState(pending.serialize());
    g.reopen();
    require(g.picture().front()==RGBA{1,1,1,1} && !hidden("acceptPoint"),"legacy pending point");
    for (auto action:{"compareLevels","compareLevels","clearBlack","markedWhite"}) change(g.host,action);
    g.reopen();
    require(g.state().levels().proposal && !hidden("acceptPoint"),"legacy proposal silently discarded");
    change(g.host,"showPoint");
    change(g.host,"acceptPoint");
    require(p.at("viewerRectangle").value==Value(0),"clear overlay");
    require(g.picture().front()==RGBA{2,2,2,1},"accepted point");
    g.reopen();
    require(g.picture().front()==RGBA{2,2,2,1},"reopened point");
    // A partial host restore must not silently replace measured levels with a bare scan.
    p.at("filmPolarity").value=0;
    g.warning();
    p.at("filmPolarity").value=1;
    p.at("reversalStops").value=2.;
    g.warning();
    p.at("reversalStops").value=1.;
    require(g.picture().front()==RGBA{2,2,2,1},"coherent reversal after partial restore");
    g.edit("filmPolarity",0);
    require(hidden("levelDetails") && !g.state().settings().negative && g.picture()==g.source,"return to Negative");
    g.edit("filmPolarity",1);
    require(g.picture().front()==RGBA{2,2,2,1},"restore Reversal");
    change(g.host,"compareLevels");
    require(g.picture().front()==RGBA{1,1,1,1} && text("status")=="B&W reversal · Levels off" &&
            compareLabel()=="Enable film levels" && text("whiteStatus")=="Manually selected","compare levels");
    change(g.host,"compareLevels");
    require(g.picture().front()==RGBA{2,2,2,1} && compareLabel()=="Disable film levels","enable film levels");
    change(g.host,"clearWhite");
    require(!g.state().levels().white && g.payload()!=v7 && text("whiteStatus")=="Not set" &&
            text("whiteDetails")=="Not set" && hidden("showWhite"),"clear point");
}

// Compare the printed digests from the same fixture on each host architecture.
void platformComparison() {
    TransitionGrade g;
    change(g.host,"manualFlat");
    require(g.state().flat()!=nullptr,"comparison needs a flat");
    g.measure(32,16);
    g.edit("negative",1);
    require(g.state().settings().negative && !g.state().pendingRollSetup(),"comparison needs a mask");
    auto check=[&](const char* name) {
        const auto record=g.payload();
        const auto pixels=g.picture();
        g.reopen();
        require(g.payload()==record && g.picture()==pixels,"reopen changed the comparison fixture");
        const auto bytes=std::string_view(reinterpret_cast<const char*>(pixels.data()),pixels.size()*sizeof(RGBA));
        std::cout<<name<<" record "<<cineprint::contentDigest(cineprint::decodeFlatState(record))
                 <<" RGBA "<<cineprint::contentDigest(bytes)<<'\n';
    };
    for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x)
        g.source[y*g.w+x]={.125f+x/256.f,.25f+y/256.f,.375f,.75f};
    check("Negative");
    require(g.output.front()[0]>g.output.back()[0] && g.output.front()[3]==.75f,"negative ramp");
    g.edit("filmPolarity",1);
    g.source.back()={-.125f,1.5f,.5f,.625f};
    check("Reversal");
    require(g.output==g.source,"linear reversal ramp");
}

void exerciseTransitions(const std::string& only={}) {
    if (only=="compare") platformComparison();
    if (only.empty() || only=="reversal") reversalTransitions();
    for (bool flat:{false,true}) for (bool restore:{true,false}) {
        const auto schedule=std::string("switch-first-")+(flat ? "flat-" : "negative-")+(restore ? "restore" : "edit");
        if (only==schedule || only=="faults") {
            switchFirstMeasurement(flat,restore);
            switchFirstMeasurement(flat,restore,restore,false,false);
            if (restore) {
                for (bool user:{false,true}) idleGradeRestore(flat,user);
                switchFirstMeasurement(flat,true,false,true);
                for (bool user:{false,true}) switchFirstMeasurement(flat,true,true,user);
            }
        }
    }
    if (only=="resume" || only=="faults") { validatedResume(); protectedRenderSync(); }
    if (only=="guard-ownership" || only=="faults") guardOwnership();
    if (only=="committed-reset" || only=="faults") committedReset();
    if (only=="replacement" || only=="faults") supersededMeasurement();
    if (only=="committed-brightness" || only=="faults") committedBrightness();
    if (only=="family" || only=="faults") familyRecovery();
    if (only=="reads" || only=="faults") readRecovery();
    if (only=="stage" || only=="faults") spatialGuardRecovery();
    if (only=="external" || only=="faults") externalDiagnosticRecovery();
    if (only=="upgrade" || only=="faults") upgradeCacheRecovery();
    if (only=="matrix" || only=="faults") transactionMatrix();
    if (only.empty() || only=="stale") staleTransitions();
    if (only.empty() || only=="sync") syncTransitions();
    if (only.empty() || only=="range") rangeTransitions();
    if (only.empty() || only=="cache") historicalCacheTransitions();
    if (only.empty() || only=="reset") resetTransitions();
    if (only.empty() || only=="size") sizeTransitions();
    if (only=="capacity") capacityActions();
    if (only.empty() || only=="custom") customInputRecovery();
    if (only.empty() || only=="balance") balancedTransitions();
    if (only.empty() || only=="brightness") brightnessTransitions();
    if (only.empty() || only=="spatial") spatialTransitions();
}
