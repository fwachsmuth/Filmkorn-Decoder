// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
void selectFreshInput(TransitionGrade& g,bool managed)
{
    auto& params=g.host.parameters;
    for (auto k:{"recordLocked","scannerInput","scannerPreset","customInput"})
        params.at(k).value=0;
    params.at("decoderRecord").value=std::string{};
    g.reopen();
    change(g.host,managed ? "selectFilmkorn" : "selectCustom");
}

void freshCapacityActions()
{
    using namespace cineprint;
    TransitionGrade g(6000,4000);
    selectFreshInput(g,false);
    change(g.host,"captureFlat");
    std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.25f,.25f,1});
    change(g.host,"analyzeClear");
    g.edit("negative",1);
    g.edit("filmResponse",1);
    g.edit("outputTransfer",1);
    const auto saved=g.payload();
    const auto state=CalibrationRecord::deserialize(decodeFlatState(saved));
    require(state.gate() && state.enabled && state.film && state.film->negative &&
            !state.film->pending() && state.effectiveBase()==RGB{.25f,.25f,.25f},"fresh 24 MP setup");
    g.reopen();
    g.source.back()={.125f,.25f,.5f,.625f};
    const auto p=g.picture(true).back();
    const auto scale=std::exp2(state.film->anchor);
    std::cout<<"24 MP last pixel "<<p[0]<<" "<<p[1]<<" "<<p[2]<<" "<<p[3]
             <<" at scale "<<scale<<" and gamma "<<state.film->gamma<<std::endl;
    require(std::abs(p[0]-scale)<1.e-6 && p[1]==0 && std::abs(p[2]+scale*.5)<1.e-6 &&
            p[3]==.625f && g.payload()==saved,"fresh 24 MP replay");
    g.source.back()[0]=std::numeric_limits<float>::quiet_NaN();
    g.warning();
    require(g.payload()==saved,"fresh 24 MP failure mutated calibration");
}

// Run the same fresh setup through each loaded backend. A uniform reference
// gives a known starting brightness without relying on the production estimator.
template<class DeviceCheck> void freshFilmActions(DeviceCheck device)
{
    using namespace cineprint;
    for (bool managed:{false,true}) {
        TransitionGrade g(192,128);
        auto& h=g.host;
        auto& params=h.parameters;
        selectFreshInput(g,managed);
        params.at("baseProvenance").value=std::string("Known unit base");
        change(h,"lockNumeric");
        g.edit("negative",1);
        auto state=CalibrationRecord::deserialize(decodeFlatState(g.payload()));
        require(state.film && state.film->negative && state.film->numeric &&
                state.film->brightness==FilmCalibration::Brightness::Fallback,"fresh film fallback");
        const auto scale=float(std::exp2(-3.5));
        const auto floor=float(1./3839);
        const auto decode=[](float x) {
            double v=x<=.02740668 ? x/10.44426855 : std::exp(std::log(2.)*(x/.07329248-7))-.0075;
            return float(double(float(v))*.23185391f);
        };
        const auto encode=[](float v) {
            return v<=.00262409 ? v*10.44426855 : (std::log2(double(v)+.0075)+7)*.07329248;
        };
        for (int i=0;i<g.w*g.h;++i)
            g.source[i]={managed ? -.02f : std::nextafter(1.f,0.f),
                         managed ? .02740668f : std::nextafter(1.f,2.f),
                         i%2 ? .5f : 1.f,i%3 ? .625f : -0.f};
        for (int toe:{0,1}) for (int linear:{0,1}) {
            g.edit("filmResponse",toe);
            g.edit("outputTransfer",linear);
            const auto before=g.payload();
            const auto out=g.picture(true);
            device(g);
            require(g.payload()==before,"render changed fresh calibration");
            for (int i=0;i<g.w*g.h;++i) {
                const int x=i%g.w;
                const bool pad=managed && std::abs(2*x+1-g.w)*380>g.h*507;
                require(!std::memcmp(&out[i][3],&g.source[i][3],4),"fresh alpha");
                for (int c=0;c<3;++c) {
                    const auto v=g.source[i][c];
                    const double light=managed ? std::max(floor,decode(v)) : v;
                    const auto positive=float((1/light-toe)*scale);
                    const double expected=pad ? 0. : linear ? double(positive) : encode(positive);
                    const float got=out[i][c];
                    require(std::abs(got-expected)<=1.e-6+1.e-5*std::abs(expected) &&
                            (expected==0 ? got==0 : got*expected>0),"fresh transfer, sign or padding");
                }
            }
        }
        const auto saved=g.payload();
        const auto valid=g.picture();
        g.source[(g.h-1)*g.w+g.w/2][0]=std::numeric_limits<float>::quiet_NaN();
        g.warning();
        device(g);
        g.source[(g.h-1)*g.w+g.w/2][0]=g.source[0][0];
        g.reopen();
        require(g.payload()==saved && g.picture()==valid,"fresh film recovery");
        device(g);
    }
}

// Exercise the same working grade on a new timeline and on smaller host canvases.
template<class DeviceCheck> void resizedRollActions(DeviceCheck device)
{
    using namespace cineprint;
    for (bool flat : {false,true}) {
        TransitionGrade roll(507,380);
        selectFreshInput(roll,true);
        roll.edit("linkedGamma",.6);
        roll.edit("filmResponse",1);
        roll.edit("outputTransfer",0);
        if (flat) {
            const auto status=[&]{return std::get<std::string>(roll.host.parameters.at("status").value);};
            require(status().find("Filmkorn Raw Scanner")==0,"missing scanner before setup");
            for (int y=0;y<roll.h;++y) for (int x=0;x<roll.w;++x) {
                const float v=(x-253)*.0000625f;
                roll.source[y*roll.w+x]={.55f+v,.47f+v,.37f+v,1};
            }
            change(roll.host,"drawBlank");
            roll.edit("flatLeft",40); roll.edit("flatRight",467);
            roll.edit("flatTop",32); roll.edit("flatBottom",348);
            change(roll.host,"manualBlank");
            require(status()=="✅ Mask and flat field correction configured.\nselect a well exposed frame and then Enable Negative.",
                    "blank status still includes the scanner or an empty line");
        }
        for (int y=0;y<roll.h;++y) for (int x=0;x<roll.w;++x) {
            const float v=(x*16/roll.w)*.017f+(y*10/roll.h)*.002f;
            roll.source[y*roll.w+x]={.282f+v,.202f+v,.102f+v,1};
        }
        change(roll.host,flat ? "startRoll" : "estimateAndEnable");
        const auto saved=roll.payload();
        const auto state=CalibrationRecord::deserialize(decodeFlatState(saved));
        require(state.hasFilmFlat()==flat && state.enabled==flat && state.film &&
                state.film->negative && !state.film->pending(),"resized roll setup");
        if (flat) {
            require(state.film->balance==FilmCalibration::Balance::Measured &&
                    state.film->brightness==FilmCalibration::Brightness::RepresentativeFrame,
                    "marked blank roll used fallback settings");
            const auto original=roll.source;
            roll.edit("brightness",.75);
            for (auto& pixel:roll.source) pixel[0]*=.9f;
            const auto reads=roll.host.source.fetched;
            change(roll.host,"useAverageFrame");
            const auto updated=CalibrationRecord::deserialize(decodeFlatState(roll.payload()));
            require(roll.host.source.fetched==reads+1 && updated.film->trim==0 &&
                    roll.host.parameters.at("brightness").value==Value(0.) &&
                    updated.film->balance==FilmCalibration::Balance::Measured &&
                    updated.film->gains!=state.film->gains && updated.correction()==state.correction() &&
                    updated.effectiveBase()==state.effectiveBase(),"repeat measurement changed flat or mask, or missed balance");
            const auto changed=roll.payload();
            roll.reopen();
            require(roll.payload()==changed,"new average frame lost on reopen");
            std::copy(original.begin(),original.end(),roll.source.begin());
            change(roll.host,"useAverageFrame");
            require(roll.payload()==saved,"returning to first frame changed the grade");
        }
        for (auto size : {std::pair{92,46}, {208,117}, {416,234}, {117,208}, {720,540}, {1441,1080}}) {
            TransitionGrade copy(size.first,size.second);
            copy.host.parameters=roll.host.parameters;
            copy.host.source.props["kOfxImageClipPropThumbnail"]={int(copy.h<300)};
            copy.reopen();
            for (int i=0;i<copy.w*copy.h;++i)
                copy.source[i]={.28f+(i%37)*.001f,.26f,.19f,.875f};
            const auto first=copy.picture();
            const auto center=first[copy.h/2*copy.w+copy.w/2];
            require(center[3]==.875f && center[1]>0 && center[1]!=.26f,"resized roll output");
            device(copy);
            copy.reopen();
            require(copy.picture()==first && copy.payload()==saved,"resize changed the saved roll");
        }
    }
}

// Included by the loaded OFX harness. The downgrade case also runs against V12.
void blankNegativeActions()
{
    using namespace cineprint;
    TransitionGrade g(192,128);
    auto& h=g.host;
    auto& p=h.parameters;
    auto visible=[&](const char* key){return p.at(key).properties.at(kOfxParamPropSecret).at(0)==Value(0);};
    auto current=[&]{return CalibrationRecord::deserialize(decodeFlatState(g.payload()));};
    selectFreshInput(g,false);
    g.edit("filmResponse",1);
    auto label=[&](const char* key){return std::get<std::string>(p.at(key).value);};
    require(visible("drawBlank") && visible("selectGate") && !visible("manualBlank") &&
            visible("estimateAndEnable") && !visible("startRoll") && !visible("useAverageFrame"),"flat choices");
    auto fill=[&](RGBA v){std::fill(g.source.begin(),g.source.end(),v);};
    const auto blank=RGBA{.5f,.25f,.125f,1};
    fill(blank);
    auto before=g.payload();
    require(label("status").find("✅")==std::string::npos && label("baseStatus")=="No mask saved",
            "premature setup confirmation");
    change(h,"drawBlank");
    require(label("gateDrawing").find("Draw on blank film")==0,"missing drawing instructions");
    g.edit("flatLeft",8);g.edit("flatRight",160);g.edit("flatTop",10);g.edit("flatBottom",100);
    require(label("gateDrawing")=="Area selected.\nThis sets illumination evenness\nand mask color for this film roll." && !visible("captureBlank") &&
            p.at("manualBlank").properties.at(kOfxPropLabel).at(0)==Value(std::string("Use this area")) &&
            g.payload()==before,"marked area did not advance");
    change(h,"cancelDrawing");
    change(h,"drawBlank");
    require(visible("captureBlank") && !visible("captureFlat") && !visible("manualFlat") &&
            !visible("startRoll") && !visible("estimateAndEnable"),"wrong reference actions");
    p.at("decoderRecord").failWrite=1;
    change(h,"captureBlank");
    require(g.payload()==before && !current().gate(),"partial blank publication");
    const auto reads=h.source.fetched;
    change(h,"captureBlank");
    require(h.source.fetched==reads+1 && current().hasFilmFlat() && current().film->pending() &&
            current().effectiveBase()==RGB{.5f,.25f,.125f},"one-frame double measurement");
    before=g.payload();
    g.reopen();
    require(g.payload()==before && g.picture()==g.source && visible("startRoll") &&
            !visible("estimateAndEnable") && !visible("selectBase") && !visible("captureBlank") &&
            label("flatStatus")=="✅ Blank negative · on" && label("baseStatus")=="✅ Measured on blank negative","blank reopen");
    const auto binding=label("inputBinding");
    int publications=0;
    for (auto k:{"decoderRecord","inputBinding","publicationUnsafe","recordLocked"})
        p.at(k).notify=[&]{++publications;};
    change(h,"startRoll");
    g.edit("negative",1);
    require(!publications && label("inputBinding")==binding && before==g.payload() &&
            p.at("negative").value==Value(0) && visible("startRoll") &&
            label("status")=="Custom Linear Input\n✅ Mask and flat field correction configured.\nselect a well exposed frame and then Enable Negative.",
            "known blank published pending intent");
    for (auto k:{"decoderRecord","inputBinding","publicationUnsafe","recordLocked"}) p.at(k).notify={};
    require(g.picture()==g.source && before==g.payload(),"blank blocked delivery");
    h.source.nextFetch=[&]{g.edit("outputTransfer",0);};
    change(h,"startRoll");
    require(current().output==PositiveOutput::Intermediate && !current().film->negative &&
            p.at("publicationUnsafe").value==Value(0),"first read overwrote nested edit");
    g.edit("outputTransfer",1);
    h.source.nextFetch=[&]{h.cancel=true;};
    change(h,"startRoll"); h.cancel=false;
    require(g.payload()==before && !current().film->negative && p.at("publicationUnsafe").value==Value(0),
            "cancelled blank inspection published");
    p.at("negative").failWrite=1;
    fill({.25f,.125f,.0625f,1});
    change(h,"startRoll");
    require(before==g.payload() && p.at("negative").value==Value(0) && !current().film->negative,
            "refused first-enable publication changed the grade");
    h.source.available=false;
    change(h,"startRoll"); h.source.available=true;
    require(current().film->negative && current().film->pending(),"unavailable picture lost pending intent");
    g.warning(); g.reopen(); g.warning();
    g.edit("negative",0);
    require(before==g.payload(),"disable after genuine read failure");
    fill({.25f,.125f,.0625f,1});
    auto count=h.source.fetched;
    change(h,"startRoll");
    require(h.source.fetched==count+1 && !visible("startRoll") && visible("useAverageFrame") &&
            visible("recalculateBrightness") && visible("brightness") && visible("negative"),
            "first picture read twice or setup incomplete");
    const auto positive=g.picture(true);
    require(current().film->negative && !current().film->pending() && positive.front()[0]>0 &&
            current().effectiveBase()==RGB{.5f,.25f,.125f},"initialization replaced mask");
    g.edit("brightness",.5);
    const auto graded=g.payload();
    fill(blank);
    change(h,"useAverageFrame");
    require(g.payload()==graded && label("status").find("Roll settings kept.")==0,"known blank replaced grade");
    g.edit("negative",0);
    require(!visible("useAverageFrame"),"average frame available with Negative off");
    g.edit("negative",1);
    require(visible("useAverageFrame") && g.payload()==graded,"toggle lost roll settings");
    fill({.7f,.4f,.3f,.25f});
    change(h,"captureBlank");
    require(g.payload()==graded,"mask failure published flat");
    fill({.75f,.5f,.25f,1});
    change(h,"changeFlat");
    change(h,"drawBlank");
    for (auto [key,value]:{std::pair{"flatLeft",8},{"flatRight",160},{"flatTop",10},{"flatBottom",100}}) {
        p.at(key).value=value;
        Properties args{{kOfxPropTime,{1.}}, {kOfxImageEffectPropRenderScale,{1.,1.}},
            {kOfxPropChangeReason,{std::string{kOfxChangePluginEdited}}},
            {kOfxPropType,{std::string{kOfxTypeParameter}}},{kOfxPropName,{std::string(key)}}};
        require(action(h,kOfxActionInstanceChanged,args)==kOfxStatReplyDefault,"overlay notification");
    }
    require(p.at("manualBlank").properties.at(kOfxPropLabel).at(0)==Value(std::string("Use this area")) &&
            label("gateDrawing").find("replaces the lighting correction\nand mask color for this whole group")!=std::string::npos,
            "replacement scope missing");
    require(visible("manualBlank") && !visible("manualFlat") && !visible("captureBlank") &&
            !visible("captureFlat"),"ambiguous marked blank action");
    change(h,"manualFlat");
    require(g.payload()==graded,"wrong manual action accepted");
    change(h,"manualBlank");
    require(current().reference(ReferenceRole::Gate)->origin==ReferenceOrigin::MarkedBlankNegative &&
            current().effectiveBase()==RGB{.75f,.5f,.25f} && current().film->trim==.5f &&
            current().film->negative,"marked negative replacement");
    g.edit("filmPolarity",1);
    before=g.payload();
    require(!visible("drawBlank") && !visible("captureBlank") && !visible("matchGate") && !visible("maskGroup") &&
            !visible("positiveSection") && !visible("useAverageFrame") && visible("reversalLevels"),"incorrect Reversal controls");
    change(h,"matchGate");
    change(h,"captureBlank");
    require(g.payload()==before && current().matchedGate.empty(),"reversal accepted film normalization");
    g.edit("filmPolarity",0);
    change(h,"resetLocks");
    require(visible("usePrevious") && !current().gate(),"reuse before confirmation");
    change(h,"usePrevious");
    require(visible("estimateAndEnable") && !visible("startRoll") && visible("selectBase"),"missing mask choice");
    require(current().hasFilmFlat() && !current().film && !current().reference(ReferenceRole::FilmBase),
            "previous correction copied roll");
    fill({.625f,.375f,.25f,1});
    change(h,"analyzeClear");
    require(current().effectiveBase()==RGB{.625f,.375f,.25f},"reused film map rejected clear film");
    const auto corrected=current().correction();
    change(h,"resetLocks");
    change(h,"usePrevious");
    change(h,"selectBase");
    g.edit("baseLeft",10);g.edit("baseTop",10);g.edit("baseRight",24);g.edit("baseBottom",24);
    require(visible("measureBase") && !visible("manualBlank"),"sample and flat confused");
    change(h,"measureBase");
    require(current().correction()==corrected && current().effectiveBase()==RGB{.625f,.375f,.25f} &&
            label("baseStatus")=="✅ Measured in sample" && visible("startRoll"),"mask-only changed flat");
    change(h,"resetLocks");
    change(h,"usePrevious");
    fill({0,0,0,1});
    before=g.payload();
    change(h,"changeFlat");
    change(h,"drawBlank");
    change(h,"captureBlank");
    require(label("status").find("Draw one broad")!=std::string::npos && visible("manualBlank") &&
            !visible("manualFlat") && before==g.payload(),"failed automatic recovery");
    g.edit("flatLeft",8);g.edit("flatRight",12);g.edit("flatTop",10);g.edit("flatBottom",14);
    change(h,"manualBlank");
    require(before==g.payload(),"small mask patch accepted as flat");
    change(h,"cancelDrawing");
    require(g.payload()==before && visible("estimateAndEnable"),"cancel lost setup");
    change(h,"forgetPrevious");
    std::cout<<"Blank selection, pairing, cancellation, recovery, confirmation and mask-only sampling passed.\n";
}

void delayedSetupSwitchOff()
{
    using namespace cineprint;
    for (auto key:{"negative","flatEnabled"}) for (int scenario=0;scenario<5;++scenario) {
        TransitionGrade g(192,128);
        auto& h=g.host;
        auto& p=h.parameters;
        selectFreshInput(g,false);
        g.edit("filmResponse",1);
        std::fill(g.source.begin(),g.source.end(),RGBA{.5f,.25f,.125f,1});
        change(h,"drawBlank");
        change(h,"captureBlank");
        std::fill(g.source.begin(),g.source.end(),RGBA{.25f,.125f,.0625f,1});
        change(h,"startRoll");
        const auto grade=g.payload();
        g.edit(key,0);
        const auto off=g.payload();
        const auto expected=g.picture();
        g.edit(key,1);
        require(g.payload()==grade && off!=grade,"invalid switch control");
        h.source.nextFetch=[&]{p.at(key).value=0;};
        change(h,"recalculateBrightness");
        const auto reads=h.source.fetched;
        require(g.payload()==grade && p.at("publicationUnsafe").value==Value(1),"unprotected delayed edit");
        if (scenario==1 || scenario==2) changeBracket(g,true);
        if (scenario==3) p.at("inputBinding").failWrite=1;
        if (scenario==4) p.at("decoderRecord").failWrite=1;
        change(h,key);
        if (scenario==2) change(h,"linkedGamma");
        if (scenario==1 || scenario==2) {
            require(p.at("publicationUnsafe").value==Value(1),"early switch recovery");
            changeBracket(g,false);
        }
        syncIfRequested(h);
        require(h.source.fetched==reads,"switch recovery fetched Source");
        if (scenario>=2) {
            require(p.at("publicationUnsafe").value==Value(1) && g.payload()==grade,
                    "ambiguous or failed switch released protection");
            g.warning();
            if (scenario>=3) {
                change(h,"resumeDelivery");
                require(p.at("publicationUnsafe").value==Value(0) && g.payload()==grade &&
                        p.at(key).value==Value(1),"could not resume the verified prior grade");
            }
        } else {
            require(p.at("publicationUnsafe").value==Value(0) && g.payload()==off && g.picture()==expected,
                    "delayed switch-off disagrees with direct edit");
            g.reopen();
            require(g.payload()==off && g.picture()==expected,"reopen lost delayed switch-off");
        }
    }
}

void manualReversalAfterReset()
{
    using namespace cineprint;
    for (const std::string action:{"resetLocks","setup","selectFilmkorn"}) {
        TransitionGrade g(192,128);
        selectFreshInput(g,false);
        g.edit("filmPolarity",1);
        std::fill(g.source.begin(),g.source.end(),RGBA{.375f,.25f,.125f,1});
        g.edit("reversalStops",1.);
        g.edit("reversalMono",1);
        const auto expected=g.picture();
        require(expected.front()==RGBA{.5f,.5f,.5f,1},"manual Reversal controls");
        if (action=="setup") g.edit("setup",std::string{"New optics"});
        else change(g.host,action.c_str());
        const auto record=CalibrationRecord::deserialize(decodeFlatState(g.payload()));
        require(record.film && record.film->reversalMono && record.film->reversalTrim==1 &&
                !record.film->negative && record.film->trim==0 && !record.film->black && !record.film->white,
                "reset discarded manual Reversal controls");
        if (action=="selectFilmkorn") {
            require(record.signal.kind==ScannerKind::Filmkorn,"scanner change rejected");
            change(g.host,"selectCustom");
        }
        if (action=="setup") require(record.signal.label=="New optics","setup change rejected");
        require(g.picture()==expected,"reset changed manual Reversal output");
        g.reopen();
        require(g.picture()==expected,"reopen changed manual Reversal output");
    }
}

void setupActions(bool downgrade)
{
    using namespace cineprint;
    Instance host(false);
    populate(host); populateDecoder(host);
    auto& p=host.parameters;
    auto value=[&](const char* key)->Value& { return p.at(key).value; };
    auto text=[&](const char* key){return std::get<std::string>(value(key));};
    auto visible=[&](const char* key){return p.at(key).properties.at(kOfxParamPropSecret).at(0)==Value(0);};
    auto edit=[&](const char* key,Value v) {value(key)=std::move(v); change(host,key);};
    auto open=[&]{ require(action(host,kOfxActionCreateInstance)==kOfxStatOK,"open setup"); };
    auto close=[&]{ require(action(host,kOfxActionDestroyInstance)==kOfxStatOK,"close setup"); };
    auto reopen=[&]{ close(); open(); };
    auto picture=[&](bool warning) {
        const auto bytes=value("decoderRecord");
        require(render(host,full)==kOfxStatOK,"render setup");
        verify(host,warning);
        require(value("decoderRecord")==bytes,"render mutated scanner setup");
    };
    auto processed=[&] {
        const auto bytes=text("decoderRecord");
        require(render(host,full)==kOfxStatOK,"render scanner");
        const auto saved=CalibrationRecord::deserialize(decodeFlatState(bytes));
        const auto managed=saved.signal.kind==ScannerKind::Filmkorn;
        const double linear=(std::exp2(1./.07329248-7)-.0075)*.23185391;
        const auto encoded=[](double v){return (std::log2(v+.0075)+7)*.07329248;};
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
            RGBA p;
            std::memcpy(p.data(),host.output.buffer.address(x,y),16);
            const auto pad=managed && std::abs(x+.5-width*.5)>height*.5*507/380;
            for (int c=0;c<3;++c) {
                const auto want=pad ? 1. : encoded(managed ? linear : c==0 ? .5 : 1.);
                require(std::abs(p[c]-want)<1e-5,"wrong scanner pixel");
            }
            require(p[3]==sample(x,y)[3],"scanner alpha");
        }
        require(text("decoderRecord")==bytes,"scanner render changed setup");
    };
    auto group=[&](bool begin,bool user) {
        Properties args{{kOfxPropChangeReason,{std::string(user ? kOfxChangeUserEdited : kOfxChangePluginEdited)}}};
        auto status=action(host,begin ? kOfxActionBeginInstanceChanged : kOfxActionEndInstanceChanged,args);
        require(status==kOfxStatOK || status==kOfxStatReplyDefault,"scanner edit boundary");
    };
    const auto film=encodeFlatState(CalibrationRecord::select({ScannerKind::Filmkorn,"",{}}).serialize());
    const std::string matrix="1 upstream 0 0 0 matrix 0.5 0 0 0 1 0 0 0 1";
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(host,x,y,sample(x,y));
    value("nativeWidth")=value("nativeHeight")=value("scannerInput")=value("policy")=0;
    value("acquisition")=2;
    value("custom")=std::string("1 upstream 0 0 0 identity");
    if (downgrade) {
        value("scannerInput")=4; value("decoderRecord")=film; value("recordLocked")=1;
        open(); picture(true); close();
        require(text("decoderRecord")==film,"old build changed scanner record");
        const auto setup=CalibrationRecord::select({ScannerKind::Custom,"",{}});
        NativeReference ref{[](int,int){return Pixel{{.5f,.4f,.3f},1};},{},true};
        auto gate=setup.acquireGate(PreviewRequest::native({0,0,96,64}),ref,{},1,contentDigest("original"));
        const auto spatial=encodeFlatState(gate.serialize());
        value("scannerInput")=2; value("decoderRecord")=spatial; value("flatEnabled")=1; value("policy")=1;
        open(); picture(true); close();
        require(text("decoderRecord")==spatial,"old build changed spatial record");
        const auto roll=gate.measureFilm(FilmAction::MarkedBase,
            {PreviewRequest::native({0,0,96,64}),ref,{},2,contentDigest("marked")},Rectangle{5,5,21,21});
        const auto measured=encodeFlatState(roll.serialize());
        value("decoderRecord")=measured;
        open(); picture(true); close();
        require(text("decoderRecord")==measured,"old build changed film record");
        const auto blank=encodeFlatState(setup.acquireBlankNegative(
            {PreviewRequest::native({0,0,96,64}),ref,{},1,contentDigest("original")}).serialize());
        value("decoderRecord")=blank;
        open(); picture(true); close();
        require(text("decoderRecord")==blank,"old build changed blank reference");
        std::cout<<"Older bundle returned a full-frame diagnostic and preserved the record.\n";
        return;
    }
    open();
    auto noSizes=[&] {
        for (auto k:{"scannerPreset","acquisition","nativeWidth","nativeHeight","detectCustom",
                     "detectFilmkorn","scanSize","confirmSize","cancelSize","scannerGuide"})
            require(!visible(k),"unexpected capture control");
        require(visible("selectFilmkorn") && visible("selectCustom"),"missing scanner choice");
    };
    noSizes(); picture(false);
    require(text("decoderRecord").empty() && text("status")=="Select a scanner first","default scanner selected");
    const auto initialReads=host.source.fetched;
    change(host,"detectFilmkorn"); change(host,"confirmSize");
    edit("scannerPreset",1); edit("scannerInput",4);
    require(text("decoderRecord").empty() && !visible("confirmSize") && value("scannerPreset")==Value(0),
            "hidden size edit created a legacy setup");
    host.cancel=true; change(host,"selectFilmkorn"); host.cancel=false;
    require(text("decoderRecord").empty() && value("recordLocked")==Value(0),"cancelled selection");
    for (auto key:{"inputBinding","scannerInput","decoderRecord","recordLocked","publicationUnsafe"})
        p.at(key).notify=[&,key]{change(host,key);};
    group(true,true); change(host,"selectFilmkorn"); group(false,true);
    require(text("decoderRecord")==film && value("scannerInput")==Value(4) && value("recordLocked")==Value(1),
            "Filmkorn selection");
    noSizes();
    change(host,"detectCustom");
    require(host.source.fetched==initialReads && text("decoderRecord")==film,"setup fetched a reference");
    change(host,"analyzeAgain");
    require(host.source.fetched>initialReads && text("decoderRecord")==film,"invalid film reference accepted");
    processed(); reopen(); noSizes();
    require(text("status").find("Filmkorn Raw Scanner")==0 && !visible("customInput"),"saved scanner label");
    const auto binding=text("inputBinding");
    for (auto key:{"scannerInput","policy","inputBinding","decoderRecord","recordLocked","publicationUnsafe"})
        for (bool after:{false,true}) {
            (after?p.at(key).failWrite:p.at(key).refuseWrite)=1;
            change(host,"selectCustom");
            require(text("decoderRecord")==film && text("inputBinding")==binding &&
                    value("recordLocked")==Value(1) && value("policy")==Value(0) &&
                    value("scannerInput")==Value(4) && value("publicationUnsafe")==Value(0),"scanner write rollback");
            reopen();
        }
    p.at("decoderRecord").notify=[&]{host.cancel=true; change(host,"selectFilmkorn");};
    change(host,"selectCustom"); host.cancel=false; p.at("decoderRecord").notify={};
    require(text("decoderRecord")==film && text("inputBinding")==binding,"late cancellation");
    for (bool nameFirst:{false,true}) {
        change(host,"selectCustom"); noSizes();
        require(visible("customInput") && !visible("custom") && value("policy")==Value(1),"Custom defaults");
        const auto prior=text("decoderRecord");
        edit("customInput",1);
        edit("custom",std::string("1 upstream 0 0 0 matrix 1"));
        if (nameFirst) edit("setup",std::string("Camera"));
        else edit("custom",matrix);
        require(text("decoderRecord")==prior && visible("custom"),"incomplete matrix overwrote setup");
        reopen(); change(host,"selectCustom");
        require(visible("custom") && value("customInput")==Value(1) && text("decoderRecord")==prior,"draft lost on reopen");
        change(host,"selectFilmkorn");
        require(!visible("customInput") && value("scannerInput")==Value(4),"could not leave draft");
        change(host,"selectCustom"); reopen();
        require(visible("custom") && value("customInput")==Value(1) &&
                text("status").find("Finish")!=std::string::npos,"lost pending matrix after scanner change");
        if (nameFirst) edit("custom",matrix);
        else edit("setup",std::string("Camera"));
        const auto completed=text("decoderRecord");
        const auto expected=CalibrationRecord::select({ScannerKind::Custom,"Camera",matrix});
        require(completed==encodeFlatState(expected.serialize()) && value("scannerInput")==Value(3),"custom matrix order");
        reopen(); processed();
        edit("custom",std::string("bad"));
        picture(true);
        require(text("decoderRecord")==completed && visible("custom"),"invalid replacement");
        edit("custom",matrix);
        edit("outputTransfer",1);
        require(CalibrationRecord::deserialize(decodeFlatState(text("decoderRecord"))).output==PositiveOutput::Linear,
                "saved output");
        edit("outputTransfer",0);
        change(host,"resetLocks");
        require(text("decoderRecord")==completed,"reset migrated family");
        edit("customInput",0); edit("setup",std::string{}); change(host,"selectFilmkorn");
        require(text("decoderRecord")==film,"switch back changed Filmkorn setup");
    }
    for (auto k:{"inputBinding","decoderRecord","recordLocked","scannerInput","policy","setup","customInput"}) {
        const auto original=value(k);
        if (std::holds_alternative<std::string>(original)) value(k)=std::string("partial");
        else value(k)=int(std::get<int>(original)==0);
        reopen(); picture(true);
        require(text("status").find("Filmkorn Raw Scanner")==std::string::npos,"partial restore looked valid");
        value(k)=original; reopen();
        require(text("status").find("Filmkorn Raw Scanner")==0,"complete restore failed");
    }
    const auto completeBinding=text("inputBinding");
    group(true,false);
    value("inputBinding")=std::string{};
    change(host,"inputBinding");
    group(false,false); syncIfRequested(host);
    require(value("publicationUnsafe")==Value(1),"split restore left unguarded");
    change(host,"resumeDelivery");
    require(value("publicationUnsafe")==Value(1),"incomplete restore accepted");
    // Restore the binding from the matching controls, including the last matrix draft.
    value("inputBinding")=completeBinding;
    change(host,"inputBinding"); change(host,"resumeDelivery");
    require(value("publicationUnsafe")==Value(0) && text("status").find("Filmkorn Raw Scanner")==0,
            "verified scanner restore stayed blocked");
    processed();
    auto saved=p;
    change(host,"selectCustom");
    auto custom=p;
    for (const auto* restore:{&saved,&custom}) {
        group(true,false);
        for (auto key:{"scannerInput","policy","inputBinding","decoderRecord","recordLocked"}) {
            value(key)=restore->at(key).value;
            change(host,key);
        }
        group(false,false); syncIfRequested(host);
        require(value("decoderRecord")==restore->at("decoderRecord").value && value("publicationUnsafe")==Value(0) &&
                visible("customInput")== (value("scannerInput")==Value(2)),"grouped history");
    }
    savedV7(host);
    value("inputBinding")=std::string{}; value("scannerInput")=0;
    reopen();
    require(!visible("captureBlank") && !visible("manualBlank") && !visible("selectCustom") && visible("scannerPreset"),"legacy menu unavailable");
    const auto redraw=[&](const auto& controls,const char* key) {
        const auto& props=controls.at(key).properties;
        const auto it=props.find(kOfxParamPropEvaluateOnChange);
        return it==props.end() || it->second.at(0)==Value(1);
    };
    require(redraw(p,"brightness") && redraw(p,"reversalStops"),
            "legacy brightness redraw changed");
    const auto legacy=text("decoderRecord");
    change(host,"selectCustom");
    require(text("decoderRecord")==legacy,"new action migrated legacy record");
    close();
    TransitionGrade g(192,128);
    auto& h=g.host;
    auto& params=h.parameters;
    selectFreshInput(g,false);
    // Studio installs the saved values before notifying the effect. The next
    // edit can arrive before Studio asks the effect to sync its private data.
    const auto history=[&](const auto& saved,std::initializer_list<const char*> names) {
        Properties args{{kOfxPropChangeReason,{std::string{kOfxChangeUserEdited}}}};
        for (auto k:names) params.at(k).value=saved.at(k).value;
        const auto reads=h.source.fetched;
        const auto boundary=[&](const char* command) {
            const auto result=action(h,command,args);
            require(result==kOfxStatOK || result==kOfxStatReplyDefault,"history notification");
        };
        boundary(kOfxActionBeginInstanceChanged);
        for (auto k:names) change(h,k);
        boundary(kOfxActionEndInstanceChanged);
        require(h.source.fetched==reads && g.payload()==std::get<std::string>(saved.at("decoderRecord").value) &&
                params.at("publicationUnsafe").value==Value(0),"history altered calibration");
    };
    const auto blank=g.payload();
    auto current=[&] { return CalibrationRecord::deserialize(decodeFlatState(g.payload())); };
    require(g.picture()==g.source,"linear scanner");
    auto props=h.source.props;
    h.source.props[kOfxImageEffectPropRenderQualityDraft]={1};
    change(h,"captureFlat");
    h.source.props=props;
    require(g.payload()==blank,"draft published");
    h.source.nextFetch=[&]{g.edit("outputTransfer",0);};
    change(h,"captureFlat");
    require(current().output==PositiveOutput::Intermediate && !current().gate(),"nested edit lost");
    g.edit("outputTransfer",1);
    params.at("decoderRecord").failWrite=1;
    change(h,"captureFlat");
    require(g.payload()==blank && params.at("flatEnabled").value==Value(0),"gate publication rollback");
    change(h,"captureFlat");
    require(current().enabled && current().gate() && current().frame.across==3,"automatic gate");
    require(current().references.at(0).quality.fullPlayback==Evidence::Unknown &&
            current().references.at(0).quality.nonDraft==Evidence::Unknown,"absent quality promoted");
    const auto enabled=params;
    g.edit("flatEnabled",0);
    const auto disabled=params;
    for (const auto* grade:{&enabled,&disabled,&enabled})
        history(*grade,{"flatEnabled","decoderRecord","inputBinding"});
    auto first=g.payload();
    g.reopen();
    require(g.picture()==g.source && first==g.payload(),"gate reopen");
    g.edit("filmPolarity",1);
    change(h,"matchGate");
    require(g.picture().front()==RGBA{1,1,1,1},"gate normalization");
    g.edit("flatMode",1);
    require(g.picture()==g.source,"brightness normalization suspension");
    g.edit("flatMode",0);
    g.edit("flatEnabled",0);
    require(g.picture()==g.source,"bypass normalization suspension");
    g.edit("flatEnabled",1);
    require(g.picture().front()==RGBA{1,1,1,1},"gate normalization restore");
    change(h,"resetLocks");
    require(!current().gate(),"gate reset");
    change(h,"usePrevious");
    require(current().gate() && current().matchedGate.empty(),"previous correction or stale normalization");
    change(h,"selectGate");
    g.edit("flatLeft",8);g.edit("flatRight",160);g.edit("flatTop",10);g.edit("flatBottom",100);
    require(params.at("manualFlat").properties.at(kOfxPropLabel).at(0)==Value(std::string("Use this area")) &&
            std::get<std::string>(params.at("gateDrawing").value).find("Area selected.")==0,"empty gate guidance");
    change(h,"manualFlat");
    require(current().references.at(0).origin==ReferenceOrigin::Marked && current().references[0].support.top==10,
            "marked correction");
    g.edit("showGateArea",1);
    require(g.picture()==g.source,"overlay altered delivery");
    const auto valid=g.payload();
    const auto path=std::filesystem::current_path() /
        std::filesystem::u8path(u8"Überprüfung 東京-"+std::to_string(std::random_device{}())+".fkc");
    g.edit("profilePath",path.u8string());
    change(h,"saveFlat");
    require(readFlatProfileFile(path)==current().correction(),"correction export");
    change(h,"resetLocks");
    change(h,"useProfile");
    require(g.payload()==valid,"correction import");
    std::filesystem::remove(path);
    change(h,"useProfile");
    require(g.payload()==valid,"missing file erased gate");
    h.source.nextFetch=[&]{h.cancel=true;};
    change(h,"captureFlat"); h.cancel=false;
    require(g.payload()==valid && params.at("publicationUnsafe").value==Value(0),"gate cancellation");
    std::fill(g.source.begin(),g.source.end(),RGBA{0,0,0,1});
    change(h,"captureFlat");
    require(g.payload()==valid,"weak replacement erased gate");
    change(h,"forgetPrevious");
    require(g.payload()==valid,"forgot embedded gate");
    change(h,"resetLocks");
    g.edit("filmPolarity",0);
    g.edit("filmResponse",1);
    auto fill=[&](float v){std::fill(g.source.begin(),g.source.end(),RGBA{v,v,v,1});};
    fill(.5f);
    change(h,"selectPicture");
    g.edit("pictureLeft",10);g.edit("pictureTop",10);g.edit("pictureRight",180);g.edit("pictureBottom",110);
    change(h,"usePicture");
    g.reopen();
    require(current().film && current().film->statistics && current().frame.source==FrameSource::Unresolved,
            "drawing inferred Custom framing");
    g.edit("negative",1);
    require(current().film && current().film->negative && current().film->pending(),"failed first enable lost intent");
    g.warning(); g.reopen(); g.warning();
    g.edit("negative",0);
    require(g.picture()==g.source,"disable pending");
    auto mark=[&](const char* start,const char* finish) {
        change(h,start);
        g.edit("baseLeft",10);g.edit("baseTop",10);g.edit("baseRight",40);g.edit("baseBottom",40);
        change(h,finish);
    };
    mark("selectBase","measureBase");
    require(current().effectiveBase()==RGB{.5f,.5f,.5f} && current().film->statistics &&
            current().frame.source==FrameSource::UnpaddedReference,"manual mask color and framing");
    for (int y=0;y<g.h;++y) for (int x=0;x<g.w;++x) {
        const float v=x<g.w/2?.05f:.4f;
        g.source[y*g.w+x]={v,v,v,1};
    }
    change(h,"selectPicture");
    g.edit("pictureLeft",10);g.edit("pictureTop",10);g.edit("pictureRight",180);g.edit("pictureBottom",110);
    change(h,"usePicture");
    require(current().film->statistics.has_value(),"statistics area lost");
    g.edit("negative",1);
    require(current().film->negative && !current().film->pending(),"retry failed");
    auto positive=g.picture();
    const auto anchor=current().film->anchor;
    require(std::abs(positive.front()[0]-9*std::exp2(anchor))<1e-5,"negative response");
    auto locked=g.payload();
    g.reopen();
    require(g.picture()==positive && locked==g.payload(),"film changed on reopen");
    const auto original=params;
    // A redraw requested by the slider can arrive before the change callback.
    // The record is still the previous grade at that point.
    require(!redraw(params,"brightness") && !redraw(params,"reversalStops") && redraw(params,"decoderRecord"),
            "brightness requested a render before publication");
    for (double trim:{-.75,.125,.625,0.}) {
        const auto before=g.payload();
        g.edit("brightness",trim);
        require(before!=g.payload() && std::abs(g.picture().front()[0]-positive.front()[0]*std::exp2(trim))<1e-5,
                "brightness scrub did not publish the requested grade");
    }
    require(g.payload()==locked,"brightness scrub changed calibration");
    g.edit("brightness",.5);
    const auto brighter=params;
    for (const auto* grade:{&original,&brighter,&original})
        history(*grade,{"brightness","rollStops","decoderRecord","inputBinding"});
    g.edit("negative",0);
    require(!current().film->negative && params.at("publicationUnsafe").value==Value(0),"edit after Redo");
    history(original,{"negative","decoderRecord","inputBinding"});
    change(h,"selectBase");
    const auto drawing=params;
    require(drawing.at("viewerRectangle").value==Value(2),"missing mask drawing");
    g.edit("baseLeft",10);g.edit("baseTop",10);g.edit("baseRight",40);g.edit("baseBottom",40);
    change(h,"measureBase");
    const auto measured=params;
    require(g.payload()!=locked,"measurement fixture did not change");
    history(drawing,{"viewerRectangle","decoderRecord","inputBinding"});
    require(g.picture()==positive,"Undo changed the original film pixels");
    history(measured,{"viewerRectangle","decoderRecord","inputBinding"});
    history(original,{"viewerRectangle","decoderRecord","inputBinding"});
    g.edit("brightness",1.);
    require(std::abs(g.picture().front()[0]-2*positive.front()[0])<1e-5,"brightness trim");
    change(h,"recalculateBrightness");
    require(current().film->trim==0 && g.picture()==positive,"anchor edit");
    fill(.2f); locked=g.payload();
    change(h,"recalculateBrightness");
    require(g.payload()==locked,"featureless frame replaced anchor");
    g.edit("filmPolarity",1);
    require(!current().film->negative && g.picture()==g.source,"reversal inherited negative");
    const auto noPoints=params;
    mark("markLevel","markedBlack");
    const auto black=params;
    fill(.7f); mark("markLevel","markedWhite");
    const auto levels=params;
    for (const auto* grade:{&black,&noPoints,&black,&levels})
        history(*grade,{"decoderRecord","inputBinding"});
    require(current().film->black && current().film->white && std::abs(g.picture().front()[0]-1)<1e-6,
            "reversal measurements");
    fill(.1f); locked=g.payload(); mark("markLevel","markedWhite");
    require(g.payload()==locked && std::abs(g.picture().front()[0]+.2f)<1e-6,"invalid white replaced prior levels");
    change(h,"compareLevels");
    require(g.picture()==g.source,"point bypass");
    g.edit("filmPolarity",0);
    g.edit("negative",1);
    require(current().film->anchor==anchor && current().film->negative,"lost negative locks");
    auto& mirror=params.at("brightness").value;
    mirror=1.; g.reopen(); g.warning(); mirror=0.; g.reopen();
    require(g.picture().front()[0]>0 && current().film->anchor==anchor,"film controls recovery");
    delayedSetupSwitchOff();
    manualReversalAfterReset();
    blankNegativeActions();
    freshFilmActions([](TransitionGrade&){});
    resizedRollActions([](TransitionGrade&){});
    std::cout<<"Scanner selection, drafts, history, rollback and delivery guards passed.\n";
}
