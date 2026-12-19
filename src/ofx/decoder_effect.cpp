// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#ifdef FILMKORN_WINDOWS_GPU
#include "renderer.hpp"
#endif
#ifdef FILMKORN_METAL
#include "metal_images.hpp"
#endif
#ifdef FILMKORN_TEST_DECODER_TRANSPORT
#include "decoder_transport.hpp"
#endif
#include "calibration_state.hpp"
#include <ofxMessage.h>
#include "decoder.hpp"
#include "calibration_record.hpp"
#include "previous_correction.hpp"
#include "rectangle_overlay.hpp"
#include "scanner_input.hpp"
#include "window.hpp"
#include <algorithm>
#include <exception>
#include <memory>
#include <set>
#include <variant>
#include <sstream>
#include <iomanip>
#include <utility>

namespace {
using namespace cineprint;
using namespace OFX;

// Legacy records use the hidden input and acquisition slots.
// Input 1 belonged to the retired linear presets. Never reinterpret it.
constexpr int nativeInput=2, matrixInput=3, managedInput=4;
struct ScannerSelection {
    int input;
    Acquisition capture;
};
constexpr std::array<ScannerSelection,4> scannerSelections{{
    {0,Acquisition::Other}, {managedInput,Acquisition::Filmkorn4K12},
    {managedInput,Acquisition::Filmkorn2K12}, {nativeInput,Acquisition::Other}
}};
int scannerPreset(int input,Acquisition capture)
{
    if (input==nativeInput || input==matrixInput) return 3;
    for (size_t i=1;i<scannerSelections.size();++i)
        if (scannerSelections[i].input==input && scannerSelections[i].capture==capture) return int(i);
    return 0;
}

constexpr double startingBrightness=-3.5;
// Include the complete SHA-256 line for both single- and double-digit headers.
bool independentRecord(const std::string& bytes) {
    static const auto prefix=encodeFlatState(CalibrationRecord::header);
    return bytes.compare(0,prefix.size(),prefix)==0;
}
bool selectionAction(const std::string& name) {
    return name=="selectFilmkorn" || name=="selectCustom";
}
bool extendedRecord(const std::string& bytes) {
    static const auto v10=encodeFlatState("FILMKORN_DECODER 10\n");
    return bytes.compare(0,v10.size(),v10)==0 || independentRecord(bytes);
}
std::string recordIdentity(const std::string& bytes) {
    constexpr auto header=std::string_view("FILMKORN_DECODER 6\n").size();
    return bytes.substr(0,2*(header+extendedRecord(bytes)+65));
}
constexpr const char* fullResolution="Choose Playback → Timeline Playback Resolution → Full.";
constexpr std::array<const char*,3> drawGuides{"gateDrawing","baseDrawing","pictureDrawing"};
struct Regions {
    static constexpr std::array<std::array<const char*,4>,3> names{{
        {"flatLeft","flatTop","flatRight","flatBottom"},
        {"baseLeft","baseTop","baseRight","baseBottom"},
        {"pictureLeft","pictureTop","pictureRight","pictureBottom"}}};
    static constexpr std::array<bool,3> fullDefault{};
    static void flatSelected(ImageEffect&,double,OfxPointI);
    static std::optional<std::array<double,4>> savedGate(ImageEffect&,double,OfxPointI);
};

bool gateDrawing(ImageEffect&,double,OfxPointI);
bool nativeDrawing(ImageEffect& effect,double time,OfxPointI size)
{
    std::string binding;
    effect.fetchStringParam("inputBinding")->getValueAtTime(time,binding);
    if (!binding.empty()) return gateDrawing(effect,time,size);
    int preset;
    effect.fetchChoiceParam("acquisition")->getValueAtTime(time,preset);
    const auto capture=nativeCapture(static_cast<Acquisition>(preset));
    const auto w=capture ? capture->width : effect.fetchIntParam("nativeWidth")->getValueAtTime(time);
    const auto h=capture ? capture->height : effect.fetchIntParam("nativeHeight")->getValueAtTime(time);
    return size.x==w && size.y==h;
}

Geometry extent(double left,double bottom,double right,double top)
{
    if (!validCaptureExtent(left,bottom,right,top))
        throw std::invalid_argument("Use a full scan up to 24 MP and 8192 per side, without cropping before Decoder.");
    return {0,0,int(right),int(top)};
}

template<class Rect> Geometry extent(Rect r) { return extent(r.x1,r.y1,r.x2,r.y2); }

Buffer pixels(Image& image)
{
    if (image.getPixelDepth()!=eBitDepthFloat || image.getPixelComponents()!=ePixelComponentRGBA)
        throw std::invalid_argument("Decoder requires float RGBA");
    return {image.getPixelData(),image.getBounds(),image.getRowBytes()};
}

Pixel readPixel(Buffer source,int x,int y)
{
    const auto p=source.pixel(x,y);
    return {{p[0],p[1],p[2]},p[3]};
}

class DecoderEffect : public ImageEffect {
public:
    explicit DecoderEffect(OfxImageEffectHandle h) : ImageEffect(h),
        source_(fetchClip(kOfxImageEffectSimpleSourceClipName)), output_(fetchClip(kOfxImageEffectOutputClipName)),
        record_(fetchStringParam("decoderRecord")), marked_(fetchBooleanParam("recordLocked")),
        status_(fetchStringParam("status"))
    {
        // The SDK lazily inserts fetched parameters in an unprotected map.
        // Resolve may run a render while the user is drawing a rectangle.
        for (auto key:{"setup","custom","profilePath","baseProvenance","inputBinding"}) fetchStringParam(key);
        for (auto key:{"filmPolarity","scannerInput","customInput","acquisition","flatMode","policy","outputTransfer","curve","filmType","viewerRectangle","scannerPreset","filmResponse","viewChoice"})
            fetchChoiceParam(key);
        for (auto key:{"showGateArea","scannerWB","reversalMono","referenceVerified","referenceView","channelResponse","flatEnabled","negative"}) fetchBooleanParam(key);
        for (auto key:{"reversalStops","rollStops","exposure","brightness","linkedGamma","minTransmission"}) fetchDoubleParam(key);
        for (auto key:{"gamma","monoWeights","numericBase"})
            for (auto c:{"R","G","B"}) fetchDoubleParam(std::string(key)+c);
        for (auto& region:Regions::names) for (auto key:region) fetchIntParam(key);
        fetchBooleanParam("publicationUnsafe");
        fetchStringParam("initializationDiagnostic");
        fetchIntParam("nativeWidth"); fetchIntParam("nativeHeight");
        const auto* effects=static_cast<const OfxImageEffectSuiteV1*>(fetchSuite(kOfxImageEffectSuite,1));
        const auto* params=static_cast<const OfxParameterSuiteV1*>(fetchSuite(kOfxParameterSuite,1));
        OfxParamSetHandle set;
        OfxPropertySetHandle props;
        throwSuiteStatusException(effects->getParamSet(h,&set));
        throwSuiteStatusException(params->paramSetGetPropertySet(set,&props));
        syncProperties_.propSetHandle(props);
        messages_=static_cast<const OfxMessageSuiteV2*>(fetchSuite(kOfxMessageSuite,2,true));
        if (flag("publicationUnsafe",0)) guard_=RequiresValidation{}; // Inherited prohibition.
        updateInspector(0);
    }

    void beginEdit() override
    {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        // The host may open the inspector after restoring a grade. Request a
        // permitted value-writing action, including when no render has occurred.
        requestSync();
    }

    void requestSync()
    {
        renderStatusDirty_=true;
        syncProperties_.propSetInt(kOfxPropParamSetNeedsSyncing,1,false);
    }

    void updateInspector(double time)
    {
        // A host can notify synchronously when inspector mirrors are updated
        // during create or sync, outside the user-edit recursion scope.
        const bool previous=publishing_;
        struct RestoreFlag { bool& flag; bool value; ~RestoreFlag() { flag=value; } } restore{publishing_,previous};
        publishing_=true;
        try { refresh(time); }
        catch (const OFX::Exception::Suite& e) { requestSync(); inspectorError("",e.what()); }
        catch (const std::exception& e) { inspectorError("",e.what()); }
    }

    void syncPrivateData() override
    {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        if (publishing_ || changeDepth_) return;
        if (auto* split=std::get_if<HostEdit>(&guard_)) reconcile(split->before.time,{});
        else if (locallyProtected()) reconcile(0,{});
        if (renderStatusDirty_) updateInspector(0);
    }

    void beginChanged(InstanceChangeReason) override
    {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        ++changeDepth_;
    }

    using Edits=std::set<std::string>;

    void endChanged(InstanceChangeReason) override
    {
        std::unique_lock<std::recursive_mutex> lock(edits_);
        if (!changeDepth_ || --changeDepth_) return;
        auto group=std::exchange(settingsGroup_,{});
        if (group.edit && !locallyProtected()) {
            const auto time=group.edit->time;
            // A replacement is already the host's decision. Never publish over
            // it, even when its record notification was late or omitted.
            try {
                const auto bytes=string("decoderRecord",time);
                if (group.restore || ((cached_ || independentRecord(encoded_)) && bytes!=encoded_ && modernRecord(bytes))) {
                    const bool marker=flag("recordLocked",time);
                    const bool setup=setupFamily(bytes,marker,time);
                    if ((setup || group.fields.count("negative") || group.fields.count("filmPolarity") ||
                         (modernRecord(bytes) && snapshot(time)->settings().input)) &&
                        !coherentEnvelope(bytes,marker,time)) protect();
                    // Studio can send another edit before SyncPrivateData. Only
                    // a complete restore can supply rollback values for that edit.
                    if (setup && !deliveryProtected(time)) updateInspector(time);
                    else requestSync();
                } else if (!group.fields.empty()) {
                    // A Scanner echo must not take priority over a real edit.
                    // Both Custom transforms share the same visible preset.
                    if (group.fields.size()>1 && group.fields.count("scannerPreset")) {
                        const int preset=choice("scannerPreset",time);
                        const auto capture=static_cast<Acquisition>(choice("acquisition",time));
                        if (!preset || preset==scannerPreset(choice("scannerInput",time),capture))
                            group.fields.erase("scannerPreset");
                    }
                    // Perform one transaction, including any dependent UI work.
                    auto action=*group.fields.begin();
                    for (auto key:{"scannerPreset","customInput","filmPolarity","negative","flatMode","flatEnabled"})
                        if (group.fields.count(key)) { action=key; break; }
                    processChange(*group.edit,action,lock,group.fields);
                } else requestSync();
            } catch (...) { protect(); throw; }
        }
        if (!pendingChange_) return;
        auto pending=std::move(*pendingChange_);
        pendingChange_.reset();
        reconcile(pending.time,pending.name);
    }

    // Only a group containing one distinct relevant edit may claim that edit.
    // A guard acknowledgment contributes neither a command nor an edit.
    void observeChange(double time,const std::string& name)
    {
        if (!changeDepth_) { reconcile(time,name); return; }
        if (!pendingChange_) pendingChange_=PendingChange{time,name};
        else {
            auto& pending=*pendingChange_;
            if (pending.time!=time || (!name.empty() && !pending.name.empty() && pending.name!=name))
                pending.name="mixed";
            else if (!name.empty()) pending.name=name;
            pending.time=time;
        }
    }

    void changedClip(const InstanceChangedArgs& args,const std::string&) override
    {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        ++generation_;
        candidate_.reset();
        drawing_.reset();
        if (std::holds_alternative<HostEdit>(guard_)) protect(); // The source for the pending edit changed.
        invalidateRenderFeedback();
        updateInspector(args.time);
    }

    void changedParam(const InstanceChangedArgs& args,const std::string& name) override
    {
        std::unique_lock<std::recursive_mutex> lock(edits_);
        processChange(args,name,lock);
    }

    void processChange(const InstanceChangedArgs& args,const std::string& name,
                       std::unique_lock<std::recursive_mutex>& lock,Edits edits={})
    {
        // Hosts can synchronously re-enter for each setter, including with a
        // user-edit reason. Other instances and concurrent edits still proceed.
        static thread_local DecoderEffect* writer=nullptr;
        if (writer==this || publishing_) return;
        struct ActionScope {
            DecoderEffect*& slot;
            DecoderEffect* previous;
            ~ActionScope() { slot=previous; }
        } scope{writer,writer};
        writer=this;
        if (name=="showGateArea") return;
        // Some hosts report overlay edges as plug-in edits.
        if (drawing_ && drawing_->area==1 && args.reason==eChangePluginEdit &&
            name.rfind("flat",0)==0 && choice("viewerRectangle",args.time)==1 &&
            drawing_->binding==string("inputBinding",args.time)) {
            for (auto edge:Regions::names[0]) if (name==edge) {
                ++generation_;
                if (spatial_) showFlatArea(args.time,*spatial_);
                return;
            }
        }
        if ((name=="gateDrawing" || name=="baseDrawing") && args.reason==eChangeUserEdit && !string("inputBinding",args.time).empty()) {
            updateInspector(args.time);
            return;
        }
        if ((name=="scanSize" || name=="status" || name=="lastError") && args.reason==eChangeUserEdit) {
            if (name=="lastError") {
                publishing_=true;
                try { fetchStringParam("lastError")->setValue(lastDiagnostic_); }
                catch (...) { publishing_=false; throw; }
                publishing_=false;
            } else updateInspector(args.time);
            return;
        }
        if (name=="publicationUnsafe") {
            ++generation_;
            if (!locallyProtected() && flag("publicationUnsafe",args.time)) guard_=RequiresValidation{};
            if (locallyProtected()) observeChange(args.time,{});
            return;
        }
        if (name=="gateDrawing" || name=="baseDrawing" || name=="scanSize" || name=="wbStatus" || name=="pointStatus" || name=="blackStatus" || name=="whiteStatus" || name=="levelDrawing" ||
            name=="wbDetails" || name=="blackDetails" || name=="whiteDetails" ||
            name=="initializationDiagnostic" || name=="status" || name=="flatStatus" || name=="baseStatus" || name=="pictureStatus" || name=="lastError") return;
        ++generation_;
        const auto actionGeneration=generation_;
        if (name!="confirmSize" && candidate_) {
            candidate_.reset();
            requestSync();
        }
        if (affectsSettings(name) || name=="decoderRecord" || name=="recordLocked" || name=="referenceView")
            invalidateRenderFeedback();
        if (name=="resumeDelivery" && args.reason!=eChangeUserEdit) return;
        if ((locallyProtected() && name!="resetLocks") || name=="resumeDelivery") {
            observeChange(args.time,name);
            return;
        }
        // Undo can report the hidden drawing selector before the record.
        // Restoring that selector must never start a measurement.
        const bool record=name=="decoderRecord" || name=="recordLocked" || name=="inputBinding" ||
            (name=="viewerRectangle" && independentRecord(encoded_));
        // A standalone external switch-off is an established host bypass.
        // It cannot authorize a different record or survive a reopen.
        if (record || name=="filmPolarity" || name=="negative") externalBypass_.reset();
        if (name=="negative" && args.reason==eChangePluginEdit && !settingsGroup_.edit && !flag("negative",args.time))
            externalBypass_=cached_;
        const bool control=selectionAction(name) || affectsSettings(name) || name=="scannerPreset" || name=="filmResponse" ||
            name=="brightness" || name=="exposure";
        if (changeDepth_ && (record || control || settingsGroup_.edit)) {
            auto& group=settingsGroup_;
            // Only a genuine first acquisition needs the current frame here.
            // A calibrated toggle waits for the rest of the host's changes.
            const bool acquire=name=="negative" && !group.edit && args.reason==eChangeUserEdit &&
                cached_ && !cached_->settings().negative && !cached_->settings().reversal &&
                cached_->settings().input && cached_->processesFullCapture() &&
                (!baseReady(*cached_) || (cached_->supportsBrightnessAnchor() &&
                    cached_->brightnessOrigin()==DecoderState::BrightnessOrigin::Pending)) &&
                flag("negative",args.time) && !choice("filmPolarity",args.time) &&
                flag("recordLocked",args.time) && string("decoderRecord",args.time)==encoded_;
            if (!acquire) {
                group.restore|=record || (group.edit && group.edit->time!=args.time);
                if (control && args.reason==eChangeUserEdit) {
                    group.fields.insert(name);
                    group.edit=args;
                } else if (!group.edit) group.edit=args;
                if (group.restore || args.reason!=eChangeUserEdit) {
                    verifiedMirrors_.clear();
                    requestSync();
                }
                return;
            }
        }
        if (record) {
            verifiedMirrors_.clear();
            requestSync();
            return;
        }
        if (args.reason!=eChangeUserEdit) {
            // Undo or grade copying can replace several controls in host order.
            // Reverify their final values in sync before using them for rollback.
            if (verifiedMirrors_.count(name)) {
                verifiedMirrors_.clear();
                requestSync();
            }
            return;
        }
        std::optional<std::string> initialRecord;
        std::optional<bool> initialMarker;
        Mirrors prior;
        if (edits.empty()) edits.insert(name);
        Mirrors previousValues;
        bool priorEditVerified=false;
        bool firstEnable=false;
        bool startedProtected=false;
        bool committed=false;
        bool probingSize=false;
        bool setupPublication=false;
        std::optional<AcquisitionIdentity> borrowed;
        const auto ownsProposal=[&] {
            if (!lock.owns_lock()) {
                lock.lock();
                writer=this;
            }
            try {
                if (borrowed) {
                    const auto now=acquisitionIdentity(args.time);
                    if (now==*borrowed) return true;
                    // A nested scanner edit may already have verified its new controls.
                    if (independentRecord(now.record) && now.record!=borrowed->record &&
                        verifiedRecord_==now.record && verifiedMarker_==now.marker &&
                        verifiedMirrors_==now.controls && !now.localGuard && !now.hostGuard &&
                        coherentEnvelope(now.record,now.marker,args.time)) return false;
                    // A nested edit is still awaiting the outer End. It owns
                    // the decision on the unchanged record, never this fetch.
                    // A size probe writes nothing before the fetch. Cancellation
                    // alone must not treat an unchanged Custom draft as a torn
                    // delivery edit. Any changed host slot still needs recovery.
                    if (!(probingSize && now.sameSnapshot(*borrowed)) &&
                        (!settingsGroup_.edit || now.record!=borrowed->record || now.marker!=borrowed->marker))
                        relinquish(*borrowed,now,args.time);
                } else {
                    const auto bytes=string("decoderRecord",args.time);
                    const bool marker=flag("recordLocked",args.time);
                    if (generation_==actionGeneration && bytes==*initialRecord && marker==*initialMarker &&
                        !deliveryProtected(args.time)) return true;
                    if (!deliveryProtected(args.time) && !coherentEnvelope(bytes,marker,args.time)) protect();
                }
            } catch (...) { protect(); }
            verifiedMirrors_.clear();
            invalidateRenderFeedback();
            requestSync();
            return false;
        };
        const auto beginAcquisition=[&](const Slots* staged=nullptr) {
            // Derive the expected identity from the settings used for the proposal,
            // including only the host slots deliberately changed by this action.
            borrowed=AcquisitionIdentity{actionGeneration,args.time,firstEnable ? encoded_ : *initialRecord,
                firstEnable || *initialMarker,false,false,prior,referenceDrafts(args.time)};
            if (staged) {
                borrowed->controls.at("flatEnabled")=staged->flat;
                borrowed->controls.at("flatMode")=staged->mode;
            }
            if (!ownsProposal()) return false;
            writer=scope.previous; // Source fetch may dispatch a real host edit on this thread.
            lock.unlock();
            return true;
        };
        // Only final publication transfers ownership to the committed state.
        // First-enable intent is an intermediate, deliberately protected outcome.
        const auto commit=[&](const DecoderState& next,std::optional<bool> referenceView={},
                              int rectangle=0,bool reset=false,std::optional<FlatMode> selected={}) {
            publish(next,args.time,referenceView,rectangle,reset,selected);
            committed=true;
        };
        try {
            const double time=args.time;
            initialRecord=string("decoderRecord",time);
            initialMarker=flag("recordLocked",time);
            prior=mirrors(time);
            // Inspector snapshots are rollback evidence only.
            priorEditVerified=true;
            for (const auto& field:edits) if (prior.count(field)) {
                if (!verifiedMirrors_.count(field) || *initialRecord!=verifiedRecord_ || *initialMarker!=verifiedMarker_) {
                    priorEditVerified=false;
                    break;
                }
                previousValues.emplace(field,verifiedMirrors_.at(field));
            }
            if (initialRecord->empty() && !*initialMarker && edits.count("scannerInput") &&
                verifiedMirrors_.count("scannerInput") && !std::get<int>(verifiedMirrors_.at("scannerInput")))
                throw std::invalid_argument("Choose a scanner using the two input buttons.");
            if (setupFamily(*initialRecord,*initialMarker,time)) {
                const bool blank=name=="captureBlank" || name=="manualBlank";
                const bool capture=blank || name=="captureFlat" || name=="manualFlat";
                const bool draw=name=="drawBlank" || name=="replaceMask" || name=="selectGate" || name=="selectBase" || name=="markLevel" || name=="selectPicture";
                const bool estimate=name=="estimateAndEnable";
                const bool start=name=="startRoll" || estimate;
                const bool request=start || (edits.count("negative") && !edits.count("filmPolarity") && flag("negative",time));
                const auto setup=request && *initialMarker && independentRecord(*initialRecord) ?
                    setupSnapshot(*initialRecord) : nullptr;
                const bool initialize=setup && (!setup->film || setup->film->pending());
                const bool hasMask=setup && setup->film && setup->film->hasBase();
                const bool requested=setup && setup->film && setup->film->negative;
                if (start && (!initialize || requested || setup->reversal || estimate==hasMask))
                    throw std::invalid_argument("Check the saved mask and film type before enabling Negative.");

                std::optional<AcquiredFrame> inspected;
                std::exception_ptr readError;
                if (initialize && !requested && setup->hasFilmFlat() && !setup->reversal &&
                    (start || (hasMask && edits.size()==1))) {
                    // A direct switch edit has already changed the host control. Keep the
                    // verified off state coherent during the unlocked Source read.
                    auto off=prior;
                    off.at("negative")=false;
                    if (verifiedRecord_!=*initialRecord || !verifiedMarker_ || off!=verifiedMirrors_ ||
                        deliveryProtected(time) || abort())
                        throw std::invalid_argument("Restore the complete scanner setup before editing.");
                    if (!start) fetchBooleanParam("negative")->setValue(false);
                    prior=off;
                    if (mirrors(time)!=prior || !draftError(readSetup(*initialRecord,true,time)).empty())
                        throw std::invalid_argument("Finish the scanner settings and retry.");
                    if (!beginAcquisition()) return;
                    try { inspected=readFrame(time,args.renderScale,false); }
                    catch (...) { readError=std::current_exception(); }
                    if (!ownsProposal()) return;
                    borrowed.reset();
                    const auto* mask=setup->reference(ReferenceRole::FilmBase);
                    if (inspected && (setup->reference(ReferenceRole::Gate)->sourceDigest==inspected->identity ||
                        (mask && mask->origin==ReferenceOrigin::ClearFilm && mask->sourceDigest==inspected->identity))) {
                        refresh(time);
                        return;
                    }
                }
                if (initialize) {
                    // All other first requests still protect delivery if acquisition fails.
                    editSetup(time,*initialRecord,*initialMarker,prior,edits,actionGeneration,setupPublication,nullptr,true);
                    setupPublication=false;
                    initialRecord=string("decoderRecord",time);
                    initialMarker=true;
                    prior=mirrors(time);
                    previousValues.clear();
                    refresh(time);
                    if (readError) std::rethrow_exception(readError);
                }
                std::optional<FilmAction> measure;
                if (initialize) measure=FilmAction::Initialize;
                else if (name=="analyzeAgain") measure=FilmAction::Analyze;
                else if (name=="analyzeClear") measure=FilmAction::ClearFilm;
                else if (name=="measureBase") measure=FilmAction::MarkedBase;
                else if (name=="recalculateBrightness") measure=FilmAction::Brightness;
                else if (name=="useAverageFrame") measure=FilmAction::AverageFrame;
                else if (name=="suggestBlack" || name=="markedBlack") measure=FilmAction::Black;
                else if (name=="suggestWhite" || name=="markedWhite") measure=FilmAction::White;
                const bool load=name=="useProfile" || name=="usePrevious";
                std::optional<CalibrationRecord> proposal;
                if (name=="profilePath" || name.rfind("numericBase",0)==0 || name=="baseProvenance") return;
                for (const auto& group:Regions::names) for (auto key:group)
                    if (name==key) { refresh(time); return; }
                if (name=="changeFlat") {
                    changingFlat_=true;
                    refresh(time);
                    return;
                }
                if (name=="cancelDrawing" || name=="cancelSample") {
                    changingFlat_=false;
                    drawing_.reset();
                    fetchChoiceParam("viewerRectangle")->setValue(0);
                    refresh(time);
                    return;
                }
                const bool rereadMode=name=="flatMode" && *initialMarker && independentRecord(*initialRecord) &&
                    setupSnapshot(*initialRecord)->gate() && setupSnapshot(*initialRecord)->needsOriginalFilm();
                if (rereadMode) {
                    auto candidate=*setupSnapshot(*initialRecord);
                    candidate.mode=choice("flatMode",time) ? FlatMode::BrightnessOnly : FlatMode::FullRGB;
                    if (!beginAcquisition()) return;
                    std::optional<AcquiredFrame> original;
                    candidate.refreshFilm(originalFilm(original,args.renderScale));
                    if (!ownsProposal()) return;
                    proposal=std::move(candidate);
                }
                if (capture || load || measure || draw || name=="saveFlat" || name=="forgetPrevious" ||
                    name=="showBlack" || name=="showWhite") {
                    const auto live=readSetup(*initialRecord,*initialMarker,time);
                    if (!draftError(live).empty() || deliveryProtected(time) || prior!=verifiedMirrors_ || abort())
                        throw std::invalid_argument("Finish the scanner settings and retry.");
                    const auto saved=setupSnapshot(*initialRecord);
                    const auto path=std::filesystem::u8path(string("profilePath",time));
                    if (name=="saveFlat") {
                        saveNewFlatProfile(path,saved->correction());
                        status_->setValue("Correction saved to file.");
                        return;
                    }
                    if (name=="forgetPrevious") {
                        previous_.forget(*saved);
                        refresh(time);
                        return;
                    }
                    if (draw || name=="showBlack" || name=="showWhite") {
                        const auto g=extent(source_->getRegionOfDefinition(time));
                        const int area=(name=="selectGate" || name=="drawBlank") ? 1 : name=="selectPicture" ? 3 : 2;
                        const auto& edges=Regions::names[area-1];
                        Rectangle r{};
                        if (!draw) {
                            const auto ref=saved->reference(name=="showBlack" ? ReferenceRole::Black : ReferenceRole::White);
                            if (!ref || ref->time!=time) throw std::invalid_argument("Return to the frame used for this point.");
                            r=CaptureMapping(saved->frame.across,saved->frame.down,ref->raster,
                                             PreviewRequest::native(g)).inward(ref->support);
                            if (!withinCapture(r,g)) throw std::invalid_argument("Show the original reference to review this point.");
                        }
                        const std::array<int,4> values{r.left,r.top,r.right,r.bottom};
                        for (int i=0;i<4;++i) fetchIntParam(edges[i])->setValue(values[i]);
                        fetchChoiceParam("viewerRectangle")->setValue(area);
                        changingFlat_=false;
                        drawing_=Drawing{time,g,string("inputBinding",time),area,name=="drawBlank"};
                        refresh(time);
                        return;
                    }
                    const auto drawing=drawing_;
                    const int index=measure ? 1 : 0;
                    const auto marked=region(index,time);
                    if (drawing && capture && drawing->area==1 && std::get<int>(prior.at("viewerRectangle"))==1 &&
                        (drawing->blank!=blank || ((name=="captureBlank" || name=="captureFlat") &&
                            withinCapture(marked,drawing->raster))))
                        throw std::invalid_argument("Use the marked area or cancel the selection.");
                    auto candidate=*saved;
                    if ((measure || blank) && !candidate.film) readFilmControls(candidate.film.emplace(),prior);
                    if (!beginAcquisition()) return;
                    std::optional<AcquiredFrame> original;
                    const auto reread=originalFilm(original,args.renderScale);
                    if (load) proposal=name=="usePrevious" ? previous_.reuse(*saved,reread) :
                        saved->withCorrection(readFlatProfileFile(path),reread);
                    else {
                        auto f=inspected ? std::move(*inspected) :
                            readFrame(time,args.renderScale,capture || name=="measureBase" || name=="analyzeClear");
                        ReferenceQuality quality;
                        const auto& props=f.image->getPropertySet();
                        if (props.propGetDimension(kOfxImageEffectPropRenderQualityDraft,false)>0)
                            quality.nonDraft=props.propGetInt(kOfxImageEffectPropRenderQualityDraft,0,true) ?
                                Evidence::Conflict : Evidence::Verified;
                        std::optional<Rectangle> area;
                        if (name=="manualFlat" || name=="manualBlank" || name=="measureBase" || name=="markedBlack" || name=="markedWhite") {
                            if (!drawing || drawing->time!=time || !(drawing->raster==f.host.source) ||
                                drawing->binding!=std::get<std::string>(prior.at("inputBinding")) ||
                                drawing->area!=index+1 || (capture && drawing->blank!=blank) ||
                                std::get<int>(prior.at("viewerRectangle"))!=index+1)
                                throw std::invalid_argument("Draw the sample area again on this frame.");
                            area=marked;
                        }
                        // Reuse transfers only the field. This button explicitly requests
                        // an estimate for the new roll from the same immutable picture.
                        const FilmRead read{f.host,f.reference,quality,time,f.identity};
                        if (estimate && candidate.hasFilmFlat()) candidate=candidate.measureFilm(FilmAction::Analyze,read);
                        if (measure) proposal=candidate.measureFilm(*measure,read,area);
                        else if (blank) proposal=candidate.acquireBlankNegative({f.host,f.reference,quality,time,f.identity},area,reread);
                        else proposal=saved->acquireGate(f.host,f.reference,quality,time,f.identity,area,reread);
                    }
                    if (!ownsProposal()) return;
                }
                editSetup(time,*initialRecord,*initialMarker,prior,edits,actionGeneration,setupPublication,
                          proposal ? &*proposal : nullptr);
                committed=true;
                changingFlat_=false;
                if (proposal || selectionAction(name) || name=="resetLocks") drawing_.reset();
                std::string storage;
                if (capture) {
                    try { previous_.remember(*proposal); }
                    catch (const std::exception& e) { storage=previous_.storageDiagnostic(e.what()); }
                }
                refresh(time);
                if (!storage.empty()) {
                    lastDiagnostic_=storage;
                    fetchStringParam("lastError")->setValue(storage);
                    status_->setValue("Saved in this project only. See Advanced.");
                }
                return;
            }
            if (selectionAction(name) || name=="captureBlank" || name=="manualBlank" ||
                name=="changeFlat" || name=="replaceMask" || name=="cancelSample" ||
                name=="drawBlank" || name=="cancelDrawing" || name=="startRoll" || name=="estimateAndEnable" ||
                name=="useAverageFrame") {
                refresh(time);
                return;
            }
            if (name=="viewChoice" && !snapshot(time)->processesFullCapture() && choice("viewChoice",time)==1) {
                reference(0);
                refresh(time);
                return;
            }
            if (name=="resetLocks") {
                // Reset preserves a readable historical configuration family.
                startedProtected=deliveryProtected(time);
                DecoderState sourceState;
                try {
                    if (startedProtected && initialRecord->empty() && !choice("scannerInput",time))
                        throw std::invalid_argument("No identifiable configuration.");
                    sourceState=readSavedState(*initialRecord,*initialMarker,time);
                } catch (...) {
                    protect();
                    throw std::runtime_error("Cannot verify the saved project calibration family. Reopen a verified project.");
                }
                const auto empty=sourceState.withoutLocks();
                const bool legacy=!empty.processesFullCapture();
                auto wanted=settings(time,startedProtected ? sourceState : empty);
                wanted.flat=FlatMode::Bypass;
                wanted.scannerWB=false;
                wanted.negative=false;
                if (startedProtected && !initialRecord->empty()) {
                    auto saved=sourceState.settings();
                    saved.flat=FlatMode::Bypass;
                    saved.scannerWB=false;
                    saved.negative=false;
                    // Flat/Negative will be reset together. A failed transfer edit
                    // can also have survived in the host while the envelope stayed intact.
                    wanted.output=saved.output;
                    if (empty.configure(wanted).serialize()!=empty.configure(saved).serialize()) {
                        protect();
                        throw std::runtime_error("Conflicting saved project calibration controls. Reopen a verified project.");
                    }
                    if (choice("outputTransfer",time)!=int(saved.output)) {
                        fetchChoiceParam("outputTransfer")->setValue(int(saved.output));
                        if (choice("outputTransfer",time)!=int(saved.output))
                            throw std::runtime_error("Cannot restore the saved output transfer.");
                    }
                }
                const auto next=empty.configure(wanted);
                commit(next,legacy,0,true);
                refresh(time);
                return;
            }
            auto current=snapshot(time);
            const bool legacy=!current->processesFullCapture();
            const bool reversal=current->settings().reversal;
            if (name=="cancelSize") {
                candidate_.reset();
                refresh(time,true);
                return;
            }
            if (name=="detectFilmkorn" || name=="detectCustom" || name=="confirmSize") {
                const auto pending=std::exchange(candidate_,{});
                const bool confirm=name=="confirmSize";
                const int scanner=choice("scannerInput",time);
                const bool custom=scanner==nativeInput || scanner==matrixInput;
                if (!current->supportsBalance() || (!custom && scanner && scanner!=managedInput) ||
                    (!confirm && custom!=(name=="detectCustom")) ||
                    (confirm && (!pending || pending->state.lock()!=current || pending->scanner!=scanner ||
                                 pending->time!=time || pending->controls!=prior)))
                    throw std::invalid_argument("Detect the scan size again at Full on the original frame.");
                probingSize=true;
                if (!beginAcquisition()) return;
                const auto g=sourceFrame(time,args.renderScale).host.source;
                if (!ownsProposal()) return;
                if (abort()) throw std::runtime_error("Size check cancelled. Detect again at Full.");
                if (!confirm) {
                    candidate_=SizeCandidate{g,scanner,time,current,prior};
                    refresh(time,true);
                    return;
                }
                if (!(pending->size==g))
                    throw std::invalid_argument("Size changed. Check Full and the native timeline, then detect again.");
                const auto& input=current->settings().input;
                if (input) {
                    // A check on a saved setup never authorizes dropping any roll lock.
                    if (!(input->capture==g) || !*initialMarker ||
                        !coherentEnvelope(*initialRecord,*initialMarker,time))
                        throw std::invalid_argument("Saved setup differs. Restore the original scan or start a fresh Decoder.");
                    refresh(time,true);
                    return;
                }
                if (custom && choice("acquisition",time)!=0)
                    throw std::invalid_argument("Select Custom dimensions before detecting a custom scan.");
                Acquisition acquisition=Acquisition::Other;
                if (!custom) {
                    if (g==*nativeCapture(Acquisition::Filmkorn2K12)) acquisition=Acquisition::Filmkorn2K12;
                    else if (g==*nativeCapture(Acquisition::Filmkorn4K12)) acquisition=Acquisition::Filmkorn4K12;
                    else throw std::invalid_argument("Filmkorn requires native 2K or 4K. For verified linear scans choose Custom linear input.");
                }
                auto wanted=settings(time,*current,{},ScannerSelection{custom?scanner:managedInput,acquisition},g);
                if (!custom) {
                    wanted.model=static_cast<FilmCurve>(choice("filmResponse",time));
                    wanted.policy=InversionPolicy::Photographic;
                    const float k=normalizationFromStops(startingBrightness+scalar("brightness",time));
                    for (auto& curve:wanted.color) curve.scale=k;
                    if (wanted.monochrome) wanted.monochrome->scale=k;
                }
                const auto next=current->configure(wanted);
                publish(next,time,false,0,false,{},true);
                committed=true;
                refresh(time,true);
                return;
            }
            // Switching out of Reversal always leaves inversion off. A live
            // positive request here is missing its matching incoming record.
            if (reversal && !choice("filmPolarity",time) && flag("negative",time)) {
                protect();
                requestSync();
                return;
            }
            if (edits.size()==1 && name=="filmPolarity" && choice("filmPolarity",time)==int(reversal)) {
                requestSync();
                return;
            }
            if (current->supportsBalance() && name!="filmPolarity" &&
                (choice("filmPolarity",time)!=int(reversal) ||
                 (!edits.count("negative") && flag("negative",time)!=current->settings().negative)))
                throw std::invalid_argument("Restore the film type and conversion switch before editing.");
            const bool measureWB=name=="captureWB" || name=="markedWB";
            const bool wbAction=measureWB || name=="previousWB" || name=="forgetWB" ||
                                name=="drawWB" || name=="scannerWB";
            if (wbAction && (!reversal || current->settings().reversalMono ||
                (current->settings().flat==FlatMode::FullRGB && !current->levels().gateIdentity.empty())))
                throw std::invalid_argument("Scanner white balance is inactive in this mode.");
            if (reversal && (name=="negative" || name=="analyzeAgain" || name=="analyzeClear" ||
                name=="measureBase" || name=="lockNumeric" || name=="recalculateBrightness" ||
                name=="makePositive" || name=="brightness" || name=="selectBase" ||
                name=="usePicture" || name=="automaticArea" || name=="selectPicture" ||
                name=="exposure" || name=="rollStops" || name=="filmType" || name=="filmResponse" ||
                name=="curve" || name=="policy" || name=="linkedGamma" || name=="channelResponse" ||
                name=="minTransmission" || name.rfind("gamma",0)==0 || name.rfind("monoWeights",0)==0))
                throw std::invalid_argument("Negative controls are inactive in Reversal.");
            if (!reversal && (name=="reversalMono" || name=="reversalStops" || name=="markLevel" ||
                name=="suggestBlack" || name=="suggestWhite" || name=="markedBlack" || name=="markedWhite"))
                throw std::invalid_argument("Select Reversal first.");
            if (!current->settings().input && (name=="scannerInput" ||
                (name=="scannerPreset" && choice("scannerPreset",time) && !choice("scannerInput",time)))) {
                fetchDoubleParam("rollStops")->setValue(startingBrightness+scalar("brightness",time));
                fetchChoiceParam("curve")->setValue(choice("filmResponse",time));
            }
            if (name=="scannerPreset") {
                const int preset=choice("scannerPreset",time);
                if (preset==0) { refresh(time); return; }
                const auto selection=scannerSelections.at(preset);
                // Both transforms share one Custom entry. Reselecting it is not a transform edit.
                const int input=choice("scannerInput",time);
                if (selection.input==nativeInput && (input==nativeInput || input==matrixInput)) {
                    refresh(time);
                    return;
                }
                if (selection.input==managedInput && !current->supportsBrightnessAnchor())
                    throw std::invalid_argument("Use a fresh Decoder for Filmkorn Raw Scanner");
                fetchChoiceParam("scannerInput")->setValue(selection.input);
                fetchChoiceParam("acquisition")->setValue(int(selection.capture));
                if (choice("scannerInput",time)!=selection.input || choice("acquisition",time)!=int(selection.capture))
                    throw std::runtime_error("Could not save the selected scanner size.");
                if (!legacy && !current->settings().input)
                    fetchChoiceParam("policy")->setValue(0);
                if (legacy) reference(0); else finishReference();
            } else if (name=="customInput") {
                const int input=choice("scannerInput",time);
                if (input!=nativeInput && input!=matrixInput) { refresh(time); return; }
                const int selected=choice("customInput",time) ? matrixInput : nativeInput;
                fetchChoiceParam("scannerInput")->setValue(selected);
                if (choice("scannerInput",time)!=selected)
                    throw std::runtime_error("Could not save the selected input transform.");
            }
            if (edits.count("brightness")) {
                const double zero=current->supportsBrightnessAnchor()?current->brightnessAnchor():startingBrightness;
                fetchDoubleParam("rollStops")->setValue(zero+scalar("brightness",time));
            } else if (edits.count("exposure")) {
                fetchDoubleParam("rollStops")->setValue(scalar("exposure",time));
            }
            if (edits.count("filmResponse")) {
                fetchChoiceParam("curve")->setValue(choice("filmResponse",time));
            }
            showScannerFields(time);
            if (!scannerDraft(time,*current).empty()) {
                // Reserve V7 once. A draft never replaces the last configured record.
                if (initialRecord->empty() && current->supportsBalance()) commit(*current);
                refresh(time);
                return;
            }
            if (name=="showPoint" || name=="showBlack" || name=="showWhite") {
                if (!reversal || !current->settings().input)
                    throw std::invalid_argument("Select a scanner and Reversal first.");
                const auto& levels=current->levels();
                const auto& selected=name=="showBlack"?levels.black:name=="showWhite"?levels.white:levels.proposal;
                if (!selected) throw std::invalid_argument("Set the film point first.");
                const auto& point=*selected;
                if (!beginAcquisition()) return;
                auto frame=nativeFrame(*current->settings().input,time,args.renderScale,false);
                if (!ownsProposal()) return;
                if (frame.identity!=point.source)
                    throw std::invalid_argument("Return to the frame used for this film point.");
                const auto& r=point.area;
                const auto edge=[&](size_t i) { return fetchIntParam(Regions::names[1][i]); };
                commitRectangle({r.left,r.top,r.right,r.bottom},
                    [&](size_t i) { return edge(i)->getValue(); },
                    [&](size_t i,int value) { edge(i)->setValue(value); });
                fetchChoiceParam("viewerRectangle")->setValue(2);
                refresh(time);
                return;
            }
            if (name=="selectGate" || name=="selectBase" || name=="selectPicture" || name=="markLevel" || name=="drawWB") {
                const int area=name=="selectGate" ? 1 : name=="selectPicture" ? 3 : 2;
                if (legacy) reference(area);
                else fetchChoiceParam("viewerRectangle")->setValue(area);
                refresh(time);
                return;
            }
            if (!legacy && name=="negative" && flag("negative",time) && !choice("scannerInput",time)) {
                fetchBooleanParam("negative")->setValue(false);
                refresh(time);
                return;
            }
            if (!legacy && name=="flatEnabled" && flag("flatEnabled",time) && !current->flat()) {
                fetchBooleanParam("flatEnabled")->setValue(false);
                refresh(time);
                status_->setValue("Find an empty gate frame first");
                return;
            }
            if (name=="filmPolarity" && *initialMarker && choice("filmPolarity",time)!=int(reversal)) {
                // Restore the incoming grade's controls only on an explicit
                // switch. Dormant mirrors can be stale after a partial Undo.
                auto target=prior;
                const auto& saved=current->settings();
                negativeResponse(target,saved);
                if (!reversal) {
                    if (float(std::get<double>(prior.at("reversalStops")))!=saved.reversalStops)
                        target.at("reversalStops")=double(saved.reversalStops);
                    target.at("reversalMono")=saved.reversalMono;
                    target.at("scannerWB")=saved.scannerWB;
                }
                if (target!=prior)
                    restoreEffective(target,*initialRecord,true,false,time);
            }
            auto wanted=settings(time,*current,edits);
            if (current->supportsBalance() && current->settings().input) {
                if (!*initialMarker) throw std::invalid_argument("Missing calibration marker.");
                // A Custom selection may still be waiting for its last required
                // field. Reconstruct the draft before this edit. A redundant
                // notification cannot turn a complete setup into a new preset.
                if (priorEditVerified && wanted.input && wanted.input->acquisition==Acquisition::Other &&
                    current->settings().input->acquisition!=Acquisition::Other &&
                    (edits.count("nativeWidth") || edits.count("nativeHeight") ||
                     edits.count("custom") || edits.count("setup"))) {
                    auto before=prior;
                    for (const auto& [key,value]:previousValues) before.at(key)=value;
                    if (before==verifiedMirrors_ && !scannerDraft(time,*current,&before).empty()) {
                        edits.insert("scannerPreset");
                        edits.insert("setup");
                    }
                }
                checkChanges(current->settings(),wanted,edits,flag("channelResponse",time));
            }
            const auto selectedMode=choice("flatMode",time) ? FlatMode::BrightnessOnly : FlatMode::FullRGB;
            const auto pair=current->reference();
            const bool modeChange=(name=="flatMode" || (name=="flatEnabled" && wanted.flat!=FlatMode::Bypass)) &&
                current->flat() && pair && pair->correctedMode!=selectedMode;
            auto prepared=*current;
            if (modeChange) {
                if (pair->samples.empty()) {
                    const auto original=pair->raw.value.measurementTime;
                    if (original!=time && !getImageEffectHostDescription()->temporalClipAccess)
                        throw std::invalid_argument("Park on the original mask color frame and retry.");
                    const auto input=*wanted.input;
                    // While fetching, even a concurrent render sees the last complete pair.
                    auto working=hostSlots(time);
                    working.flat=current->settings().flat!=FlatMode::Bypass;
                    working.mode=pair->correctedMode==FlatMode::BrightnessOnly;
                    restoreSlots(working,time);
                    if (!beginAcquisition(&working)) return;
                    auto frame=nativeFrame(input,original,args.renderScale,pair->clipping==ClipEvidence::Confirmed);
                    prepared=current->changePairedMode(selectedMode,&frame.host,&frame.reference,frame.identity);
                    if (abort()) throw std::runtime_error("Reference acquisition cancelled.");
                    if (!ownsProposal()) return;
                } else prepared=current->changePairedMode(selectedMode);
            }
            // Explicit measurement replaces the previous pair from the parked frame.
            // A saved, rejected mode from an older adapter must not block fetching it.
            auto state=name=="measureBase" && pair ? prepared : prepared.configure(wanted);
            if (measureWB || name=="previousWB" || name=="forgetWB") {
                if (!state.settings().input) throw std::invalid_argument("Select a scanner first.");
                const auto input=*state.settings().input;
                if (name=="forgetWB") {
                    previous_.forgetWhite(input);
                    refresh(time,true);
                    return;
                }
                const auto area=region(1,time);
                if (!beginAcquisition()) return;
                if (measureWB) {
                    auto frame=nativeFrame(input,time,args.renderScale,false);
                    state=state.measureScannerWhite(frame.host,frame.reference,time,frame.identity,
                        name=="markedWB"?std::optional<Rectangle>(area):std::nullopt);
                } else state=state.withScannerWhite(previous_.readWhite(input));
                if (abort()) throw std::runtime_error("White reference acquisition cancelled.");
                if (!ownsProposal()) return;
                commit(state,false);
                if (measureWB) {
                    try { previous_.rememberWhite(input,*state.levels().scannerWhite); }
                    catch (const std::exception& e) {
                        refresh(time,true);
                        fetchStringParam("lastError")->setValue(std::string("Cannot remember scanner white. ")+e.what());
                        status_->setValue("White balance saved in this project only.");
                        return;
                    }
                }
                refresh(time,true);
                return;
            }
            using LevelEdit=DecoderState::LevelEdit;
            static const std::map<std::string,LevelEdit> levelActions{
                {"acceptPoint",LevelEdit::Accept},{"discardPoint",LevelEdit::Discard},
                {"clearBlack",LevelEdit::ClearBlack},{"clearWhite",LevelEdit::ClearWhite},
                {"compareLevels",LevelEdit::Compare},{"matchGate",LevelEdit::MatchGate}};
            if (const auto it=levelActions.find(name);it!=levelActions.end()) {
                commit(state.editLevels(it->second),false);
                refresh(time,true);
                return;
            }
            if (name=="usePicture") {
                if (!legacy) state=state.withAnalysisArea(region(2,time));
                else if (!state.settings().picture) throw std::invalid_argument("Draw the picture area first.");
                commit(state,legacy,0);
                refresh(time);
                return;
            }
            if (legacy && (name=="viewChoice" || name=="showProcessed")) {
                if (state.settings().negative && (!state.settings().input || !baseReady(state) || !state.settings().picture))
                    reference(!baseReady(state) ? 2 : 3);
                else finishReference();
                refresh(time);
                return;
            }
            if (legacy && (name=="makePositive" || (name=="negative" && state.settings().negative))) {
                if (!state.settings().input || !baseReady(state) || !state.settings().picture) {
                    fetchBooleanParam("negative")->setValue(false);
                    reference(!state.settings().input ? 0 : !baseReady(state) ? 2 : 3);
                    refresh(time);
                    return;
                }
                auto wanted=state.settings();
                wanted.negative=true;
                state=state.configure(wanted);
                (void)DecoderPlan(state,PreviewRequest::native(wanted.input->capture));
                commit(state,name=="makePositive" ? std::optional<bool>(false) : std::nullopt);
                refresh(time);
                return;
            }
            if (name=="scanOutput") {
                wanted.negative=false;
                state=current->configure(wanted);
                commit(state,false);
                refresh(time);
                return;
            }
            if (name=="flatEnabled" && state.settings().flat!=FlatMode::Bypass && !state.flat()) {
                fetchBooleanParam("flatEnabled")->setValue(false);
                if (legacy) reference(1);
                refresh(time);
                return;
            }
            if (name=="forgetPrevious" && state.settings().input) {
                previous_.forget(*state.settings().input);
                refresh(time);
                status_->setValue("Previous correction forgotten.");
                return;
            }
            if (name=="saveFlat") {
                if (!state.flat()) throw std::invalid_argument("Capture an empty gate first.");
                const auto path=string("profilePath",time);
                if (path.empty()) throw std::invalid_argument("Choose a new correction file first.");
                saveNewFlatProfile(std::filesystem::u8path(path),state.flat()->bytes);
                status_->setValue("Correction saved to file.");
                return;
            }
            const bool first=!legacy && name=="negative" && state.settings().negative && !baseReady(state);
            const bool initialAnchor=name=="negative" && state.settings().negative && state.supportsBrightnessAnchor() &&
                state.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending;
            if (first || initialAnchor) {
                // Commit intent before fetching the frame. A failed acquisition
                // remains a delivery-visible failure until the user disables it.
                publish(state,time);
                firstEnable=true;
                current=snapshot(time);
                fetchStringParam("initializationDiagnostic")->setValue("");
            }
            const bool captureFlat=name=="captureFlat" || name=="manualFlat", captureBase=name=="measureBase";
            const bool initBrightness=state.supportsBrightnessAnchor() && name=="recalculateBrightness";
            if (initBrightness && state.supportsBalance() && state.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending) {
                status_->setValue("Finish setup at Full. Switch\nNegative off, then on.");
                return;
            }
            const bool useFile=name=="useProfile", usePrevious=name=="usePrevious";
            const bool importFlat=useFile || usePrevious;
            const bool analyze=first || name=="analyzeAgain" || name=="analyzeClear";
            const bool point=name=="suggestBlack" || name=="suggestWhite" || name=="markedBlack" || name=="markedWhite";
            if (point || captureFlat || captureBase || analyze || initialAnchor || initBrightness || importFlat) {
                if (!state.settings().input) throw std::invalid_argument("Select the scanner first");
                const auto input=*state.settings().input;
                if (!beginAcquisition()) return;
                const auto& edges=Regions::names[captureFlat ? 0 : 1];
                const auto edge=[&](int i) { return std::get<int>(borrowed->drafts.at(edges[i])); };
                const Rectangle area{edge(0),edge(1),edge(2),edge(3)};
                const auto& path=std::get<std::string>(borrowed->drafts.at("profilePath"));
                if (useFile && path.empty()) throw std::invalid_argument("Choose a correction file first.");
                std::string replacement;
                if (importFlat) replacement=usePrevious ? previous_.read(input) : readFlatProfileFile(std::filesystem::u8path(path));
                else {
                    auto frame=nativeFrame(input,time,args.renderScale,captureFlat || captureBase || name=="analyzeClear");
                    if (point) {
                        const bool manual=name=="markedBlack" || name=="markedWhite";
                        // Set is the operator's acceptance. Validate before the
                        // single publication so history never sees a draft.
                        state=state.suggestPoint(frame.host,frame.reference,time,frame.identity,
                            name=="suggestWhite" || name=="markedWhite",manual?std::optional<Rectangle>(area):std::nullopt)
                            .editLevels(LevelEdit::Accept);
                    } else if (captureFlat) {
                        FlatProfileConfig profile{input.reconstruction.scannerDomain.scannerSetup,frame.identity,
                            "Operator confirmed unclipped empty gate",input.capture,area,input.reconstruction};
                        auto empty=state.withoutLocks();
                        empty=empty.configure(state.settings());
                        if (!legacy && name=="captureFlat")
                            empty=empty.acquireEmptyGate(frame.host,profile,frame.reference,true);
                        else empty=empty.measureFlat(frame.host,profile,frame.reference.read,{},true);
                        replacement=empty.flat()->bytes;
                    } else if (initialAnchor) {
                        state=state.enableNegative(frame.host,frame.reference,time,frame.identity);
                    } else if (analyze) {
                        state=state.analyzeFilm(frame.host,frame.reference,time,frame.identity,name=="analyzeClear");
                    } else if (captureBase) {
                        if (legacy) state=state.measureBase(frame.host,area,time,frame.identity,frame.reference.read,true);
                        else state=state.measureRegion(frame.host,frame.reference,area,time,frame.identity,selectedMode).configure(wanted);
                    }
                    if (initBrightness) state=state.initializeBrightness(frame.host,frame.reference);
                }
                if (captureFlat || importFlat) {
                    auto pair=state.reference();
                    if (pair && pair->samples.empty() &&
                        (!state.flat() || pair->correctedMode!=selectedMode || parseFlatProfile(replacement).identity!=state.flat()->profile.identity)) {
                        const auto& prior=pair->raw;
                        const double original=prior.value.measurementTime;
                        if (original!=time && !getImageEffectHostDescription()->temporalClipAccess)
                            throw std::invalid_argument("Load the replacement correction on the original mask color frame.");
                        auto frame=nativeFrame(input,original,args.renderScale,pair->clipping==ClipEvidence::Confirmed);
                        state=state.replaceFlatAndReacquire(std::move(replacement),frame.host,frame.reference,
                            *prior.value.measured,original,frame.identity,selectedMode);
                    } else state=state.withFlat(std::move(replacement));
                }
                if (abort()) throw std::runtime_error("Reference acquisition cancelled.");
            } else if (name=="automaticArea") {
                state=state.useAutomaticArea();
            } else if (name=="lockNumeric") {
                state=state.supplyBase(triple("numericBase",time),string("baseProvenance",time));
            } else if (!affectsSettings(name) && name!="scannerPreset" && name!="exposure" && name!="brightness"
                       && name!="filmResponse" && name!="scanOutput") {
                refresh(time);
                return;
            }
            const bool applyFlat=captureFlat || importFlat;
            if (applyFlat) {
                auto wanted=state.settings();
                wanted.flat=selectedMode;
                state=state.configure(wanted);
            }

            if (!ownsProposal()) return;
            const bool needsBase=legacy && state.settings().negative && !baseReady(state);
            if (applyFlat || captureBase || analyze || needsBase || point || name=="filmPolarity")
                commit(state,legacy,needsBase ? 2 : 0);
            else commit(state,std::nullopt,0,false,modeChange ? std::optional<FlatMode>(selectedMode) : std::nullopt);
            // The project now owns the verified capture. Reuse and inspector
            // updates are subsequent effects of that commit.
            if (captureFlat && state.supportsBrightnessAnchor()) {
                try { previous_.remember(*state.settings().input,state.flat()->bytes); }
                catch (const std::exception& e) {
                    refresh(time);
                    const auto detail=previous_.storageDiagnostic(e.what());
                    try {
                        lastDiagnostic_=detail;
                        fetchStringParam("lastError")->setValue(detail);
                        status_->setValue("Correction embedded. For reuse,\nsee Advanced → Last diagnostic.");
                    } catch (...) { requestSync(); }
                    return;
                }
            }
            refresh(time,point || captureBase || analyze || initialAnchor);
        } catch (const std::exception& e) {
            if (!lock.owns_lock() && !ownsProposal()) return;
            if (committed) {
                // The saved grade passed readback. Retry the inspector update
                // without rolling back a valid measurement.
                verifiedMirrors_.clear();
                requestSync();
                if (displayedFailure().detail.empty()) {
                    try {
                        status_->setValue(firstEnable ? "Brightness saved. Updating inspector." : "Calibration saved. Updating inspector.");
                        fetchStringParam("lastError")->setValue(std::string("Inspector refresh after saving calibration: ")+e.what());
                    } catch (...) {} // Sync retries unavailable mirrors.
                }
                return;
            }
            if (generation_!=actionGeneration && !setupPublication) return;
            // The request and any earlier working locks survive acquisition
            // failure. Refresh readiness before publishing the latest diagnostic.
            try {
                // A failed first enable deliberately keeps the persisted request.
                // All other unpublished edits recover both host controls and record.
                if (!firstEnable && !locallyProtected()) {
                    // A read may fail before any proposed settings were available.
                    // Retry identification once, without trusting the edited slot.
                    if (prior.empty()) {
                        const auto identity=string("decoderRecord",args.time);
                        if (verifiedMirrors_.empty() || verifiedRecord_!=identity || verifiedMarker_!=flag("recordLocked",args.time))
                            throw std::runtime_error("Cannot verify the previous project calibration.");
                        prior=verifiedMirrors_;
                        initialRecord=identity;
                        initialMarker=verifiedMarker_;
                    } else if (!priorEditVerified) {
                        throw std::runtime_error("Cannot verify the previous project calibration controls.");
                    }
                    if (!startedProtected && !setupPublication && flag("publicationUnsafe",args.time))
                        throw std::runtime_error("Unverified project calibration. Reopen a verified project.");
                    for (const auto& [key,value]:previousValues) prior.at(key)=value;
                    restoreEffective(prior,*initialRecord,*initialMarker,startedProtected,args.time);
                }
                if (firstEnable && flag("negative",args.time)) {
                    const auto binding=recordIdentity(string("decoderRecord",args.time));
                    fetchStringParam("initializationDiagnostic")->setValue(binding+"|"+std::string(e.what()).substr(0,512));
                }
            } catch (const std::exception& recovery) {
                protect();
                inspectorError(name,recovery.what());
                return;
            }
            updateInspector(args.time);
            inspectorError(name,e.what(),dynamic_cast<const ApertureNotDetected*>(&e)!=nullptr);
        }
    }

    void render(const RenderArguments& args) override
    {
        ActionTiming timing("Decoder",args);
        const auto w=args.renderWindow;
        Buffer dst{};
        std::unique_ptr<Image> out;
        unsigned long long revision;
        { std::lock_guard<std::recursive_mutex> lock(edits_); revision=renderRevision_; }
        bool thumbnail=false, photographicAvailable=false;
        OfxRectI raster=w;
        DecoderTrace trace(args,thumbnail);
        try {
            thumbnail=source_->getPropertySet().propGetInt("kOfxImageClipPropThumbnail",0,false)!=0;
#ifdef FILMKORN_WINDOWS_GPU
            const bool device=args.isEnabledCudaRender || args.isEnabledOpenCLRender;
            if (args.isEnabledMetalRender || (args.isEnabledCudaRender && args.isEnabledOpenCLRender))
                throwSuiteStatusException(kOfxStatFailed);
            if (device) windows_.bind(args.isEnabledCudaRender,args.isEnabledCudaRender ? args.pCudaStream : args.pOpenCLCmdQ);
#else
            if (args.isEnabledCudaRender || args.isEnabledOpenCLRender
#ifndef FILMKORN_METAL
                || args.isEnabledMetalRender
#endif
            ) throw std::invalid_argument("Unsupported Decoder render backend");
#endif
            out.reset(output_->fetchImage(args.time));
            if (!out) throw std::runtime_error("Resolve did not supply Decoder Output");
#ifdef FILMKORN_METAL
            if (!args.isEnabledMetalRender)
#endif
                dst=pixels(*out);
            std::unique_ptr<Image> in(source_->fetchImage(args.time));
            if (!in) throw std::runtime_error("Resolve did not supply Decoder Source");
            raster=in->getBounds();
            trace.sourceBounds(raster);
            const auto cancel=[this] { return abort(); };
            std::optional<DecoderState> active;
            std::shared_ptr<const CalibrationRecord> spatial;
            bool setupView;
            std::string advice;
            PositiveOutput transfer;
            {
                std::lock_guard<std::recursive_mutex> lock(edits_);
                if (deliveryProtected(args.time))
                    throw std::runtime_error("Delivery protected. Use Validate and resume delivery in Advanced.");
                if (settingsGroup_.edit)
                    throw std::runtime_error("Restoring film settings.");
                const bool reversal=choice("filmPolarity",args.time)!=0;
                const bool requested=flag("flatEnabled",args.time) || flag("negative",args.time) || reversal;
                setupView=flag("referenceView",args.time);
                transfer=static_cast<PositiveOutput>(choice("outputTransfer",args.time));
                const bool configured=choice("scannerInput",args.time)!=0;
                const auto bytes=string("decoderRecord",args.time);
                if (!string("inputBinding",args.time).empty() || independentRecord(bytes)) {
                    const auto live=readSetup(bytes,flag("recordLocked",args.time),args.time);
                    const auto error=draftError(live);
                    if (!error.empty()) throw std::runtime_error(error);
                    spatial=setupSnapshot(bytes);
                } else if (requested || setupView || configured || flag("recordLocked",args.time) || modernRecord(bytes)) {
                    const auto saved=snapshot(args.time,!requested && !setupView);
                    if (saved) {
                        if (reversal!=saved->settings().reversal)
                            throw std::runtime_error("Film type disagrees with the saved calibration.");
                        if (saved->supportsBalance()) {
                            if (saved->settings().input && (!configured || !flag("recordLocked",args.time)))
                                throw std::runtime_error("Missing scanner or calibration marker.");
                            if (flag("negative",args.time)!=saved->settings().negative && externalBypass_.lock()!=saved)
                                throw std::runtime_error("Negative conversion disagrees with the saved calibration.");
                        }
                        const bool legacy=!saved->processesFullCapture();
                        setupView=setupView && legacy;
                        if (!setupView && (requested || (configured && saved->usesConfiguredScanner()))) {
                            const auto live=settings(args.time,*saved);
                            const auto& locked=saved->settings();
                            if (saved->supportsBalance() && locked.input)
                                checkChanges(locked,live,{},false,true);
                            if (!reversal || configured) active=saved->configure(live);
                        }
                        if (active && active->supportsBrightnessAnchor() && active->settings().negative &&
                            active->brightnessOrigin()==DecoderState::BrightnessOrigin::Pending)
                        {
                            const auto reason=string("initializationDiagnostic",args.time);
                            const auto key=recordIdentity(encoded_)+"|";
                            throw std::runtime_error(reason.compare(0,key.size(),key)==0 ?
                                reason.substr(key.size()) : "Negative setup incomplete. Retry on a native negative or disable Negative.");
                        }
                    }
                }
            }
            if (setupView) {
                const auto raster=extent(in->getRegionOfDefinition());
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender) {
                    if (!gpu_.referenceView(args.pMetalCmdQ,metalImage(*in),metalImage(*out),metalRect(w),
                                            raster,transfer,cancel)) return;
                } else
#endif
                {
                    const auto view=[&](Buffer src,Buffer dst) {
                        if (!src.covers(w) || !dst.covers(w)) throw std::invalid_argument("Incomplete reference image");
                        const int band=std::max(2,raster.height/80);
                        for (int y=w.y1;y<w.y2;++y) {
                            if (cancel()) return false;
                            for (int x=w.x1;x<w.x2;++x) {
                                auto p=readPixel(src,x,y);
                                if (y<band || y>=raster.height-band)
                                    p.rgb=(x/band)%2 ? RGB{1,.65f,.04f} : RGB{.02f,.02f,.02f};
                                if (transfer==PositiveOutput::Intermediate)
                                    for (auto& v:p.rgb) v=encodeIntermediate(v);
                                std::memcpy(dst.address(x,y),&p,sizeof(p));
                            }
                        }
                        return true;
                    };
#ifdef FILMKORN_WINDOWS_GPU
                    if (device) {
                        if (!windows_.staged(pixels(*in),dst,w,w,view,cancel)) return;
                    } else
#endif
                    if (!view(pixels(*in),dst)) return;
                }
            } else if (!active && !spatial) {
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender) {
#ifdef FILMKORN_TEST_DECODER_TRANSPORT
                    filmkorn_test::decoderTransport(args.pMetalCmdQ,metalImage(*in),args.time,"receiver");
#endif
                    if (!gpu_.copy(args.pMetalCmdQ,metalImage(*in),metalImage(*out),metalRect(w),cancel)) return;
                } else
#endif
                {
#ifdef FILMKORN_WINDOWS_GPU
                    if (device) {
                        if (!windows_.copy(pixels(*in),dst,w,cancel)) return;
                    } else
#endif
                    {
                        const auto src=pixels(*in);
                        if (w.x2<=w.x1 || w.y2<=w.y1 || !dst.covers(w) || !src.covers(w))
                            throw std::invalid_argument("Invalid Decoder copy window or RGBA stride");
                        if (!copyWindow(src,dst,w,cancel)) return;
                    }
                }
            } else {
                requireProgressiveRender(*source_,*in,*out,args.fieldToRender);
                traceRender("combined",args,*in,*out,*source_,*this);
                const auto host=geometry(args.time,args.renderScale,*in,*out);
                const DecoderPlan plan=spatial ? DecoderPlan(*spatial,host) : DecoderPlan(*active,host);
                const auto& s=plan.settings();
                photographicAvailable=s.policy==InversionPolicy::Strict && s.input &&
                    s.input->acquisition!=Acquisition::Other;
                if (plan.outsideMonitoringRange()) advice=plan.monitoringAdvice();
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender) {
                    if (!gpu_.combined(args.pMetalCmdQ,metalImage(*in),metalImage(*out),metalRect(w),
                                       host,plan,cancel)) return;
#ifdef FILMKORN_TEST_DECODER_TRANSPORT
                    if (active) filmkorn_test::checkQuarterAction(args.pMetalCmdQ,metalImage(*in),metalImage(*out),
                                                      args.time,*active,plan);
                    filmkorn_test::decoderTransport(args.pMetalCmdQ,metalImage(*in),args.time,"source");
                    filmkorn_test::decoderTransport(args.pMetalCmdQ,metalImage(*out),args.time,"producer");
#endif
                } else
#endif
#ifdef FILMKORN_WINDOWS_GPU
                if (device) {
                    const auto cpu=[&](Buffer a,Buffer b) { return renderCpu(a,b,w,host,plan); };
                    if (!windows_.combined(pixels(*in),dst,w,host,plan,cpu,cancel)) return;
                } else
#endif
                if (!renderCpu(pixels(*in),dst,w,host,plan)) return;
            }
            recordRenderOutcome(revision,thumbnail,{}, {},advice);
            trace.finish(setupView ? "reference" : active || spatial ? "processed" : "bypass",advice.c_str());
        } catch (const std::exception& e) {
            const std::string cause=operatorMessage(e.what());
            trace.finish("warning",cause.c_str());
            const auto kind=thumbnail ? "Thumbnail" : "Frame";
            const std::string detail=std::string(kind)+" at OFX time "+std::to_string(args.time)+" ("+
                std::to_string(raster.x2-raster.x1)+"×"+std::to_string(raster.y2-raster.y1)+", "+
                (args.isEnabledMetalRender ? "Metal" : args.isEnabledCudaRender ? "CUDA" :
                 args.isEnabledOpenCLRender ? "OpenCL" : "host render")+") — "+cause;
            std::string help=std::string(kind)+" failed. See Advanced → Last diagnostic.";
            if (cause==fullResolution) help="Negative setup needs a native frame. Choose Full and retry.";
            else if (cause=="Reference acquisition cancelled.") help="Negative setup cancelled. Retry or disable Negative.";
            if (photographicAvailable && cause.find("invalid negative transmission")!=std::string::npos)
                help=std::string(kind)+" failed in Strict.\nIn Debug, choose Photographic.";
            recordRenderOutcome(revision,thumbnail,detail,help);
#ifdef FILMKORN_METAL
            if (args.isEnabledMetalRender) {
                if (out && gpu_.warning(args.pMetalCmdQ,metalImage(*out),metalRect(w),[&] { return abort(); })) return;
                throwSuiteStatusException(kOfxStatFailed);
            }
#endif
#ifdef FILMKORN_WINDOWS_GPU
            if (args.isEnabledCudaRender || args.isEnabledOpenCLRender || args.isEnabledMetalRender) {
                try {
                    if (out && windows_.warning(dst,w,[&] { return abort(); })) return;
                } catch (...) {}
                throwSuiteStatusException(kOfxStatFailed);
            }
#endif
            if (!paintRenderError(dst,w,[&] { return abort(); })) throwSuiteStatusException(kOfxStatFailed);
        }
    }

private:
    struct RenderFailure { std::string detail,help; };
    // Render actions on an instance are serialized by the OFX instance-safe contract.
    // UI edits may overlap. Only completed actions for the current setup publish feedback.
    std::array<RenderFailure,2> failures_{};
    unsigned long long renderRevision_=0;
    bool renderStatusDirty_=false;
    std::string publishedDiagnostic_,publishedCacheDiagnostic_;

    const RenderFailure& displayedFailure() const
    {
        return failures_[0].detail.empty() ? failures_[1] : failures_[0];
    }

    void invalidateRenderFeedback()
    {
        ++renderRevision_;
        if (!monitoringAdvice_.empty()) { monitoringAdvice_.clear(); requestSync(); }
        if (displayedFailure().detail.empty()) return;
        failures_={};
        requestSync();
        if (messages_ && messages_->clearPersistentMessage) messages_->clearPersistentMessage(getHandle());
    }

    void recordRenderOutcome(unsigned long long revision,bool thumbnail,const std::string& detail,const std::string& help,const std::string& advice={})
    {
        std::optional<RenderFailure> message;
        {
            std::lock_guard<std::recursive_mutex> lock(edits_);
            if (revision!=renderRevision_) return;
            const bool adviceChanged=!thumbnail && advice!=monitoringAdvice_;
            if (adviceChanged) monitoringAdvice_=advice;
            // A successful thumbnail must never clear a failed delivery render.
            auto& lane=failures_[thumbnail ? 1 : 0];
            if (lane.detail!=detail) {
                lane={detail,help};
                if (!detail.empty()) std::fprintf(stderr,"Filmkorn Decoder: %s\n",detail.c_str());
                if (!thumbnail || failures_[0].detail.empty()) message=displayedFailure();
            }
            if (!message && !adviceChanged) return;
            renderStatusDirty_=true;
        }
        // Resolve can wait for main-thread sync inside a render-thread suite call.
        // Keep the edit mutex available to that callback.
        if (message && messages_) {
            if (message->detail.empty()) {
                if (messages_->clearPersistentMessage) messages_->clearPersistentMessage(getHandle());
            } else if (messages_->setPersistentMessage) {
                messages_->setPersistentMessage(getHandle(),kOfxMessageError,"decoderRender","%s %s",
                                                message->help.c_str(),message->detail.c_str());
                // Instance-safe renders are serialized. Only an overlapping edit
                // could have retired this render's diagnostic during the host call.
                bool retired;
                { std::lock_guard<std::recursive_mutex> lock(edits_); retired=revision!=renderRevision_; }
                if (retired && messages_->clearPersistentMessage) messages_->clearPersistentMessage(getHandle());
            }
        }
        syncProperties_.propSetInt(kOfxPropParamSetNeedsSyncing,1,false);
    }

    bool renderCpu(Buffer src,Buffer dst,OfxRectI w,const PreviewRequest& host,const DecoderPlan& plan)
    {
        if (w.x2<=w.x1 || w.y2<=w.y1 || !dst.covers(w))
            throw std::invalid_argument("Invalid Decoder render window or RGBA stride");
        const OfxRectI full{0,0,host.source.width,host.source.height};
        if (!src.covers(full) || w.x1<0 || w.y1<0 || w.x2>full.x2 || w.y2>full.y2)
            throw std::invalid_argument("Decoder needs the complete Source to validate this frame");
        const auto width=w.x2-w.x1;
        std::vector<Pixel> result(std::size_t(width)*(w.y2-w.y1));
        for (int y=0;y<full.y2;++y) {
            if (abort()) return false;
            for (int x=0;x<full.x2;++x) {
                Pixel p;
                try { p=plan.pixel(readPixel(src,x,y),x,full.y2-1-y); }
                catch (const std::exception& e) {
                    throw std::runtime_error("Pixel ("+std::to_string(x)+","+std::to_string(full.y2-1-y)+") "+e.what());
                }
                if (y>=w.y1 && y<w.y2 && x>=w.x1 && x<w.x2)
                    result[std::size_t(y-w.y1)*width+x-w.x1]=p;
            }
        }
        static_assert(sizeof(Pixel)==4*sizeof(float));
        for (int y=w.y1;y<w.y2;++y) {
            if (abort()) return false;
            std::memcpy(dst.address(w.x1,y),result.data()+std::size_t(y-w.y1)*width,width*sizeof(Pixel));
        }
        return true;
    }

    PreviewRequest geometry(double time,OfxPointD scale,Image& in,Image& out)
    {
        const auto size=getProjectSize(), offset=getProjectOffset();
        PreviewRequest h;
        h.source=extent(in.getRegionOfDefinition());
        h.output=extent(out.getRegionOfDefinition());
        h.canonical=extent(source_->getRegionOfDefinition(time));
        h.project=extent(offset.x,offset.y,offset.x+size.x,offset.y+size.y);
        h.actionScale={scale.x,scale.y};
        const auto a=in.getRenderScale(),b=out.getRenderScale();
        h.sourceScale={a.x,a.y}; h.outputScale={b.x,b.y};
        h.sourcePAR=in.getPixelAspectRatio(); h.outputPAR=out.getPixelAspectRatio();
        h.thumbnail=source_->getPropertySet().propGetInt("kOfxImageClipPropThumbnail",0,false)!=0;
        if (source_->getPixelAspectRatio()!=1 || getProjectPixelAspectRatio()!=1) throw std::invalid_argument("Use square-pixel scanner input");
        return h;
    }

    struct AcquiredFrame {
        std::unique_ptr<Image> image;
        PreviewRequest host;
        NativeReference reference;
        std::string identity;
    };

    // InstanceChanged supplies no original-media identity. Keep the saved size
    // declaration exclusive to the historical acquisition path.
    AcquiredFrame sourceFrame(double time,OfxPointD scale,std::optional<Geometry> declared={}) {
        if (!source_->isConnected()) throw std::invalid_argument("Reconnect the original scan and retry at Full.");
        requireProgressive(*source_);
        const auto rod=source_->getRegionOfDefinition(time);
        const auto g=extent(rod);
        if (!unitScale(scale) || source_->getPropertySet().propGetInt("kOfxImageClipPropThumbnail",0,false))
            throw std::invalid_argument(fullResolution);
        AcquiredFrame f;
        f.image.reset(source_->fetchImage(time,rod));
        if (!f.image) throw std::runtime_error("Stop on the original reference at Full and try again.");
        requireProgressive(*f.image);
        f.host=geometry(time,scale,*f.image,*f.image);
        const auto src=pixels(*f.image);
        if (declared && (g.width>declared->width || g.height>declared->height))
            throw std::invalid_argument("Check the selected scanner size.");
        const OfxRectI full{0,0,g.width,g.height};
        if ((declared && !(g==*declared)) || !sameRect(src.bounds,full) || !src.covers(full) ||
            f.image->getPropertySet().propGetInt(kOfxImageEffectPropRenderQualityDraft,0,false) ||
            source_->getPropertySet().propGetInt(kOfxImageEffectPropRenderQualityDraft,0,false))
            throw std::invalid_argument(fullResolution);
        // This is the operator's declaration, never an inference from unit scale.
        f.host.verifiedFullQuality=declared.has_value();
        if (declared) requireNativeReference(g,f.host);
        else requireSetupGeometry(g,f.host);
        return f;
    }

    AcquiredFrame nativeFrame(const DecoderInput& input,double time,OfxPointD scale,bool confirmed) {
        return readFrame(time,scale,confirmed,input.capture);
    }

    AcquiredFrame readFrame(double time,OfxPointD scale,bool confirmed,std::optional<Geometry> declared={}) {
        auto f=sourceFrame(time,scale,declared);
        const auto g=f.host.source;
        const auto src=pixels(*f.image);
        f.reference.confirmedUnclipped=confirmed;
        f.reference.read=[this,src,g](int x,int y) {
            if (x%256==0 && abort()) throw std::runtime_error("Reference acquisition cancelled.");
            return readPixel(src,x,g.height-1-y);
        };
        // Include actual Source contents. Hosts may reuse an OFX image identifier
        // or a time across clips in a shared grading group.
        std::string rows;
        rows.reserve(std::size_t(g.height)*64);
        for (int y=0;y<g.height;++y) {
            if (abort()) throw std::runtime_error("Reference acquisition cancelled.");
            rows+=contentDigest({reinterpret_cast<const char*>(src.address(0,y)),std::size_t(g.width)*16});
        }
        f.identity=contentDigest(rows);
        if (declared) f.identity="Native Source "+f.identity+" at OFX time "+std::to_string(time);
        return f;
    }

    FilmReread originalFilm(std::optional<AcquiredFrame>& storage,OfxPointD scale) {
        return [this,&storage,scale](const ReferenceRecord& ref) {
            storage.reset();
            storage=readFrame(ref.time,scale,false);
            return FilmRead{storage->host,storage->reference,{},ref.time,storage->identity};
        };
    }

    static bool modernRecord(const std::string& bytes) {
        static const auto v7=encodeFlatState("FILMKORN_DECODER 7\n");
        static const auto v8=encodeFlatState("FILMKORN_DECODER 8\n");
        static const auto v9=encodeFlatState("FILMKORN_DECODER 9\n");
        return bytes.compare(0,v7.size(),v7)==0 || bytes.compare(0,v8.size(),v8)==0 ||
               bytes.compare(0,v9.size(),v9)==0 || extendedRecord(bytes);
    }

    std::shared_ptr<const DecoderState> snapshot(double time,bool scannerOnly=false)
    {
        std::string bytes;
        record_->getValueAtTime(time,bytes);
        if (deliveryProtected(time))
            throw std::runtime_error("Delivery protected. Use Validate and resume delivery in Advanced.");
        if (scannerOnly) {
            // Historical both-off bypass never depended on parsing the locks.
            // Recognize their envelope even when an embedded payload is damaged.
            static const auto historicalHeaders=[] {
                std::array<std::string,4> headers;
                for (int i=0;i<4;++i)
                    headers[i]=encodeFlatState("FILMKORN_DECODER "+std::to_string(i+1)+"\n");
                return headers;
            }();
            for (const auto& header:historicalHeaders)
                if (bytes.compare(0,header.size(),header)==0) return {};
        }
        const bool marker=marked_->getValueAtTime(time);
        if (!cached_ || bytes!=encoded_ || (bytes.empty() && marker)) {
            auto state=readSavedState(bytes,marker,time);
            cached_=std::make_shared<const DecoderState>(std::move(state));
            encoded_=std::move(bytes);
        }
        return cached_;
    }

    DecoderState readSavedState(const std::string& bytes,bool marker,double time) {
        if (!bytes.empty()) return DecoderState::deserialize(decodeHexState(bytes,5*1024*1024));
        if (marker) throw std::runtime_error("Missing project calibration. Reopen a verified project.");
        return choice("scannerInput",time) ? DecoderState{} :
            DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7);
    }

    static bool affectsSettings(const std::string& name)
    {
        // Proposed reference rectangles and file paths are drafts. Only the
        // controls that participate in DecoderSettings update the envelope.
        constexpr const char* controls[]{"scannerWB","filmPolarity","reversalMono","reversalStops","scannerInput","acquisition","customInput","flatEnabled","negative",
            "filmType","curve","linkedGamma","rollStops","outputTransfer","policy","flatMode","setup",
            "custom","nativeWidth","nativeHeight","channelResponse","minTransmission"};
        return std::find(std::begin(controls),std::end(controls),name)!=std::end(controls)
            || name.rfind("picture",0)==0 || name.rfind("monoWeights",0)==0 || name.rfind("gamma",0)==0;
    }

    using Mirror=std::variant<int,bool,double,std::string>;
    using Mirrors=std::map<std::string,Mirror>;
    static void negativeResponse(Mirrors& target,const DecoderSettings& saved) {
        const auto number=[&](const std::string& key,float value) {
            if (float(std::get<double>(target.at(key)))!=value) target.at(key)=double(value);
        };
        target.at("curve")=int(saved.model);
        target.at("filmType")=int(saved.monochrome.has_value());
        number("minTransmission",saved.color[0].minimumTransmission);
        const bool separate=std::get<bool>(target.at("channelResponse")) ||
            (saved.monochrome && saved.monochrome->gamma!=saved.color[0].gamma) ||
            saved.color[0].gamma!=saved.color[1].gamma || saved.color[0].gamma!=saved.color[2].gamma;
        target.at("channelResponse")=separate;
        if (saved.monochrome || !separate)
            number("linkedGamma",saved.monochrome ? saved.monochrome->gamma : saved.color[0].gamma);
        for (int c=0;c<3;++c) {
            const char channel="RGB"[c];
            if (separate) number(std::string("gamma")+channel,saved.color[c].gamma);
            number(std::string("monoWeights")+channel,saved.weights[c]);
        }
    }
    Mirrors mirrors(double t) {
        Mirrors result;
        for (auto k:{"filmPolarity","scannerPreset","scannerInput","customInput","acquisition","flatMode","policy","curve","filmResponse",
                     "filmType","outputTransfer","viewChoice","viewerRectangle"})
            result[k]=choice(k,t);
        for (auto k:{"scannerWB","reversalMono","negative","flatEnabled","referenceView","channelResponse"}) result[k]=flag(k,t);
        for (auto k:{"reversalStops","rollStops","brightness","exposure","linkedGamma","minTransmission","gammaR","gammaG",
                     "gammaB","monoWeightsR","monoWeightsG","monoWeightsB"}) result[k]=scalar(k,t);
        for (auto k:{"custom","setup","inputBinding"}) result[k]=string(k,t);
        for (auto k:{"nativeWidth","nativeHeight","pictureLeft","pictureRight","pictureTop","pictureBottom"})
            result[k]=fetchIntParam(k)->getValueAtTime(t);
        return result;
    }

    // One borrowed identity for every path which drops the edit lock.
    // The recipe includes reference drafts. They affect acquisition, not delivery.
    struct AcquisitionIdentity {
        unsigned long long generation;
        double time;
        std::string record;
        bool marker,localGuard,hostGuard;
        Mirrors controls;
        Mirrors drafts;
        bool operator==(const AcquisitionIdentity& other) const {
            return generation==other.generation && sameSnapshot(other);
        }
        bool sameSnapshot(const AcquisitionIdentity& other) const {
            return time==other.time && record==other.record &&
                marker==other.marker && localGuard==other.localGuard && hostGuard==other.hostGuard &&
                controls==other.controls && drafts==other.drafts;
        }
    };
    Mirrors referenceDrafts(double t) {
        Mirrors drafts;
        for (int area:{0,1}) for (auto key:Regions::names[area])
            drafts[key]=fetchIntParam(key)->getValueAtTime(t);
        drafts["profilePath"]=string("profilePath",t);
        return drafts;
    }
    AcquisitionIdentity acquisitionIdentity(double t) {
        return {generation_,t,string("decoderRecord",t),flag("recordLocked",t),locallyProtected(),
                flag("publicationUnsafe",t),mirrors(t),referenceDrafts(t)};
    }

    struct RequiresValidation {};
    struct HostEdit {
        AcquisitionIdentity before;
        Mirrors appliedControls; // Empty if the host also replaced the envelope.
    };
    using Guard=std::variant<std::monostate,RequiresValidation,HostEdit>;

    bool locallyProtected() const { return !std::holds_alternative<std::monostate>(guard_); }
    bool deliveryProtected(double t) { return locallyProtected() || flag("publicationUnsafe",t); }

    bool coherentEnvelope(const std::string& bytes,bool marker,double t) {
        if (marker==bytes.empty()) return false;
        if (!marker) return !flag("negative",t) && !flag("flatEnabled",t) && !flag("scannerWB",t);
        try {
            if (independentRecord(bytes) || !string("inputBinding",t).empty()) {
                (void)readSetup(bytes,marker,t);
                return true;
            }
            const auto saved=readSavedState(bytes,marker,t);
            return saved.configure(settings(t,saved)).serialize()==saved.serialize();
        } catch (const std::exception&) {
            return false; // A partially restored recipe can fail validation.
        }
    }

    void relinquish(const AcquisitionIdentity& before,const AcquisitionIdentity& now,double t) {
        if (now.localGuard || now.hostGuard) return; // A newer guard already owns delivery.
        const bool sameRecord=now.record==before.record && now.marker==before.marker;
        if ((!sameRecord || now.controls==before.controls) && coherentEnvelope(now.record,now.marker,t)) return;
        // A delayed user notification can claim only its one observed control.
        recoveryGuard(true);
        guard_=HostEdit{before,sameRecord ? now.controls : Mirrors{}};
    }

    static bool matchesDelayedEdit(const HostEdit& edit,const std::string& name,const AcquisitionIdentity& now) {
        if (!edit.appliedControls.count(name) || now.time!=edit.before.time) return false;
        auto expected=edit.before.controls;
        if (expected.at(name)==edit.appliedControls.at(name)) return false;
        expected.at(name)=edit.appliedControls.at(name);
        if (expected!=edit.appliedControls) return false;
        return now.record==edit.before.record && now.marker==edit.before.marker &&
            now.controls==expected && now.drafts==edit.before.drafts && now.hostGuard;
    }

    void validateDelivery(const AcquisitionIdentity& now)
    {
        if (!now.marker || now.record.empty())
            throw std::runtime_error("Missing marked calibration record.");
        if (independentRecord(now.record) || !std::get<std::string>(now.controls.at("inputBinding")).empty()) {
            (void)readSetup(now.record,now.marker,now.time);
            return;
        }
        const auto saved=readSavedState(now.record,true,now.time);
        const auto active=saved.configure(settings(now.time,saved));
        if (active.serialize()!=saved.serialize())
            throw std::runtime_error("Saved calibration and live controls disagree.");
        if (!active.settings().input)
            throw std::runtime_error("Select a scanner before resuming delivery.");
        if (active.supportsBrightnessAnchor() && active.settings().negative &&
            active.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending)
            throw std::runtime_error("Negative setup is incomplete.");
        (void)DecoderPlan(active,PreviewRequest::native(active.settings().input->capture));
    }

    void finishSetupSwitchOff(const AcquisitionIdentity& now,const std::string& name,
                              const AcquisitionIdentity& before)
    {
        const auto kind=selectedKind(now.controls);
        if (!now.marker || std::get<std::string>(now.controls.at("inputBinding"))!=
                setupBinding(now.record,now.controls,kind)) return;
        auto next=*setupSnapshot(now.record);
        if (name=="negative") {
            if (!next.film || !next.film->negative) return;
            next.film->negative=false;
        } else {
            if (!next.enabled) return;
            next.enabled=false;
        }
        // Only the witnessed switch can change. Preserve every saved measurement.
        auto target=now;
        const auto bytes=next.serialize();
        (void)CalibrationRecord::deserialize(bytes);
        target.record=encodeFlatState(bytes);
        const auto binding=setupBinding(target.record,target.controls,kind);
        target.controls.at("inputBinding")=binding;
        if (abort() || !(acquisitionIdentity(now.time)==now)) return;
        const auto prior=before.controls;
        guard_=RequiresValidation{};
        publishing_=true;
        try {
            fetchStringParam("inputBinding")->setValue(binding);
            record_->setValue(target.record);
            validateDelivery(target);
            if (abort() || !(acquisitionIdentity(now.time)==target))
                throw std::runtime_error("Scanner settings changed during recovery.");
            setGuard(false);
            target.hostGuard=false;
            if (!(acquisitionIdentity(now.time)==target))
                throw std::runtime_error("Could not verify the restored scanner settings.");
            guard_=std::monostate{};
            publishing_=false;
        } catch (...) {
            try { restoreEffective(prior,now.record,true,true,now.time); }
            catch (...) { protect(); }
            publishing_=false;
            throw;
        }
    }

    void reconcile(double time,const std::string& name)
    {
        const bool consent=name=="resumeDelivery";
        const auto* split=std::get_if<HostEdit>(&guard_);
        // The only borrowed command is a witnessed switch-off. It needs no
        // image, reference replay or inspector callback at the outer boundary.
        // A later matching replacement with a set bit has ambiguous ownership.
        bool clearing=false;
        try {
            const bool hostGuard=flag("publicationUnsafe",time);
            if (!locallyProtected() && !hostGuard) return;
            if (!consent && !split) {
                if (!hostGuard) protect();
                return;
            }
            if (!consent && hostGuard && name!="negative" && name!="flatEnabled") return;
            auto now=acquisitionIdentity(time);
            if (!consent && split && split->before.time==time && now.hostGuard &&
                (name=="negative" || name=="flatEnabled") && !std::get<bool>(now.controls.at(name)) &&
                matchesDelayedEdit(*split,name,now)) {
                if (independentRecord(now.record)) {
                    finishSetupSwitchOff(now,name,split->before);
                } else {
                    const auto saved=readSavedState(now.record,now.marker,time);
                    const auto next=saved.configure(settings(time,saved));
                    if (!(acquisitionIdentity(time)==now)) return;
                    guard_=RequiresValidation{};
                    publish(next,time);
                }
            } else {
                if (!consent) {
                    if (now.hostGuard) return;
                    if (!split || split->before.time!=time) { protect(); return; }
                    if (now.record==split->before.record && now.controls!=split->before.controls)
                        throw std::runtime_error("Host edit remains incomplete.");
                }
                validateDelivery(now);
                if (!(acquisitionIdentity(time)==now))
                    throw std::runtime_error("Calibration changed during validation.");
                if (now.hostGuard) {
                    clearing=true;
                    publishing_=true;
                    recoveryGuard(false);
                    now.hostGuard=false;
                    if (!(acquisitionIdentity(time)==now))
                        throw std::runtime_error("Calibration changed while releasing delivery protection.");
                    publishing_=false;
                }
                guard_=std::monostate{};
            }
        } catch (const std::exception& e) {
            publishing_=false;
            try { if (clearing || !flag("publicationUnsafe",time)) protect(); }
            catch (...) { protect(); }
            if (consent) inspectorError(name,e.what());
            return;
        }
        invalidateRenderFeedback();
        requestSync();
        updateInspector(time);
    }

    void protect() {
        guard_=RequiresValidation{};
        try { recoveryGuard(true); } catch (...) {} // Host may refuse even the protective write.
    }

    void restoreEffective(const Mirrors& prior,const std::string& record,bool marker,bool protectedState,double t) {
        // Retry the read/verification phase once for a transient getter failure.
        for (int attempt=0;;++attempt) {
            try {
                const auto now=mirrors(t);
                if (now!=prior || string("decoderRecord",t)!=record || flag("recordLocked",t)!=marker) {
                    recoveryGuard(true);
                    for (const auto& [key,v]:prior) {
                        if (now.at(key)==v) continue;
                        try {
                            if (const auto* b=std::get_if<bool>(&v)) fetchBooleanParam(key)->setValue(*b);
                            else if (const auto* d=std::get_if<double>(&v)) fetchDoubleParam(key)->setValue(*d);
                            else if (const auto* text=std::get_if<std::string>(&v)) fetchStringParam(key)->setValue(*text);
                            else if (key.rfind("native",0)==0 || key.rfind("picture",0)==0)
                                fetchIntParam(key)->setValue(std::get<int>(v));
                            else fetchChoiceParam(key)->setValue(std::get<int>(v));
                        } catch (...) {} // A setter may have applied the value.
                    }
                    if (string("decoderRecord",t)!=record) try { record_->setValue(record); } catch (...) {}
                    if (flag("recordLocked",t)!=marker) try { marked_->setValue(marker); } catch (...) {}
                    if (mirrors(t)!=prior || string("decoderRecord",t)!=record || flag("recordLocked",t)!=marker)
                        throw std::runtime_error("Host failed to restore project calibration.");
                }
                if (flag("publicationUnsafe",t)!=protectedState) recoveryGuard(protectedState);
                return;
            } catch (...) {
                if (attempt) throw;
            }
        }
    }

    struct Slots {
        std::string record;
        bool marker,flat,negative,reference,wb;
        int mode,rectangle;
        bool operator==(const Slots& b) const {
            return record==b.record && marker==b.marker && flat==b.flat && negative==b.negative &&
                reference==b.reference && wb==b.wb && mode==b.mode && rectangle==b.rectangle;
        }
    };

    Slots hostSlots(double t) {
        return {string("decoderRecord",t),flag("recordLocked",t),flag("flatEnabled",t),flag("negative",t),
            flag("referenceView",t),flag("scannerWB",t),choice("flatMode",t),choice("viewerRectangle",t)};
    }

    void setGuard(bool value) {
        auto* guard=fetchBooleanParam("publicationUnsafe");
        guard->setValue(value);
        if (guard->getValue()!=value) throw std::runtime_error("Unverified project calibration guard.");
    }

    void recoveryGuard(bool value) {
        // During recovery, readback decides whether a reported failure matters.
        try { setGuard(value); return; } catch (...) {}
        try {
            if (fetchBooleanParam("publicationUnsafe")->getValue()==value) return;
        } catch (...) {}
        setGuard(value);
    }

    void writeSlots(const Slots& target,double t,bool restoring) {
        // Attempt every restoration even if a setter reports failure after applying it.
        const auto write=[&](auto fn) { try { fn(); } catch (...) { if (!restoring) throw; } };
        if (flag("flatEnabled",t)!=target.flat) write([&]{fetchBooleanParam("flatEnabled")->setValue(target.flat);});
        if (flag("scannerWB",t)!=target.wb) write([&]{fetchBooleanParam("scannerWB")->setValue(target.wb);});
        if (flag("negative",t)!=target.negative) write([&]{fetchBooleanParam("negative")->setValue(target.negative);});
        if (choice("flatMode",t)!=target.mode) write([&]{fetchChoiceParam("flatMode")->setValue(target.mode);});
        if (flag("referenceView",t)!=target.reference) write([&]{fetchBooleanParam("referenceView")->setValue(target.reference);});
        if (choice("viewerRectangle",t)!=target.rectangle) write([&]{fetchChoiceParam("viewerRectangle")->setValue(target.rectangle);});
        if (string("decoderRecord",t)!=target.record) write([&]{record_->setValue(target.record);});
        if (!restoring || flag("recordLocked",t)!=target.marker) write([&]{marked_->setValue(target.marker);});
        if (!(hostSlots(t)==target)) throw std::runtime_error("Host failed to restore or verify calibration controls.");
    }

    void restoreSlots(const Slots& prior,double t) {
        const bool keepGuard=deliveryProtected(t);
        publishing_=true;
        try {
            if (!(hostSlots(t)==prior)) {
                setGuard(true);
                writeSlots(prior,t,true);
                setGuard(keepGuard);
            }
            publishing_=false;
        } catch (...) {
            // The host already installed the proposed choice before the action.
            // Abort the edit but finish restoring the verified working mode.
            try {
                recoveryGuard(true);
                writeSlots(prior,t,true);
                recoveryGuard(keepGuard);
            } catch (...) { protect(); }
            publishing_=false;
            throw;
        }
    }

    void publish(const DecoderState& next,double t,std::optional<bool> referenceView={},
                 int rectangle=0,bool reset=false,std::optional<FlatMode> selected={},bool detected=false) {
        const auto before=hostSlots(t);
        auto after=before;
        const auto candidate=next.serialize();
        // Preflight before touching any persistent host slots or the safety flag.
        if (next.supportsBalance() && DecoderState::deserialize(candidate).serialize()!=candidate)
            throw std::runtime_error("Cannot reopen the proposed roll calibration.");
        after.record=encodeFlatState(candidate);
        after.marker=true;
        if (selected) after.mode=*selected==FlatMode::BrightnessOnly;
        after.flat=next.settings().flat!=FlatMode::Bypass;
        after.negative=next.settings().negative;
        after.wb=next.settings().scannerWB;
        if (referenceView) { after.reference=*referenceView; after.rectangle=rectangle; }
        const bool previouslyUnsafe=deliveryProtected(t);
        if (!reset && !previouslyUnsafe && after==before) return;
        publishing_=true;
        try {
            setGuard(true);
            if (detected) {
                const auto& input=*next.settings().input;
                if (input.acquisition==Acquisition::Other) {
                    fetchIntParam("nativeWidth")->setValue(input.capture.width);
                    fetchIntParam("nativeHeight")->setValue(input.capture.height);
                } else {
                    fetchChoiceParam("scannerInput")->setValue(managedInput);
                    fetchChoiceParam("acquisition")->setValue(int(input.acquisition));
                    fetchChoiceParam("curve")->setValue(int(next.settings().model));
                    fetchChoiceParam("policy")->setValue(int(next.settings().policy));
                    fetchDoubleParam("rollStops")->setValue(startingBrightness+scalar("brightness",t));
                }
                syncScannerChoices(t);
            }
            writeSlots(after,t,false);
            if (detected && !coherentEnvelope(after.record,after.marker,t))
                throw std::runtime_error("Could not save the scan size. Detect again at Full.");
            if (previouslyUnsafe && (!coherentEnvelope(after.record,after.marker,t) || !(hostSlots(t)==after)))
                throw std::runtime_error("Cannot verify the recovered calibration controls.");
            setGuard(false);
            guard_=std::monostate{};
        } catch (...) {
            try {
                try { writeSlots(before,t,true); }
                catch (const OFX::Exception::Suite&) { writeSlots(before,t,true); }
                recoveryGuard(previouslyUnsafe);
                if (previouslyUnsafe) guard_=RequiresValidation{};
            } catch (...) {
                protect();
            }
            publishing_=false;
            if (locallyProtected()) throw std::runtime_error("Host failed to restore project calibration. Reset locks or reopen a verified project.");
            throw;
        }
        publishing_=false;
        invalidateRenderFeedback();
    }

    int choice(const char* key,double time) {
        int value; fetchChoiceParam(key)->getValueAtTime(time,value); return value;
    }
    bool flag(const char* key,double time) { return fetchBooleanParam(key)->getValueAtTime(time); }
    double scalar(const std::string& key,double time) { return fetchDoubleParam(key)->getValueAtTime(time); }
    std::string string(const char* key,double time) {
        std::string s; fetchStringParam(key)->getValueAtTime(time,s); return s;
    }
    RGB triple(std::string key,double time) {
        return {float(scalar(key+"R",time)),float(scalar(key+"G",time)),float(scalar(key+"B",time))};
    }
    Rectangle region(int index,double time) {
        const auto& n=Regions::names[index];
        const auto edge=[&](int i) { return fetchIntParam(n[i])->getValueAtTime(time); };
        return {edge(0),edge(1),edge(2),edge(3)};
    }

    // Compare effective fields before configure() can invalidate either grade.
    // A render has no edit authority. It checks active settings only, whereas a
    // write must also preserve the dormant response stored in the same record.
    static void checkChanges(const DecoderSettings& a,const DecoderSettings& b,
                             const Edits& edits,bool separate,bool rendering=false)
    {
        const auto owns=[&](const char* field) { return edits.count(field)!=0; };
        const auto require=[](bool ok) {
            if (!ok) throw std::invalid_argument("Incomplete grade restore. Restore the saved settings before editing.");
        };
        require(a.output==b.output || owns("outputTransfer"));
        const bool bypass=(a.flat==FlatMode::Bypass)!=(b.flat==FlatMode::Bypass);
        require(a.flat==b.flat || owns(bypass?"flatEnabled":"flatMode"));
        require(a.reversal==b.reversal || owns("filmPolarity"));
        require(a.scannerWB==b.scannerWB || owns("scannerWB"));
        require(a.reversalMono==b.reversalMono || owns("reversalMono"));
        require(a.reversalStops==b.reversalStops || owns("reversalStops"));
        require(bool(b.input));
        const auto& from=*a.input;
        const auto& to=*b.input;
        const bool capture=from.acquisition!=to.acquisition && (owns("acquisition") || owns("scannerPreset"));
        require(from.acquisition==to.acquisition || capture);
        require(from.capture.width==to.capture.width || capture || owns("nativeWidth"));
        require(from.capture.height==to.capture.height || capture || owns("nativeHeight"));
        const auto& x=from.reconstruction;
        const auto& y=to.reconstruction;
        const auto preset=[](const ReconstructionSettings& r) {
            static const auto native=scannerInput(ScannerInputPreset::Native,"").decodedSource;
            if (r.decodedSource==native) return ScannerInputPreset::Native;
            if (r.decodedSource==managedTechnicalV1) return ScannerInputPreset::FilmkornTechnicalV1;
            return ScannerInputPreset::Custom;
        };
        const bool transform=preset(x)!=preset(y) &&
            (owns("scannerPreset") || owns("scannerInput") || owns("customInput"));
        require(x.scannerDomain==y.scannerDomain || owns("setup") ||
                (transform && preset(y)!=ScannerInputPreset::Custom &&
                 y.scannerDomain.scannerSetup==scannerSetupName(preset(y),"")));
        require(x.decodedSource==y.decodedSource || transform ||
                (owns("setup") && preset(x)==ScannerInputPreset::Custom && preset(x)==preset(y)));
        require((x.blackLevel==y.blackLevel && x.decodedBlack==y.decodedBlack &&
                 x.inverse==y.inverse && x.scale==y.scale) || owns("custom") || transform);

        if (rendering && !b.negative) return;
        require(a.model==b.model || owns("curve") || owns("filmResponse"));
        require(bool(a.monochrome)==bool(b.monochrome) || owns("filmType"));
        if (a.monochrome && b.monochrome)
            require(a.monochrome->gamma==b.monochrome->gamma || owns("linkedGamma"));
        const char* channels[]={"gammaR","gammaG","gammaB"};
        const char* weights[]={"monoWeightsR","monoWeightsG","monoWeightsB"};
        for (int c=0;c<3;++c) {
            require(a.weights[c]==b.weights[c] || owns(weights[c]));
            require(a.color[c].minimumTransmission==b.color[c].minimumTransmission || owns("minTransmission"));
            require(a.color[c].gamma==b.color[c].gamma || owns("channelResponse") ||
                    owns(separate?channels[c]:"linkedGamma"));
        }
    }

    DecoderSettings settings(double time,const DecoderState& saved,const Edits& edits={},
                             std::optional<ScannerSelection> detected={},Geometry presented={})
    {
        DecoderSettings s;
        const int scanner=detected ? detected->input : choice("scannerInput",time);
        if (scanner) {
            if (scanner==1) throw std::invalid_argument("Retired linear scanner. Use the original build or start a new setup.");
            if (scanner<nativeInput || scanner>managedInput)
                throw std::invalid_argument("Select a supported scanner input");
            const auto preset=scanner==managedInput ? ScannerInputPreset::FilmkornTechnicalV1 :
                scanner==matrixInput ? ScannerInputPreset::Custom : ScannerInputPreset::Native;
            const auto acquisition=detected ? detected->capture : static_cast<Acquisition>(choice("acquisition",time));
            const auto native=nativeCapture(acquisition);
            const Geometry capture=detected ? presented : native ? *native : Geometry{0,0,fetchIntParam("nativeWidth")->getValueAtTime(time),
                                                                    fetchIntParam("nativeHeight")->getValueAtTime(time)};
            const auto setup=scannerSetupName(preset,string("setup",time));
            // Preserve the internal calibration key without an editable roll name.
            const auto& prior=saved.settings().input;
            s.input=DecoderInput{capture,scannerInput(preset,setup,string("custom",time)),acquisition,
                                 prior ? prior->roll : "Current roll"};
            if (scanner==managedInput) s.input->reconstruction.decodedSource=managedTechnicalV1;
            auto picture=region(2,time);
            if (!saved.processesFullCapture() && (picture.right || picture.bottom || picture.left || picture.top)) s.picture=picture;
        }
        s.flat=flag("flatEnabled",time) ? (choice("flatMode",time) ? FlatMode::BrightnessOnly : FlatMode::FullRGB)
                                        : FlatMode::Bypass;
        const int polarity=choice("filmPolarity",time);
        if (polarity<0 || polarity>1 || (polarity && !saved.supportsBalance()))
            throw std::invalid_argument("Use a fresh Decoder for Reversal.");
        s.reversal=polarity==1;
        // Negative edits cannot change the dormant Reversal grade.
        s.scannerWB=s.reversal ? flag("scannerWB",time) : saved.settings().scannerWB;
        s.reversalMono=s.reversal ? flag("reversalMono",time) : saved.settings().reversalMono;
        s.reversalStops=s.reversal ? float(scalar("reversalStops",time)) : saved.settings().reversalStops;
        // A polarity change always starts with inversion off. publish() updates
        // the host switch and the authenticated record in the same transaction.
        s.negative=(!edits.count("filmPolarity") || s.reversal==saved.settings().reversal) && flag("negative",time);
        s.policy=saved.supportsBrightnessAnchor() && saved.settings().input && !edits.count("policy") ?
            saved.settings().policy : static_cast<InversionPolicy>(choice("policy",time));
        s.output=static_cast<PositiveOutput>(choice("outputTransfer",time));
        s.model=static_cast<FilmCurve>(choice("curve",time));
        float k;
        if (saved.supportsBrightnessAnchor() && saved.settings().input) {
            k=saved.settings().color[0].scale;
            if (edits.count("brightness")) k=normalizationFromStops(saved.brightnessAnchor()+scalar("brightness",time));
            if (edits.count("exposure") || edits.count("rollStops")) k=normalizationFromStops(scalar("rollStops",time));
        } else k=normalizationFromStops(scalar("rollStops",time));
        const float gamma=float(scalar("linkedGamma",time)), floor=float(scalar("minTransmission",time));
        const auto gammas=flag("channelResponse",time) ? triple("gamma",time) : RGB{gamma,gamma,gamma};
        for (int c=0;c<3;++c) s.color[c]={gammas[c],k,floor};
        if (choice("filmType",time)) s.monochrome=ChannelCurve{gamma,k,floor};
        s.weights=triple("monoWeights",time);
        return s;
    }

    void reference(int rectangle)
    {
        fetchBooleanParam("referenceView")->setValue(true);
        fetchChoiceParam("viewerRectangle")->setValue(rectangle);
    }

    void finishReference()
    {
        fetchChoiceParam("viewerRectangle")->setValue(0);
        fetchBooleanParam("referenceView")->setValue(false);
    }

    static bool baseReady(const DecoderState& state)
    {
        return state.base() && state.settings().input
            && (state.settings().flat==FlatMode::Bypass || state.flat())
            && state.base()->value.inputKey==state.baseDependency();
    }

    // Keep the portable library's technical vocabulary out of the inspector.
    static std::string operatorMessage(std::string text)
    {
        const auto replace=[&](const std::string& from,const std::string& to) {
            for (size_t pos=0;(pos=text.find(from,pos))!=std::string::npos;pos+=to.size())
                text.replace(pos,from.size(),to);
        };
        replace("Film-base","Mask color");
        replace("film-base","mask color");
        replace("Film base","Mask color");
        replace("film base","mask color");
        replace("supply a base","sample the mask color");
        replace("Use Sample mask color for a small patch.","Use Film mask for a small sample.");
        replace("CPF","correction file");
        if (text.find("No coherent measurable film patch")!=std::string::npos)
            return "Could not sample the mask color. Try another frame or mark clear, unclipped film. "
                   "If flat-field correction is on, check the reference frame.";
        return text;
    }

    void inspectorError(const std::string& action,const std::string& reason,bool missingAperture=false)
    {
        const auto detail=operatorMessage(reason);
        std::fprintf(stderr,"Filmkorn Decoder: %s\n",detail.c_str());
        lastDiagnostic_=detail;
        fetchStringParam("lastError")->setValue(detail);
        std::string next=detail;
        if (action=="resumeDelivery") next="Still protected. See Last diagnostic.";
        else if (detail.find("Delivery protected")!=std::string::npos) next="Delivery protected. In Advanced,\nchoose Validate and resume delivery.";
        else if (detail.find("failed to restore")!=std::string::npos || detail.find("project calibration")!=std::string::npos)
            next="Reopen a verified project.";
        else if (action=="usePrevious") next="Previous correction unavailable.\nMeasure a new flat field.";
        else if (action=="recalculateBrightness" && detail=="Choose a frame with visible picture detail.")
            next="Brightness kept.\nChoose a frame with picture detail.";
        else if (action=="useAverageFrame" && (detail=="Choose a frame with visible picture detail." ||
                detail=="Move to a picture frame before setting brightness."))
            next="Roll settings kept.\nChoose a frame with picture detail.";
        else if ((action=="captureBlank" || action=="captureFlat") && drawing_ && drawing_->area==1)
            next="Auto failed. Draw one broad, clean area\nwith Open FX Overlay.";
        else if (detail=="Draw the sample area again on this frame.") next="Cancel and redraw on this frame.";
        else if (action=="manualBlank" && detail.find("broad area")!=std::string::npos)
            next="Draw a larger area. For a small sample,\nuse Film mask.";
        else if (action=="captureBlank" || action=="manualBlank")
            next="Check the blank and redraw the area.\nSee Advanced for details.";
        else if (missingAperture && action=="captureFlat")
            next="No empty gate detected. See Advanced.";
        else if (action=="startRoll" || action=="estimateAndEnable")
            next="Check Last diagnostic in Advanced.\nIf Negative is on, turn it off to retry.";
        else if (detail=="Move to a picture frame before setting brightness.") next="Enable Negative on a picture frame.";
        else if (detail==fullResolution) next="Use Full playback resolution.";
        else if (action=="detectCustom" || action=="detectFilmkorn" || action=="confirmSize")
            next="Size unchanged. Check Full and the\nnative timeline. See Last diagnostic.";
        else if (detail.find("native picture")!=std::string::npos)
            next="Redraw the picture area.";
        else if (detail.size()>38) {
            if (action=="useProfile") next="Choose a compatible correction file.";
            else if (action=="saveFlat") next="Choose a new writable correction file.";
            else if (action=="captureFlat") next="Gate capture failed. See Advanced.";
            else if (action=="measureBase" || action=="analyzeClear") next="Check clear film. See Advanced.";
            else if (action=="negative" || action=="analyzeAgain") next="Try another negative frame.";
            else next="Check the setup. See Advanced.";
        }
        status_->setValue(next);
        if (detail==fullResolution && flag("referenceView",0)) {
            const int area=action=="captureFlat" ? 0 : 1;
            auto* guide=fetchStringParam(drawGuides[area]);
            guide->setIsSecret(false);
            guide->setValue(fullResolution);
        }
    }

    struct Drawing {
        double time;
        Geometry raster;
        std::string binding;
        int area;
        bool blank;
    };
    std::optional<Drawing> drawing_;
    bool changingFlat_=false;
    std::shared_ptr<const CalibrationRecord> spatial_;
    std::string spatialBytes_;

    std::shared_ptr<const CalibrationRecord> setupSnapshot(const std::string& bytes) {
        if (!spatial_ || bytes!=spatialBytes_) {
            auto next=std::make_shared<const CalibrationRecord>(
                CalibrationRecord::deserialize(decodeHexState(bytes,5*1024*1024)));
            spatialBytes_=bytes;
            spatial_=std::move(next);
        }
        return spatial_;
    }

public:
    std::optional<std::array<double,4>> savedArea(double t,Geometry canvas) {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        if (!flag("showGateArea",t) || deliveryProtected(t) || drawingAt(t,canvas)) return {};
        const auto bytes=string("decoderRecord",t);
        if (!independentRecord(bytes)) return {};
        const auto live=readSetup(bytes,flag("recordLocked",t),t);
        const auto saved=setupSnapshot(bytes);
        if (!saved->gate() || !draftError(live).empty()) return {};
        return saved->mapping(PreviewRequest::native(canvas)).project(saved->gate()->profile.config.region);
    }

    void flatSelected(double time,Geometry raster) {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        if (drawingAt(time,raster) && drawing_->area==1 && spatial_)
            showFlatArea(time,*spatial_);
    }

    bool drawingAt(double time,Geometry raster) {
        std::lock_guard<std::recursive_mutex> lock(edits_);
        return drawing_ && drawing_->time==time && drawing_->raster==raster &&
            drawing_->binding==string("inputBinding",time) && choice("viewerRectangle",time)==drawing_->area;
    }
private:

    bool setupFamily(const std::string& bytes,bool marker,double t) {
        return independentRecord(bytes) || !string("inputBinding",t).empty() ||
            (bytes.empty() && !marker && !choice("scannerInput",t));
    }

    static int inputSlot(const CalibrationRecord& saved) {
        return saved.signal.kind==ScannerKind::Filmkorn ? managedInput :
            saved.signal.transform ? matrixInput : nativeInput;
    }

    // Bind drafts to the exact saved setup. A partial Undo must never turn
    // an incomplete matrix into a valid identity transform.
    static ScannerKind selectedKind(const Mirrors& controls) {
        const auto& binding=std::get<std::string>(controls.at("inputBinding"));
        if (binding.size()!=65 || (binding.front()!='F' && binding.front()!='C'))
            throw std::invalid_argument("Missing scanner selection. Restore the complete setup.");
        return binding.front()=='F' ? ScannerKind::Filmkorn : ScannerKind::Custom;
    }

    static std::string setupBinding(const std::string& bytes,const Mirrors& controls,ScannerKind kind) {
        const char tag=kind==ScannerKind::Filmkorn ? 'F' : 'C';
        auto key=tag+recordIdentity(bytes);
        for (auto k:{"scannerInput","customInput","policy","outputTransfer"})
            key+="|"+std::to_string(std::get<int>(controls.at(k)));
        for (auto k:{"setup","custom"}) key+="|"+contentDigest(std::get<std::string>(controls.at(k)));
        return tag+contentDigest(key);
    }

    static bool filmField(const std::string& field) {
        static const Edits fields{"negative","linkedGamma","filmResponse","filmType","minTransmission",
            "policy","brightness","channelResponse","reversalMono","reversalStops","compareLevels",
            "clearBlack","clearWhite","automaticArea","usePicture","lockNumeric"};
        return fields.count(field) || field.rfind("gamma",0)==0 || field.rfind("monoWeights",0)==0;
    }

    static void readFilmControls(FilmCalibration& f,const Mirrors& values) {
        const auto number=[&](const std::string& name){return float(std::get<double>(values.at(name)));};
        const auto selection=[&](const char* name) {
            const int v=std::get<int>(values.at(name));
            if (v!=0 && v!=1) throw std::invalid_argument("Unknown film setting.");
            return v;
        };
        f.negative=std::get<bool>(values.at("negative"));
        f.mono=selection("filmType")!=0;
        f.model=FilmCurve(selection("filmResponse"));
        f.gamma=number("linkedGamma");
        f.separate=std::get<bool>(values.at("channelResponse"));
        f.minimum=number("minTransmission");
        f.trim=number("brightness");
        f.reversalMono=std::get<bool>(values.at("reversalMono"));
        f.reversalTrim=number("reversalStops");
        for (int c=0;c<3;++c) {
            f.gammas[c]=number(std::string("gamma")+"RGB"[c]);
            f.weights[c]=number(std::string("monoWeights")+"RGB"[c]);
        }
    }

    static void checkFilmControls(const FilmCalibration& saved,const Mirrors& values) {
        FilmCalibration live;
        readFilmControls(live,values);
        if (saved.negative!=live.negative || saved.mono!=live.mono || saved.model!=live.model ||
            saved.separate!=live.separate || saved.minimum!=live.minimum || saved.trim!=live.trim ||
            saved.gamma!=live.gamma || saved.gammas!=live.gammas || saved.weights!=live.weights ||
            saved.reversalMono!=live.reversalMono || saved.reversalTrim!=live.reversalTrim ||
            std::get<int>(values.at("curve"))!=int(saved.model) ||
            float(std::get<double>(values.at("rollStops")))!=float(double(saved.anchor)+saved.trim))
            throw std::invalid_argument("Restore the complete film settings.");
    }

    ScannerRecipe readSetup(const std::string& bytes,bool marker,double t) {
        if (!marker || !independentRecord(bytes))
            throw std::invalid_argument("Missing scanner record or calibration marker. Restore the complete setup.");
        const auto snapshot=setupSnapshot(bytes);
        const auto& saved=*snapshot;
        if (choice("scannerInput",t)!=inputSlot(saved) || choice("policy",t)!=int(saved.policy) ||
            choice("outputTransfer",t)!=int(saved.output) || flag("negative",t)!=bool(saved.film && saved.film->negative) ||
            flag("flatEnabled",t)!=saved.enabled || choice("flatMode",t)!=int(saved.mode==FlatMode::BrightnessOnly) ||
            flag("referenceView",t) || flag("scannerWB",t) || choice("filmPolarity",t)!=int(saved.reversal))
            throw std::invalid_argument("Restore the complete scanner setup before editing.");
        const auto controls=mirrors(t);
        if (saved.film) checkFilmControls(*saved.film,controls);
        const auto live=liveRecipe(selectedKind(controls),controls);
        if (std::get<std::string>(controls.at("inputBinding"))!=setupBinding(bytes,controls,live.kind) ||
            ((live.kind!=saved.signal.kind || live.label!=saved.signal.label ||
              live.transform!=saved.signal.transform) && draftError(live).empty()))
            throw std::invalid_argument("Restore the complete scanner setup.");
        return live;
    }

    static ScannerRecipe liveRecipe(ScannerKind kind,const Mirrors& controls) {
        const auto transform=std::get<int>(controls.at("customInput"));
        if (transform<0 || transform>1) throw std::invalid_argument("Unknown input transform.");
        ScannerRecipe recipe{kind,std::get<std::string>(controls.at("setup")),{}};
        if (kind==ScannerKind::Custom && transform)
            recipe.transform=std::get<std::string>(controls.at("custom"));
        return recipe;
    }

    static std::string draftError(const ScannerRecipe& recipe) {
        try { (void)recipe.reconstruction(); }
        catch (const std::invalid_argument& e) { return e.what(); }
        return {};
    }

    void editSetup(double t,const std::string& bytes,bool marker,const Mirrors& prior,
                   const Edits& fields,unsigned long long generation,bool& setupPublication,
                   const CalibrationRecord* proposal,bool enable=false) {
        const bool film=fields.count("selectFilmkorn"), custom=fields.count("selectCustom");
        if ((film && custom) || (bytes.empty() && !film && !custom))
            throw std::invalid_argument("Choose one scanner input first.");
        for (const auto& k:fields)
            if (!selectionAction(k) && k!="startRoll" && k!="estimateAndEnable" && k!="setup" && k!="customInput" && k!="custom" &&
                k!="outputTransfer" && k!="resetLocks" && k!="flatMode" && k!="flatEnabled" &&
                k!="filmPolarity" && k!="matchGate" && !filmField(k) && !proposal)
                throw std::invalid_argument("Choose a scanner and a compatible measurement.");
        auto before=prior;
        if (verifiedRecord_!=bytes || verifiedMarker_!=marker || verifiedMirrors_.empty())
            throw std::invalid_argument("Restore the complete scanner setup before editing.");
        for (const auto& k:fields)
            if (before.count(k)) before.at(k)=verifiedMirrors_.at(k);
        if (before!=verifiedMirrors_ || marker==bytes.empty() ||
            (!bytes.empty() && std::get<std::string>(before.at("inputBinding"))!=setupBinding(bytes,before,selectedKind(before))))
            throw std::invalid_argument("The scanner controls changed during setup. Restore the complete setup.");
        std::optional<CalibrationRecord> old;
        if (marker) old=*setupSnapshot(bytes);
        const auto kind=film ? ScannerKind::Filmkorn : custom ? ScannerKind::Custom : selectedKind(before);
        auto target=prior;
        const auto recipe=liveRecipe(kind,target);
        const auto error=draftError(recipe);
        const bool draft=!error.empty();
        if (draft && !old)
            throw std::invalid_argument(error);
        const bool changed=!old || old->signal.kind!=kind || old->signal.label!=recipe.label ||
            old->signal.transform!=recipe.transform;
        auto next=changed && !draft ? CalibrationRecord::select(recipe) : old.value();
        if (old) next.roll=old->roll;
        if (proposal) next=*proposal;
        if (fields.count("resetLocks")) {
            next=CalibrationRecord::select(next.signal);
            if (old) next.roll=old->roll;
        }
        const int mode=std::get<int>(prior.at("flatMode")),polarity=std::get<int>(prior.at("filmPolarity"));
        if ((mode!=0 && mode!=1) || (polarity!=0 && polarity!=1))
            throw std::invalid_argument("Unknown spatial mode or film type.");
        next.mode=mode ? FlatMode::BrightnessOnly : FlatMode::FullRGB;
        next.reversal=polarity!=0;
        if (fields.count("flatEnabled")) next.enabled=std::get<bool>(prior.at("flatEnabled"));
        if (fields.count("matchGate")) {
            if (draft || !next.reversal || !next.gate() || next.hasFilmFlat() || !next.enabled || next.mode!=FlatMode::FullRGB)
                throw std::invalid_argument("Match empty gate needs Reversal and Full RGB correction.");
            next.matchedGate=next.matchedGate.empty() ? next.gate()->profile.identity : std::string{};
        }
        const bool update=enable || std::any_of(fields.begin(),fields.end(),filmField);
        if (update && draft) throw std::invalid_argument(error);
        if (fields.count("policy")) next.policy=InversionPolicy(std::get<int>(prior.at("policy")));
        const bool cleared=fields.count("resetLocks") || (changed && !draft && !proposal);
        // Reversal trim and monochrome belong to the operator, even without measured points.
        const bool manualReversal=std::get<bool>(prior.at("reversalMono")) ||
            std::get<double>(prior.at("reversalStops"))!=0.;
        if (!next.film && (update || (cleared && manualReversal))) next.film.emplace();
        if (next.film) {
            auto& f=*next.film;
            if (!proposal) readFilmControls(f,prior);
            if (cleared) {
                f.negative=false;
                f.trim=0;
            }
            if (enable) f.negative=true;
            if (fields.count("filmPolarity")) f.negative=false;
            if (fields.count("compareLevels")) f.bypass=!f.bypass;
            if (fields.count("clearBlack")) { f.black.reset(); next.forgetReference(ReferenceRole::Black); }
            if (fields.count("clearWhite")) { f.white.reset(); next.forgetReference(ReferenceRole::White); }
            if (fields.count("automaticArea")) f.statistics.reset();
            if (fields.count("usePicture")) {
                const auto g=extent(source_->getRegionOfDefinition(t));
                if (!drawingAt(t,g) || drawing_->area!=3) throw std::invalid_argument("Draw the statistics area again.");
                f.statistics=StatisticsArea{g,region(2,t)};
                target.at("viewerRectangle")=0;
            }
            if (fields.count("lockNumeric"))
                next=next.withNumericMask(triple("numericBase",t),string("baseProvenance",t));
            next.refreshFilm();
            const auto& saved=*next.film;
            target.at("negative")=saved.negative;
            target.at("curve")=int(saved.model);
            target.at("rollStops")=double(saved.anchor)+saved.trim;
            if (float(std::get<double>(prior.at("brightness")))!=saved.trim) target.at("brightness")=double(saved.trim);
        } else if (changed || fields.count("resetLocks")) {
            target.at("negative")=false;
            target.at("brightness")=0.;
            target.at("rollStops")=startingBrightness;
        }
        target.at("flatEnabled")=next.enabled;
        if (proposal || changed || fields.count("resetLocks")) target.at("viewerRectangle")=0;
        next.output=PositiveOutput(std::get<int>(prior.at("outputTransfer")));
        const auto data=next.serialize();
        (void)CalibrationRecord::deserialize(data);
        const auto encoded=encodeFlatState(data);
        target.at("policy")=int(next.policy);
        target.at("scannerInput")=inputSlot(next);
        target.at("inputBinding")=setupBinding(encoded,target,kind);
        if (abort() || generation!=generation_ || mirrors(t)!=prior || string("decoderRecord",t)!=bytes ||
            flag("recordLocked",t)!=marker || deliveryProtected(t))
            throw std::runtime_error("Scanner setup cancelled or changed.");
        if (prior==target && bytes==encoded) return;
        // The enclosing transaction restores the verified controls and both
        // record slots on any failure, including a setter that wrote then failed.
        setupPublication=true;
        setGuard(true);
        for (auto key:{"negative","flatEnabled"})
            if (prior.at(key)!=target.at(key)) fetchBooleanParam(key)->setValue(std::get<bool>(target.at(key)));
        for (auto key:{"brightness","rollStops"})
            if (prior.at(key)!=target.at(key)) fetchDoubleParam(key)->setValue(std::get<double>(target.at(key)));
        for (auto key:{"scannerInput","policy","viewerRectangle","curve"})
            if (prior.at(key)!=target.at(key)) fetchChoiceParam(key)->setValue(std::get<int>(target.at(key)));
        fetchStringParam("inputBinding")->setValue(std::get<std::string>(target.at("inputBinding")));
        if (bytes!=encoded) record_->setValue(encoded);
        marked_->setValue(true);
        const auto verify=[&] {
            if (abort() || generation!=generation_ || string("decoderRecord",t)!=encoded ||
                !flag("recordLocked",t) || mirrors(t)!=target || !coherentEnvelope(encoded,true,t))
                throw std::runtime_error("Could not verify the scanner setup.");
        };
        verify();
        setGuard(false);
        verify();
        invalidateRenderFeedback();
    }

    void showSetupActions(bool fresh) {
        // A slider can request a frame before its change callback. For new
        // setups the saved record triggers the redraw once the edit is complete.
        if (recordDrivesBrightness_!=fresh) {
            for (auto key:{"brightness","reversalStops"}) {
                try { fetchDoubleParam(key)->setEvaluateOnChange(!fresh); }
                catch (const OFX::Exception::Suite&) {
                    // Hosts with fixed redraw rules still get full validation.
                }
            }
            recordDrivesBrightness_=fresh;
        }
        fetchBooleanParam("showGateArea")->setIsSecret(true);
        fetchPushButtonParam("resumeDelivery")->setLabel(fresh ? "Validate scanner settings" : "Validate and resume delivery");
        for (auto k:{"selectFilmkorn","selectCustom"}) fetchPushButtonParam(k)->setIsSecret(!fresh);
        fetchChoiceParam("scannerPreset")->setIsSecret(fresh);
        fetchStringParam("scanSize")->setIsSecret(fresh);
        fetchBooleanParam("flatEnabled")->setIsSecret(fresh);
        fetchStringParam("flatStatus")->setIsSecret(fresh);
        fetchPushButtonParam("captureFlat")->setIsSecret(fresh);
        fetchGroupParam("flatSection")->setIsSecret(fresh);
        fetchGroupParam("coordinatesSection")->setIsSecret(fresh);
        fetchGroupParam("debug")->setIsSecret(fresh);
        fetchStringParam("setup")->setIsSecret(false);
        fetchChoiceParam("outputTransfer")->setIsSecret(false);
        for (auto key:{"captureBlank","manualBlank","drawBlank","startRoll","useAverageFrame","estimateAndEnable","cancelDrawing",
                       "changeFlat","cancelSample","replaceMask"}) fetchPushButtonParam(key)->setIsSecret(true);
        for (auto k:{"maskGroup","correctionGroup"}) fetchGroupParam(k)->setIsSecret(fresh);
        if (!fresh) {
            for (auto k:{"selectGate","selectBase","measureBase"}) fetchPushButtonParam(k)->setIsSecret(false);
            fetchPushButtonParam("analyzeClear")->setLabel("Measure unclipped clear film");
            fetchPushButtonParam("selectBase")->setLabel("Sample mask color");
            fetchPushButtonParam("measureBase")->setLabel("Use marked area as mask color");
        }
        fetchPushButtonParam("selectGate")->setLabel(fresh ? "Empty gate · draw area" : "Draw empty-gate area");
        fetchPushButtonParam("analyzeAgain")->setLabel(fresh ? "Replace group mask from picture" : "Analyze again");
        if (!fresh) fetchPushButtonParam("manualFlat")->setLabel("Use marked area as gate area");
        fetchPushButtonParam("usePrevious")->setLabel(fresh ? "Same setup · reuse correction" : "Use previous correction");
        fetchPushButtonParam("useProfile")->setLabel(fresh ? "Same setup – load correction" : "Load correction");
        if (!fresh) return;
        for (auto k:{"detectFilmkorn","detectCustom","confirmSize","cancelSize","usePrevious","analyzeAgain","matchGate"})
            fetchPushButtonParam(k)->setIsSecret(true);
        for (auto k:{"baseSection","brightnessSection","positiveSection","numericSection","pictureSection",
                     "limitsSection","wbSection","reversalLevels","levelDetails"})
            fetchGroupParam(k)->setIsSecret(true);
        for (auto k:{"nativeWidth","nativeHeight"}) fetchIntParam(k)->setIsSecret(true);
        for (auto k:{"acquisition","filmPolarity"}) fetchChoiceParam(k)->setIsSecret(true);
        for (auto k:{"scannerGuide","baseStatus","wbDetails"}) fetchStringParam(k)->setIsSecret(true);
        for (auto k:{"negative","reversalMono"}) fetchBooleanParam(k)->setIsSecret(true);
        for (auto k:{"brightness","reversalStops"}) fetchDoubleParam(k)->setIsSecret(true);
        fetchBooleanParam("negative")->setEnabled(false);
    }

    void showFilmControls(const CalibrationRecord* saved,double t,std::string& status) {
        const bool rev=saved && saved->reversal, neg=saved && !rev;
        const auto* f=saved && saved->film ? &*saved->film : nullptr;
        const bool ready=f && !f->pending();
        const auto label=[&](const char* key,const std::string& value) {
            if (string(key,t)!=value) fetchStringParam(key)->setValue(value);
        };
        const bool mask=f && f->hasBase();
        const bool on=f && f->negative;
        const int drawing=saved && drawing_ && drawing_->binding==string("inputBinding",t) &&
            drawing_->area==choice("viewerRectangle",t) ? drawing_->area : 0;
        const bool sample=neg && drawing==2;
        const bool starting=neg && !ready && !on && drawing!=1 && !sample;
        fetchBooleanParam("negative")->setIsSecret(!neg || (!ready && !on));
        fetchBooleanParam("negative")->setEnabled(neg);
        fetchPushButtonParam("startRoll")->setIsSecret(!starting || !mask);
        fetchPushButtonParam("useAverageFrame")->setIsSecret(!neg || !on || !ready || drawing);
        fetchPushButtonParam("estimateAndEnable")->setIsSecret(!starting || mask);
        fetchGroupParam("maskGroup")->setIsSecret(!neg || drawing==1);
        fetchStringParam("baseStatus")->setIsSecret(!neg);
        fetchPushButtonParam("selectBase")->setLabel("Draw a small mask sample");
        fetchPushButtonParam("selectBase")->setIsSecret(!neg || mask || drawing);
        fetchPushButtonParam("replaceMask")->setIsSecret(!neg || !mask || drawing);
        fetchPushButtonParam("measureBase")->setIsSecret(!sample);
        fetchPushButtonParam("measureBase")->setLabel(mask ? "Replace group mask only" : "Apply mask only");
        fetchPushButtonParam("cancelSample")->setIsSecret(!sample);
        fetchPushButtonParam("analyzeAgain")->setIsSecret(!neg || !mask || drawing);
        fetchPushButtonParam("analyzeClear")->setIsSecret(!neg || drawing);
        fetchPushButtonParam("analyzeClear")->setLabel(mask ? "Replace group mask from clear film" : "Measure mask from clear film");
        fetchDoubleParam("brightness")->setIsSecret(!neg || !ready);
        fetchBooleanParam("reversalMono")->setIsSecret(!rev);
        fetchDoubleParam("reversalStops")->setIsSecret(!rev);
        fetchGroupParam("reversalLevels")->setIsSecret(!rev);
        for (auto k:{"baseSection","positiveSection","numericSection","pictureSection","limitsSection"})
            fetchGroupParam(k)->setIsSecret(!neg);
        fetchGroupParam("brightnessSection")->setIsSecret(!neg || !ready);
        for (auto k:{"scanOutput","showProcessed","showPoint","acceptPoint","discardPoint"})
            fetchPushButtonParam(k)->setIsSecret(true);
        fetchChoiceParam("viewChoice")->setIsSecret(true);
        fetchStringParam("scanNotice")->setIsSecret(true);
        fetchChoiceParam("policy")->setIsSecret(!neg || saved->signal.kind!=ScannerKind::Filmkorn);
        fetchDoubleParam("minTransmission")->setIsSecret(!neg || saved->policy!=InversionPolicy::Strict);
        fetchPushButtonParam("automaticArea")->setIsSecret(!neg);
        fetchPushButtonParam("recalculateBrightness")->setIsSecret(!neg || !ready);
        fetchPushButtonParam("recalculateBrightness")->setEnabled(ready);
        for (auto c:{"R","G","B"}) {
            fetchDoubleParam(std::string("gamma")+c)->setIsSecret(!flag("channelResponse",t));
            fetchDoubleParam(std::string("monoWeights")+c)->setIsSecret(!choice("filmType",t));
        }
        if (!saved) return;
        const auto guide=[&](const char* key,bool active,const char* hint) {
            fetchStringParam(key)->setIsSecret(!active);
            if (active) label(key,hint);
        };
        guide("levelDrawing",rev && drawing==2,"Use Open FX Overlay to mark an area, then set black or white.");
        guide("baseDrawing",sample,"Use Open FX Overlay on clear film.\nAvoid holes, printing and clipped areas.");
        guide("pictureDrawing",neg && drawing==3,"Use Open FX Overlay to mark picture detail. Leave out borders and splices.");
        const auto point=[&](ReferenceRole role) -> std::string {
            const auto ref=saved->reference(role);
            if (!ref) return "Not set";
            std::string result=ref->origin==ReferenceOrigin::Marked ? "✅ Marked" :
                ref->origin==ReferenceOrigin::Margin ? "✅ Film margin" : "Picture estimate";
            if (ref->clipping==ClipEvidence::Unknown) result+=" · clipping unknown";
            return result;
        };
        if (rev) {
            label("blackStatus",point(ReferenceRole::Black));
            label("whiteStatus",point(ReferenceRole::White));
            fetchStringParam("pointStatus")->setIsSecret(true);
            fetchPushButtonParam("compareLevels")->setLabel(f && f->bypass ? "Enable film levels" : "Disable film levels");
            for (auto k:{"showBlack","clearBlack"}) fetchPushButtonParam(k)->setEnabled(f && f->black);
            for (auto k:{"showWhite","clearWhite"}) fetchPushButtonParam(k)->setEnabled(f && f->white);
            status+=f && f->bypass ? "\nFilm levels off" : "\nReversal";
        } else {
            const auto ref=saved->reference(ReferenceRole::FilmBase);
            const bool paired=ref && saved->hasFilmFlat() && ref->origin==ReferenceOrigin::ClearFilm &&
                ref->sourceDigest==saved->reference(ReferenceRole::Gate)->sourceDigest;
            label("baseStatus",f && f->numeric ? "✅ Entered values" : !ref ? "No mask saved" :
                paired ? "✅ Measured on blank negative" :
                ref->origin==ReferenceOrigin::ClearFilm ? "✅ Measured on clear film" :
                ref->origin==ReferenceOrigin::Marked ? "✅ Measured in sample" :
                ref->origin==ReferenceOrigin::Margin ? "Estimated from margin" : "Estimated from picture");
            label("pictureStatus",f && f->statistics ? "✅ Marked statistics area" : "Automatic statistics area");
            if (f && f->negative) {
                if (!ready) status+="\nSetup incomplete. Turn Negative off,\nthen retry on a picture at Full.";
                else {
                    if (f->brightness==FilmCalibration::Brightness::Fallback)
                        status+=f->balance==FilmCalibration::Balance::Fallback ?
                            "\nDefault brightness and balance" : "\nDefault brightness";
                    else if (f->balance==FilmCalibration::Balance::Measured)
                        status+="\n✅ Brightness and balance saved";
                    else status+=f->balance==FilmCalibration::Balance::Fallback ?
                        "\nBrightness saved · neutral balance" : "\n✅ Roll brightness saved";
                }
            } else if (ready) status+="\nNegative off · roll settings saved";
            else if (paired) status+="\n✅ Mask and flat field correction configured.\nselect a well exposed frame and then Enable Negative.";
            else if (mask) status+="\nMove to a representative picture\nat Full to enable Negative.";
            else if (saved->hasFilmFlat()) status+="\nLighting saved. Sample this roll’s\nmask or estimate it on a picture.";
            else if (saved->gate()) status+="\nSample clear film or estimate the mask\non a representative picture.";
            else status+="\nUse blank negative for lighting and mask,\nor estimate the mask on a picture at Full.";
            if (drawing==1 && (!on || ready)) status="Use original media at Full.\nCheck that the frame has no bars.";
            if (sample && (!on || ready)) status="Sample clear film at Full.\nThe lighting correction stays unchanged.";
            if (ref && ref->clipping==ClipEvidence::Unknown && !drawing && (!on || ready))
                status+="\nMask clipping unknown.";
        }
    }

    void showFlatArea(double t,const CalibrationRecord& saved) {
        const bool blank=drawing_->blank;
        const bool drawn=withinCapture(region(0,t),drawing_->raster);
        const bool replace=saved.gate() || (blank && saved.film && saved.film->hasBase());
        fetchPushButtonParam(blank ? "captureBlank" : "captureFlat")->setIsSecret(drawn);
        auto* apply=fetchPushButtonParam(blank ? "manualBlank" : "manualFlat");
        const char* hint;
        if (drawn) {
            apply->setLabel("Use this area");
            hint=blank ? (replace ? "Area selected.\nThis replaces the lighting correction\nand mask color for this whole group." :
                                    "Area selected.\nThis sets illumination evenness\nand mask color for this film roll.") :
                         (replace ? "Area selected. This replaces the\nlighting correction for this group." :
                                    "Area selected. This corrects\nuneven light only.");
        } else if (blank) {
            apply->setLabel(replace ? "Replace lighting correction and mask" : "Correct lighting and set mask");
            hint="Draw on blank film with Open FX Overlay.\nAvoid holes, printing and clipping.";
        } else {
            apply->setLabel(replace ? "Replace lighting correction" : "Apply empty gate");
            hint="Draw with Open FX Overlay.\nUse an empty gate without clipping.";
        }
        if (string("gateDrawing",t)!=hint) fetchStringParam("gateDrawing")->setValue(hint);
    }

    void refreshSetup(const std::string& bytes,bool marker,double t) {
        verifiedMirrors_.clear();
        const bool blank=bytes.empty() && !marker && string("inputBinding",t).empty();
        bool custom=false,ready=false;
        std::shared_ptr<const CalibrationRecord> saved;
        std::string status="Select a scanner first",detail;
        if (!blank) {
            const auto live=readSetup(bytes,marker,t);
            custom=live.kind==ScannerKind::Custom;
            const auto draft=draftError(live);
            saved=setupSnapshot(bytes);
            ready=draft.empty() && !deliveryProtected(t);
            const bool calibrated=ready && !saved->reversal && saved->gate() && saved->film && saved->film->hasBase();
            status=custom ? "Custom Linear Input" : calibrated ? "" : "Filmkorn Raw Scanner";
            if (!draft.empty()) status+="\nFinish the scanner settings in Advanced.";
            detail=draft;
        }
        showFilmControls(ready ? saved.get() : nullptr,t,status);
        if (!status.empty() && status.front()=='\n') status.erase(0,1);
        const bool locked=ready && saved->gate();
        const bool previous=ready && previous_.available(*saved);
        fetchBooleanParam("showGateArea")->setIsSecret(!locked);
        fetchChoiceParam("filmPolarity")->setIsSecret(!ready);
        const bool active=ready && drawing_ && drawing_->binding==string("inputBinding",t) &&
            drawing_->area==1 && choice("viewerRectangle",t)==1;
        const bool blankArea=active && drawing_->blank;
        const bool sampling=ready && drawing_ && drawing_->area==2 && !saved->reversal &&
            drawing_->binding==string("inputBinding",t) && choice("viewerRectangle",t)==2;
        const bool choosing=ready && !active && !sampling && (!locked || changingFlat_);
        fetchGroupParam("correctionGroup")->setIsSecret(!ready);
        fetchBooleanParam("flatEnabled")->setIsSecret(!locked || active);
        fetchStringParam("flatStatus")->setIsSecret(!ready);
        fetchPushButtonParam("changeFlat")->setIsSecret(!locked || active || sampling || changingFlat_);
        fetchPushButtonParam("cancelDrawing")->setIsSecret(!active && !(locked && changingFlat_));
        fetchPushButtonParam("drawBlank")->setIsSecret(!choosing || saved->reversal);
        fetchPushButtonParam("selectGate")->setIsSecret(!choosing);
        fetchPushButtonParam("usePrevious")->setIsSecret(!previous || !choosing);
        fetchGroupParam("flatSection")->setIsSecret(!ready);
        fetchPushButtonParam("forgetPrevious")->setIsSecret(!previous);
        fetchPushButtonParam("saveFlat")->setIsSecret(!locked);
        if (!blankArea) fetchPushButtonParam("captureBlank")->setIsSecret(true);
        if (!active || blankArea) fetchPushButtonParam("captureFlat")->setIsSecret(true);
        fetchPushButtonParam("captureFlat")->setLabel(locked ? "Auto · replace empty gate" : "Auto · set empty gate");
        fetchPushButtonParam("manualFlat")->setIsSecret(!active || blankArea);
        fetchPushButtonParam("manualBlank")->setIsSecret(!blankArea);
        const bool replace=locked || (ready && saved->film && saved->film->hasBase());
        fetchPushButtonParam("captureBlank")->setLabel(replace ? "Auto · replace lighting and mask" : "Auto · set lighting and mask");
        fetchStringParam("gateDrawing")->setIsSecret(!active);
        fetchPushButtonParam("matchGate")->setIsSecret(!locked || saved->hasFilmFlat() || !saved->reversal || !saved->enabled ||
                                                       saved->mode!=FlatMode::FullRGB);
        fetchPushButtonParam("matchGate")->setEnabled(true);
        fetchPushButtonParam("matchGate")->setLabel(locked && !saved->matchedGate.empty() ?
            "Undo gate normalization" : "Match empty gate");
        if (ready) {
            const std::string info=locked ? std::string(saved->enabled ? "✅ " : "")+
                (saved->hasFilmFlat() ? "Blank negative" : "Empty gate")+
                (saved->enabled ? " · on" : " · off") : "No flat field saved";
            if (string("flatStatus",t)!=info) fetchStringParam("flatStatus")->setValue(info);
            if (active) showFlatArea(t,*saved);
        }
        if (ready && !monitoringAdvice_.empty()) status+="\n"+monitoringAdvice_;
        if (!displayedFailure().detail.empty() && ready) {
            status=displayedFailure().help;
            detail=displayedFailure().detail;
        }
        if (deliveryProtected(t)) {
            status="Check the restored scanner settings.";
            detail="Restore the complete setup and choose Validate scanner settings in Advanced.";
        }
        fetchChoiceParam("customInput")->setIsSecret(!custom);
        fetchStringParam("custom")->setIsSecret(!custom || !choice("customInput",t));
        fetchStringParam("setup")->setIsSecret(blank);
        fetchChoiceParam("outputTransfer")->setIsSecret(blank);
        if (string("status",t)!=status) status_->setValue(status);
        if (string("lastError",t)!=detail) fetchStringParam("lastError")->setValue(detail);
        lastDiagnostic_=detail;
        renderStatusDirty_=false;
        rememberControls(t);
    }

    void showScannerFields(double time)
    {
        const int scanner=choice("scannerInput",time);
        const bool custom=scanner==nativeInput || scanner==matrixInput;
        const bool other=custom && choice("acquisition",time)==0;
        fetchChoiceParam("customInput")->setIsSecret(!custom);
        fetchChoiceParam("acquisition")->setIsSecret(!custom);
        fetchStringParam("custom")->setIsSecret(scanner!=matrixInput);
        fetchIntParam("nativeWidth")->setIsSecret(!other);
        fetchIntParam("nativeHeight")->setIsSecret(!other);
    }

    // A partly entered custom input is editable but cannot be used for delivery.
    // Keep settings() strict for renders, protected recovery and completed edits.
    std::string scannerDraft(double time,const DecoderState& saved,const Mirrors* before=nullptr)
    {
        const auto dimension=[&](const char* key) {
            return before ? std::get<int>(before->at(key)) : fetchIntParam(key)->getValueAtTime(time);
        };
        const auto text=[&](const char* key) {
            return before ? std::get<std::string>(before->at(key)) : string(key,time);
        };
        const int scanner=choice("scannerInput",time);
        if ((scanner!=nativeInput && scanner!=matrixInput) || choice("acquisition",time)) return {};
        if (!dimension("nativeWidth") || !dimension("nativeHeight"))
            return "Detect scan size at Full, or enter width and height in Advanced → Scanner settings.";
        const auto& prior=saved.settings().input;
        if (!saved.supportsBalance() || scanner!=matrixInput ||
            (prior && prior->acquisition==Acquisition::Other)) return {};
        const auto name=text("setup");
        if (name.empty()) return "Enter a Scanner setup label for the custom matrix.";
        const auto transform=text("custom");
        try {
            const auto preset=ScannerInputPreset::Custom;
            const auto setup=scannerSetupName(preset,name);
            (void)ScannerSignalReconstruction(scannerInput(preset,setup,transform));
        } catch (const std::invalid_argument& e) {
            return e.what();
        }
        return {};
    }

    void syncScannerChoices(double time)
    {
        const int scanner=choice("scannerInput",time);
        const int preset=scannerPreset(scanner,static_cast<Acquisition>(choice("acquisition",time)));
        if (choice("customInput",time)!=int(scanner==matrixInput))
            fetchChoiceParam("customInput")->setValue(int(scanner==matrixInput));
        if (choice("scannerPreset",time)!=preset) fetchChoiceParam("scannerPreset")->setValue(preset);
    }

    void rememberControls(double time)
    {
        auto currentMirrors=mirrors(time);
        verifiedMarker_=flag("recordLocked",time);
        verifiedRecord_=encoded_;
        verifiedMirrors_=std::move(currentMirrors);
    }

    void refresh(double time,bool sampledMask=false)
    {
        const auto bytes=string("decoderRecord",time);
        const bool marker=flag("recordLocked",time);
        const bool fresh=setupFamily(bytes,marker,time);
        showSetupActions(fresh);
        if (fresh) {
            cached_.reset();
            encoded_=bytes;
            refreshSetup(bytes,marker,time);
            return;
        }
        spatial_.reset();
        spatialBytes_.clear();
        for (auto k:{"saveFlat","useProfile","forgetPrevious","scanOutput"}) fetchPushButtonParam(k)->setIsSecret(false);
        fetchChoiceParam("policy")->setIsSecret(false);
        showScannerFields(time);
        auto saved=snapshot(time);
        auto label=[&](const char* key,const std::string& value) {
            if (std::string_view(key)=="lastError") lastDiagnostic_=value;
            if (string(key,time)!=value) fetchStringParam(key)->setValue(value);
        };
        const int scanner=choice("scannerInput",time);
        const bool custom=scanner==nativeInput || scanner==matrixInput;
        const bool detect=saved->supportsBalance() && !candidate_ &&
            (!custom || choice("acquisition",time)==0);
        fetchPushButtonParam("detectFilmkorn")->setIsSecret(!detect || custom);
        fetchPushButtonParam("detectCustom")->setIsSecret(!detect || !custom);
        for (auto key:{"confirmSize","cancelSize"}) fetchPushButtonParam(key)->setIsSecret(!candidate_);
        const auto dimensions=[](Geometry g) {
            return std::to_string(g.width)+" × "+std::to_string(g.height);
        };
        const auto& locked=saved->settings().input;
        label("scanSize",candidate_ ? "Presented "+dimensions(candidate_->size)+"\nCheck Full, originals and native timeline."
            : locked ? "Saved "+dimensions(locked->capture) : "Set playback to Full on a native timeline.");
        const auto draft=scannerDraft(time,*saved);
        if (!draft.empty()) {
            // Rebuild this rollback point on reopen and after host history changes.
            // snapshot() above has already checked the guard and record.
            syncScannerChoices(time);
            rememberControls(time);
            fetchBooleanParam("negative")->setEnabled(false);
            label("status",candidate_ ? "Confirm Full and native framing." :
                detect && draft.find("Detect scan size")==0 ? "Choose Detect scan size at Full." : "Finish custom input.\nSee Advanced → Scanner settings.");
            publishedDiagnostic_=candidate_ ? "Check the presented size against the original media." : draft;
            label("lastError",publishedDiagnostic_);
            return;
        }
        const bool legacy=!saved->processesFullCapture();
        const auto state=saved->configure(settings(time,*saved));
        const auto& s=state.settings();
        bool ready=baseReady(state);
        const int area=choice("viewerRectangle",time);
        const bool ref=legacy && flag("referenceView",time);
        bool matchingFlat=state.flat() && s.input && state.flat()->profile.config.geometry==s.input->capture
            && filmBaseInputKey(state.flat()->profile.config.reconstruction)==filmBaseInputKey(s.input->reconstruction);
        label("flatStatus",!state.flat() ? "No reference captured" : !matchingFlat ? "Replace this reference" :
              s.flat==FlatMode::Bypass ? "Captured · off" : "Correction ready");
        if (legacy) label("baseStatus",ready ? "Measurement ready" : state.base() ? "Flat or scan changed. Measure again." : "Select clear, unexposed film.");
        if (!legacy) {
            std::string provenance="No mask color";
            if (ready) {
                provenance="Numeric mask color";
                if (state.reference()) {
                    constexpr const char* labels[]{"Measured via manual region","Measured via clear film",
                                                   "Estimated via film margin","Estimated via image content"};
                    provenance=labels[static_cast<unsigned>(state.reference()->origin)];
                }
            }
            label("baseStatus",provenance);
        }
        fetchChoiceParam("viewChoice")->setIsSecret(!legacy);
        fetchPushButtonParam("analyzeAgain")->setIsSecret(legacy || s.reversal);
        fetchPushButtonParam("analyzeClear")->setIsSecret(legacy || s.reversal);
        fetchPushButtonParam("manualFlat")->setIsSecret(legacy);
        fetchPushButtonParam("automaticArea")->setIsSecret(legacy);
        fetchPushButtonParam("captureFlat")->setLabel(legacy ? "Capture flat" : "Use this frame as empty gate");
        fetchPushButtonParam("usePicture")->setLabel(legacy ? "Use picture area" : "Use statistical area");
        fetchPushButtonParam("selectPicture")->setLabel(legacy ? "Draw picture area" : "Draw statistical area");
        if (legacy) label("pictureStatus",ref && area==3 ? "Drawing · then choose Use this area" :
              s.picture ? "Picture area set" : "Exclude holder and perforations.");
        fetchDoubleParam("minTransmission")->setIsSecret(s.policy!=InversionPolicy::Strict);
        for (auto c:{"R","G","B"}) {
            fetchDoubleParam(std::string("gamma")+c)->setIsSecret(!flag("channelResponse",time));
            fetchDoubleParam(std::string("monoWeights")+c)->setIsSecret(!s.monochrome);
        }
        if (!legacy) label("pictureStatus",state.analysisOverridden() ? "Manual statistical area" : "Automatic statistical area");
        const bool rev=s.reversal;
        fetchChoiceParam("filmPolarity")->setIsSecret(!saved->supportsBalance());
        fetchBooleanParam("negative")->setEnabled(!rev && (legacy || s.input.has_value() || s.negative));
        fetchBooleanParam("negative")->setIsSecret(rev);
        fetchStringParam("baseStatus")->setIsSecret(rev);
        fetchDoubleParam("brightness")->setIsSecret(rev);
        for (auto k:{"baseSection","brightnessSection","positiveSection","numericSection","pictureSection","limitsSection"})
            fetchGroupParam(k)->setIsSecret(rev);
        fetchGroupParam("maskGroup")->setIsSecret(rev);
        fetchGroupParam("reversalLevels")->setIsSecret(!rev);
        fetchGroupParam("levelDetails")->setIsSecret(!rev);
        fetchBooleanParam("reversalMono")->setIsSecret(!rev);
        fetchDoubleParam("reversalStops")->setIsSecret(!rev);
        fetchPushButtonParam("matchGate")->setIsSecret(!rev || !state.flat());
        const bool match=rev && !state.levels().gateIdentity.empty();
        const bool gateWB=match && s.flat==FlatMode::FullRGB;
        const bool color=rev && !s.reversalMono;
        fetchGroupParam("wbSection")->setIsSecret(!color);
        const bool showWBDetails=color && !gateWB && state.levels().scannerWhite;
        fetchStringParam("wbDetails")->setIsSecret(!showWBDetails);
        if (color) {
            const auto& w=state.levels().scannerWhite;
            const bool previous=s.input && previous_.whiteAvailable(*s.input);
            fetchBooleanParam("scannerWB")->setEnabled(w && !gateWB);
            for (auto k:{"captureWB","drawWB","markedWB"})
                fetchPushButtonParam(k)->setEnabled(s.input.has_value() && !gateWB);
            for (auto k:{"previousWB","forgetWB"})
                fetchPushButtonParam(k)->setIsSecret(!previous || gateWB);
            label("wbStatus",gateWB ? "Matched empty gate" : !w ? "Not set" :
                  w->manual ? "Marked area" : "Frame sample");
            if (showWBDetails) {
                const auto& g=state.levels().whiteGains[unsigned(s.flat)];
                std::ostringstream text;
                text<<w->cells.size()<<" patches\n"
                    <<std::fixed<<std::setprecision(3)<<"R "<<g[0]<<"  G "<<g[1]<<"  B "<<g[2]
                    <<(w->clippingKnown?"\nClipping checked":"\nClipping unknown");
                label("wbDetails",text.str());
            }
        }
        if (rev) {
            const auto& l=state.levels();
            const auto describe=[](const std::optional<ReversalPoint>& pt) {
                if (!pt) return "Not set";
                if (pt->manual) return "Manually selected";
                return pt->margin ? "Found in margin" : "Found in picture";
            };
            const auto details=[&](const std::optional<ReversalPoint>& pt) {
                if (!pt) return std::string("Not set");
                std::ostringstream text;
                text<<"Linear "<<std::setprecision(7)<<state.pointValue(*pt)
                    <<"\nOFX time "<<std::setprecision(10)<<pt->frame
                    <<(pt->clippingKnown?"\nClipping checked":"\nClipping unknown");
                return text.str();
            };
            label("blackStatus",describe(l.black));
            label("whiteStatus",describe(l.white));
            label("blackDetails",details(l.black));
            label("whiteDetails",details(l.white));
            fetchPushButtonParam("showBlack")->setIsSecret(!l.black);
            fetchPushButtonParam("showWhite")->setIsSecret(!l.white);
            // Earlier V8/V9 grades may contain a suggestion awaiting review.
            fetchStringParam("pointStatus")->setIsSecret(!l.proposal);
            for (auto k:{"showPoint","acceptPoint","discardPoint"})
                fetchPushButtonParam(k)->setIsSecret(!l.proposal);
            if (l.proposal) {
                auto detail=std::string(l.proposingWhite?"White · ":"Black · ")+describe(l.proposal);
                if (!l.proposal->clippingKnown) detail+="\nClipping unknown";
                label("pointStatus",detail);
            }
            fetchPushButtonParam("clearBlack")->setEnabled(bool(l.black));
            fetchPushButtonParam("clearWhite")->setEnabled(bool(l.white));
            fetchPushButtonParam("compareLevels")->setEnabled(bool(l.black || l.white));
            fetchPushButtonParam("compareLevels")->setLabel(l.bypass?"Enable film levels":"Disable film levels");
            fetchPushButtonParam("matchGate")->setEnabled(match || s.flat==FlatMode::FullRGB);
            fetchPushButtonParam("matchGate")->setLabel(match?"Undo gate normalization":"Match empty gate");
            if (match && s.flat==FlatMode::FullRGB) label("flatStatus","Empty gate normalized");
            if (area==2) label("levelDrawing","Enable Open FX Overlay. Mark an area, then use the corresponding sample button.");
        }
        fetchStringParam("levelDrawing")->setIsSecret(!rev || area!=2);
        for (int i=0;i<4;++i) {
            constexpr const char* sides[]{"left","top","right","bottom"};
            fetchIntParam(Regions::names[1][i])->setLabel(std::string(rev?"Film point ":"Mask color ")+sides[i]);
            fetchIntParam(Regions::names[2][i])->setIsSecret(rev);
        }
        std::string cacheDiagnostic;
        const bool previous=saved->supportsBrightnessAnchor() && s.input && previous_.available(*s.input,&cacheDiagnostic);
        std::string status;
        if (!s.input) status="Select a scanner first";
        else if (legacy) {
            if (!ready) status="Sample mask color.";
            else if (!s.picture) status="Draw the picture area.";
            else if (!s.negative) status="Conversion off";
            else status=ref ? "Conversion on · viewing scan" : "Mask color locked";
        } else if (s.negative) status=ready ? "Mask color locked" : "Sample the mask color first";
        else if (s.flat==FlatMode::Bypass && state.usesConfiguredScanner())
            status=s.output==PositiveOutput::Linear ? "Scanner · Linear" : "Scanner · Intermediate";
        else if (s.flat==FlatMode::Bypass) status="Scan passthrough";
        else status=state.selectsFlatOutput() && s.output==PositiveOutput::Intermediate
            ? "Flat only · Intermediate" : "Flat only · Linear";
        if (s.negative && ready && saved->supportsBalance() && saved->balanceInput() && !s.monochrome &&
            saved->brightnessOrigin()==DecoderState::BrightnessOrigin::RepresentativeFrame)
            status=saved->balance() ? "Mask color and balance locked" : "Mask color locked · no balance";
        if (previous && !saved->flat() && !s.negative)
            status="Previous correction available.\nUse only with the same optics.";
        if (s.negative && ready && saved->brightnessOrigin()==DecoderState::BrightnessOrigin::Fallback)
            status="Default brightness. Set from a\nscene in Advanced if needed.";
        if (s.negative && ready && !ref && s.policy==InversionPolicy::Strict && s.input &&
            s.input->acquisition!=Acquisition::Other)
            status="Strict enabled. For stripes,\nchoose Photographic in Debug.";
        if (state.supportsBrightnessAnchor() && s.negative && ready &&
            state.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending)
            status=state.supportsBalance() ? "Finish setup at Full. Switch\nNegative off, then on." :
                "Brightness pending. Retry on a native negative.";
        if (rev && s.input) {
            const auto& l=state.levels();
            status=s.reversalMono?"B&W reversal":"Color reversal";
            if (state.scannerWBActive()) status+=" · WB";
            if (l.proposal) status+="\nReview the suggested point.";
            else if (l.white || l.black) status+=l.bypass?" · Levels off":" · Levels set";
            if (match && s.flat!=FlatMode::FullRGB) status+="\nGate normalization inactive.";
        }
        if (!monitoringAdvice_.empty())
            status=monitoringAdvice_;
        const auto& failure=displayedFailure();
        if (!failure.detail.empty()) {
            status=failure.help;
            label("lastError",failure.detail);
        } else {
            const auto prior=string("lastError",time);
            if (sampledMask || prior.empty() || prior==publishedDiagnostic_ || prior==publishedCacheDiagnostic_)
                label("lastError",cacheDiagnostic);
            else label("lastError",operatorMessage(prior));
        }
        publishedCacheDiagnostic_=std::move(cacheDiagnostic);
        publishedDiagnostic_=failure.detail;
        renderStatusDirty_=false;
        label("status",candidate_ ? "Confirm Full and native framing." : status);
        fetchStringParam("scanNotice")->setIsSecret(!ref);
        fetchStringParam("scannerGuide")->setIsSecret(bool(s.input));
        if (choice("viewChoice",time)!=int(ref)) fetchChoiceParam("viewChoice")->setValue(int(ref));
        for (int i=0;i<3;++i) {
            auto* guide=fetchStringParam(drawGuides[i]);
            const bool drawing=(ref || !legacy) && area==i+1 && (!rev || i==0);
            guide->setIsSecret(!drawing);
            if (!drawing) continue;
            const char* instruction=i==0 ? "Mark the evenly lit gate, then capture the marked area." :
                                    i==1 ? "Mark clear, unclipped film. Choose Use marked area as mask color." :
                                           "Mark the exposed picture and apply the area.";
            std::string message="Under the viewer, turn on Open FX Overlay. ";
            if (!s.input) message="Choose a scanner first. ";
            else if (source_->isConnected()) {
                const auto rod=source_->getRegionOfDefinition(time);
                if (rod.x2-rod.x1!=s.input->capture.width || rod.y2-rod.y1!=s.input->capture.height)
                    message=std::string(fullResolution)+" "+message;
            }
            label(drawGuides[i],message+instruction);
        }
        fetchPushButtonParam("showProcessed")->setIsSecret(!ref);
        fetchPushButtonParam("recalculateBrightness")->setIsSecret(rev || !saved->supportsBrightnessAnchor());
        fetchPushButtonParam("recalculateBrightness")->setEnabled(s.negative && ready &&
            !(saved->supportsBalance() && saved->brightnessOrigin()==DecoderState::BrightnessOrigin::Pending));
        fetchPushButtonParam("usePrevious")->setIsSecret(!previous);
        fetchPushButtonParam("forgetPrevious")->setIsSecret(!previous);
        if (s.input) {
            if (saved->supportsBrightnessAnchor() && choice("policy",time)!=int(s.policy))
                fetchChoiceParam("policy")->setValue(int(s.policy));
            syncScannerChoices(time);
            double relative=scalar("rollStops",time)-startingBrightness;
            if (saved->supportsBrightnessAnchor()) {
                fetchDoubleParam("brightness")->setRange(-32.-saved->brightnessAnchor(),32.-saved->brightnessAnchor());
                const auto k=s.color[0].scale;
                const double total=std::log2(double(k));
                relative=std::log2(double(k)/normalizationFromStops(saved->brightnessAnchor()));
                if (std::abs(scalar("rollStops",time)-total)>1.e-7) fetchDoubleParam("rollStops")->setValue(total);
            }
            if (scalar("exposure",time)!=scalar("rollStops",time))
                fetchDoubleParam("exposure")->setValue(scalar("rollStops",time));
            if (scalar("brightness",time)!=relative) fetchDoubleParam("brightness")->setValue(relative);
            if (choice("filmResponse",time)!=choice("curve",time))
                fetchChoiceParam("filmResponse")->setValue(choice("curve",time));
        }
        rememberControls(time);
    }

#ifdef FILMKORN_METAL
    cineprint::metal::Renderer gpu_;
#endif
#ifdef FILMKORN_WINDOWS_GPU
    windows_gpu::Renderer windows_;
#endif
    Clip *source_,*output_;
    StringParam* record_;
    BooleanParam* marked_;
    StringParam* status_;
    PreviousCorrection previous_=PreviousCorrection::forUser();
    unsigned long long generation_=0;
    std::recursive_mutex edits_;
    struct PendingChange { double time; std::string name; };
    unsigned changeDepth_=0;
    struct SettingsGroup {
        std::optional<InstanceChangedArgs> edit;
        Edits fields;
        bool restore=false;
    } settingsGroup_;
    std::optional<PendingChange> pendingChange_;
    struct SizeCandidate {
        Geometry size;
        int scanner;
        double time;
        std::weak_ptr<const DecoderState> state;
        Mirrors controls;
    };
    std::optional<SizeCandidate> candidate_;
    Guard guard_;
    bool publishing_=false;
    std::optional<bool> recordDrivesBrightness_;
    PropertySet syncProperties_;
    const OfxMessageSuiteV2* messages_=nullptr;
    std::string monitoringAdvice_;
    std::string lastDiagnostic_;
    Mirrors verifiedMirrors_;
    std::string verifiedRecord_;
    bool verifiedMarker_=false;
    std::string encoded_;
    std::shared_ptr<const DecoderState> cached_;
    std::weak_ptr<const DecoderState> externalBypass_;
};

void Regions::flatSelected(ImageEffect& effect,double time,OfxPointI size)
{
    static_cast<DecoderEffect&>(effect).flatSelected(time,{0,0,size.x,size.y});
}

std::optional<std::array<double,4>> Regions::savedGate(ImageEffect& effect,double time,OfxPointI size)
{
    return static_cast<DecoderEffect&>(effect).savedArea(time,{0,0,size.x,size.y});
}

bool gateDrawing(ImageEffect& effect,double time,OfxPointI size)
{
    return static_cast<DecoderEffect&>(effect).drawingAt(time,{0,0,size.x,size.y});
}

mDeclarePluginFactory(Factory, {}, {})

void Factory::describe(ImageEffectDescriptor& d)
{
    d.setLabels("Filmkorn Decoder","Filmkorn Decoder","Filmkorn Decoder");
    d.setPluginGrouping("Filmkorn Decoder");
    d.addSupportedContext(eContextFilter);
    d.addSupportedBitDepth(eBitDepthFloat);
    d.setRenderThreadSafety(eRenderInstanceSafe);
    d.setHostFrameThreading(false);
    d.setTemporalClipAccess(getImageEffectHostDescription()->temporalClipAccess);
#ifdef FILMKORN_METAL
    describeMetal(d);
#elif defined(FILMKORN_WINDOWS_GPU)
    if (!std::getenv("FILMKORN_FORCE_CPU")) {
        const auto host=getImageEffectHostDescription();
        if (host->supportsCudaRender) {
            d.setSupportsCudaRender(true);
            d.setSupportsCudaStream(true);
        }
        if (host->supportsOpenCLRender && windows_gpu::hasOpenCL()) d.setSupportsOpenCLRender(true);
    }
#endif
    d.setSupportsTiles(false);
    d.setSupportsMultiResolution(false);
    if (rectangleOverlayAvailable()) d.setOverlayInteractDescriptor(new RectangleOverlayDescriptor<Regions,nativeDrawing>);
}

void Factory::describeInContext(ImageEffectDescriptor& d,ContextEnum)
{
    for (auto name:{kOfxImageEffectSimpleSourceClipName,kOfxImageEffectOutputClipName}) {
        auto* clip=d.defineClip(name);
        clip->addSupportedComponent(ePixelComponentRGBA);
        clip->setSupportsTiles(false);
        if (std::string(name)==kOfxImageEffectSimpleSourceClipName)
            clip->setTemporalClipAccess(getImageEffectHostDescription()->temporalClipAccess);
    }
    auto* page=d.definePageParam("Controls");
    auto group=[&](const char* key,const char* label,bool open) {
        auto* g=d.defineGroupParam(key); g->setLabel(label); g->setOpen(open); page->addChild(*g); return g;
    };
    auto* inputGroup=group("inputGroup","Input",true);
    auto* correction=group("correctionGroup","Scanner correction (optional)",true);
    auto* maskGroup=group("maskGroup","Film mask",true);
    auto* basic=group("workflow","Roll setup",true);
    auto* advanced=group("advanced","Advanced",false);
    auto section=[&](const char* key,const char* label,GroupParamDescriptor* parent) {
        auto* g=d.defineGroupParam(key);
        g->setLabel(label); g->setParent(*parent); g->setOpen(false);
        return g;
    };
    auto* debug=section("debug","Diagnostics",advanced);
    auto place=[&](ValueParamDescriptor* p,const std::string& label,GroupParamDescriptor* parent,bool active=true) {
        p->setLabel(label); p->setParent(*parent); p->setAnimates(false);
        p->setEvaluateOnChange(active);
        if (active) p->setCacheInvalidation(eCacheInvalidateValueAll);
    };
    auto select=[&](const char* key,const char* label,std::initializer_list<const char*> names,
                    GroupParamDescriptor* parent,int def=0,bool active=true) {
        auto* p=d.defineChoiceParam(key);
        for (auto n:names) p->appendOption(n);
        place(p,label,parent,active); p->setDefault(def); return p;
    };
    auto text=[&](const char* key,const char* label,const char* value,GroupParamDescriptor* parent,bool active=true) {
        auto* p=d.defineStringParam(key); place(p,label,parent,active); p->setDefault(value); return p;
    };
    auto check=[&](const char* key,const char* label,GroupParamDescriptor* parent,bool active=true) {
        auto* p=d.defineBooleanParam(key); place(p,label,parent,active); p->setDefault(false); return p;
    };
    auto button=[&](const char* key,const char* label,GroupParamDescriptor* parent) {
        auto* p=d.definePushButtonParam(key); p->setLabel(label); p->setParent(*parent); return p;
    };
    auto integer=[&](const char* key,const std::string& label,int initial,bool active,GroupParamDescriptor* parent) {
        auto* p=d.defineIntParam(key); place(p,label,parent,active); p->setRange(0,maxCaptureSide);
        p->setDisplayRange(0,maxCaptureSide); p->setDefault(initial); return p;
    };
    auto number=[&](const std::string& key,const std::string& label,double initial,double lo,double hi,
                    double displayLo,double displayHi,GroupParamDescriptor* parent,bool active=true) {
        auto* p=d.defineDoubleParam(key); place(p,label,parent,active);
        p->setRange(lo,hi); p->setDisplayRange(displayLo,displayHi); p->setDefault(initial); p->setDigits(8); return p;
    };
    auto pluginWrites=[](ValueParamDescriptor* p) {
        p->getPropertySet().propSetInt(kOfxParamPropPluginMayWrite,1,false);
    };
    auto label=[&](const char* key,const char* title,const char* initial,GroupParamDescriptor* parent) {
        auto* p=text(key,title,initial,parent,false);
        p->setStringType(eStringTypeLabel); pluginWrites(p); p->setCanUndo(false);
        p->setIsPersistant(false);
        return p;
    };
    auto guide=[&](const char* key,const char* title,const char* value,GroupParamDescriptor* parent) {
        auto* p=label(key,title,value,parent);
        p->setStringType(eStringTypeMultiLine);
        // Resolve dims disabled multiline text until it is hard to read.
        // On user edits refresh() restores this nonpersistent guidance.
    };
    button("selectFilmkorn","Filmkorn Raw Scanner",inputGroup)->setHint("Use this for Filmkorn Technical RGB v1 scans.");
    button("selectCustom","Custom Linear Input",inputGroup)->setHint("Use this for verified linear RGB scans.");
    auto* preset=select("scannerPreset","Scanner",{"Choose scanner","Filmkorn Raw Scanner – 4K",
        "Filmkorn Raw Scanner – 2K","Custom linear input"},inputGroup);
    preset->setHint("Choose the original scan size.");
    pluginWrites(preset); preset->setIsSecret(true);
    select("filmPolarity","Film type",{"Negative","Reversal"},inputGroup)
        ->setHint("Changing film type turns Negative off.");
    button("detectFilmkorn","Detect Filmkorn scan size",inputGroup)
        ->setHint("Check the Filmkorn scan size at Full.");
    button("detectCustom","Detect scan size",inputGroup)
        ->setHint("Check the original scan size at Full.");
    guide("scanSize","Scan size","Use Full playback and a native timeline.",inputGroup);
    button("confirmSize","Confirm Full and native",inputGroup)
        ->setHint("Confirm the original size and framing at Full.");
    button("cancelSize","Cancel size check",inputGroup);
    label("flatStatus","Reference","No correction",correction);
    pluginWrites(check("flatEnabled","Apply correction",correction));
    button("changeFlat","Change correction…",correction)
        ->setHint("Keep the current correction until you apply a new one.");
    button("drawBlank","Blank negative · draw area",correction)->setHint("Use clear, unexposed negative from this roll.");
    button("selectGate","Empty gate · draw area",correction)->setHint("Use an unclipped frame with no film in the gate.");
    guide("gateDrawing","Area","",correction);
    button("manualBlank","Correct lighting and set mask",correction)->setHint("Correct uneven light and set the mask color for this roll.");
    button("manualFlat","Apply empty gate",correction)->setHint("Correct uneven light for the whole group.");
    button("captureBlank","Auto · set lighting and mask",correction)->setHint("Find blank film to correct uneven light and set the mask color.");
    button("captureFlat","Auto · set empty gate",correction)->setHint("Find the empty gate and correct uneven light.");
    button("usePrevious","Same setup · reuse correction",correction)
        ->setHint("Reuse only the lighting correction. Check that the scanner setup matches.");
    button("cancelDrawing","Cancel selection",correction);
    button("matchGate","Match empty gate",correction)->setHint("Set the empty gate to neutral white.");

    label("baseStatus","Source","No mask saved",maskGroup);
    button("selectBase","Draw a small mask sample",maskGroup)
        ->setHint("Mark clear film from this roll to set only the mask.");
    guide("baseDrawing","Sample","",maskGroup);
    button("measureBase","Apply mask only",maskGroup)
        ->setHint("Set the mask for every scene in the group.");
    button("cancelSample","Cancel sample",maskGroup);
    guide("status","Status","Select a scanner first",basic);
    button("startRoll","Enable Negative",basic)
        ->setHint("select a well exposed frame and then push this button");
    button("useAverageFrame","Use this as average frame",basic)
        ->setHint("Set basic brightness and balance for this roll via this frame");
    button("estimateAndEnable","Estimate mask and enable Negative",basic)
        ->setHint("Estimate the mask and brightness from a typical picture.");
    check("reversalMono","Black and white",basic)->setHint("Average the three channels for a monochrome image.");
    auto* wb=section("wbSection","Scanner white balance",basic);
    pluginWrites(check("scannerWB","Apply white balance",wb));
    label("wbStatus","Reference","Not set",wb);
    button("captureWB","Use this frame for WB",wb)->setHint("Use an empty gate or a neutral clear leader.");
    button("drawWB","Draw WB reference",wb)->setHint("Mark a neutral area with Open FX Overlay.");
    button("markedWB","Use marked area for WB",wb);
    button("previousWB","Use previous white balance",wb)->setHint("Check that the light and camera settings still match.");
    button("forgetWB","Forget previous white balance",wb)->setHint("Forget this reference. Saved projects keep their copies.");
    auto* levels=section("reversalLevels","Film levels",basic);
    label("blackStatus","Black point","Not set",levels);
    label("whiteStatus","White point","Not set",levels);
    button("suggestBlack","Set black from this frame",levels)->setHint("Find a dark patch and set black for the group.");
    button("suggestWhite","Set white from this frame",levels)->setHint("Find a bright patch and set white for the group.");
    guide("pointStatus","Suggestion","Select a frame at Full.",levels);
    button("showPoint","Show suggested area",levels)->setHint("Show the patch on this frame. This replaces your rectangle.");
    button("acceptPoint","Use suggested point",levels);
    button("discardPoint","Discard suggestion",levels);
    auto* manual=section("manualLevels","Manual selection",levels);
    button("markLevel","Draw black or white point",manual)->setHint("Mark an area, then set black or white.");
    guide("levelDrawing","Drawing","",manual);
    button("markedBlack","Set black from marked area",manual);
    button("markedWhite","Set white from marked area",manual);
    auto* review=section("reviewLevels","Review and reset",levels);
    for (auto k:{"showBlack","showWhite"})
        button(k,std::string(k)=="showBlack"?"Show black area":"Show white area",review)->setHint("Show the saved area on its original frame.");
    button("compareLevels","Disable film levels",review)->setHint("Compare the picture with and without film levels.");
    button("clearBlack","Clear black point",review);
    button("clearWhite","Clear white point",review);
    auto* trim=number("reversalStops","Roll brightness",0,-6,6,-6,6,basic);
    trim->setDigits(2);
    trim->setHint("Raise by one stop to double the light.");
    pluginWrites(check("negative","Negative conversion",basic));
    auto* bright=number("brightness","Roll brightness",0,-32-startingBrightness,32-startingBrightness,-6,6,basic);
    bright->setDigits(2); pluginWrites(bright);
    bright->setHint("Return to zero for the original roll brightness.");
    guide("lastError","Last diagnostic","",advanced);
    auto* mask=section("baseSection","Group mask",advanced);
    button("replaceMask","Draw a new group mask sample",mask)->setHint("Replace the group mask. Keep the lighting correction.");
    button("analyzeClear","Measure clear film for group",mask)
        ->setHint("Find clear film on this frame to replace only the group mask.");
    button("analyzeAgain","Replace group mask from picture",mask)
        ->setHint("Estimate a new group mask. Keep brightness and balance.");

    auto* light=section("brightnessSection","Roll brightness",advanced);
    button("recalculateBrightness","Set brightness from this frame",light)
        ->setHint("Set a new starting point. Roll brightness returns to zero.");

    auto* flat=section("flatSection","Flat-field correction",advanced);
    select("flatMode","Spatial correction",{"Full RGB","Brightness only"},flat);
    auto* overlay=check("showGateArea","Show saved gate area",flat,false);
    overlay->setIsPersistant(false);
    overlay->setIsSecret(true);
    auto* path=text("profilePath","Correction file","",flat,false);
    path->setStringType(eStringTypeFilePath); path->setFilePathExists(false);
    button("saveFlat","Save correction",flat);
    button("useProfile","Load correction",flat)->setHint("Check that the light, optics, aperture, mode and alignment match.");
    button("forgetPrevious","Forget previous correction",flat)
        ->setHint("Forget this correction. Saved projects keep their copies.");

    auto* film=section("positiveSection","Negative response",advanced);
    select("filmType","Film",{"Color negative","B&W negative"},film);
    auto* response=select("filmResponse","Inversion model",{"Straight line","Base-subtracted"},film,1);
    response->setHint("Base-subtracted maps the mask to zero. Straight line keeps an offset.");
    pluginWrites(response);
    number("linkedGamma","Film gamma",.6,1e-8,1e30,.1,2,film);
    check("channelResponse","Use individual color gamma",film);
    for (const char* c:{"R","G","B"}) {
        number(std::string("gamma")+c,std::string("Color gamma ")+c,.6,1e-8,1e30,.1,2,film);
        number(std::string("monoWeights")+c,std::string("B&W density weight ")+c,1,0,1e30,0,2,film);
    }

    auto* scanner=section("scannerSection","Scanner settings",advanced);
    label("scannerGuide","Choose by","Native DNG size in Media Pool",scanner);
    select("outputTransfer","Output",{"DaVinci Intermediate","Linear"},scanner);
    text("setup","Scanner setup label","",scanner);
    auto* transform=select("customInput","Input transform",{"Verified linear RGB","Custom matrix"},scanner);
    pluginWrites(transform);
    auto* acq=select("acquisition","Capture size",{"Custom dimensions","Filmkorn 2K","Filmkorn 4K"},scanner,2);
    pluginWrites(acq);
    text("custom","Custom scanner transform","1 upstream 0 0 0 identity",scanner)
        ->setHint("Enter scale, black offsets and the inverse matrix in row order.");
    pluginWrites(integer("nativeWidth","Native width",0,true,scanner));
    pluginWrites(integer("nativeHeight","Native height",0,true,scanner));

    auto* recovery=section("recoverySection","Calibration recovery",advanced);
    button("resumeDelivery","Validate and resume delivery",recovery)->setHint("Resume only if the settings match the saved calibration.");
    button("resetLocks","Reset calibration locks",recovery)->setHint("Clear all calibration references. Keep the Reversal trim.");

    guide("wbDetails","Scanner WB","",debug);
    auto* levelDetails=section("levelDetails","Film level details",debug);
    guide("blackDetails","Black point","Not set",levelDetails);
    guide("whiteDetails","White point","Not set",levelDetails);

    auto* statistics=section("pictureSection","Statistical area",advanced);
    label("pictureStatus","Area","Automatic statistical area",statistics);
    button("selectPicture","Draw statistical area",statistics);
    guide("pictureDrawing","Drawing","",statistics);
    button("usePicture","Use statistical area",statistics);
    button("automaticArea","Reset to automatic statistics",statistics);

    auto* numeric=section("numericSection","Numeric mask color",advanced);
    for (const char* c:{"R","G","B"})
        number(std::string("numericBase")+c,std::string("Mask color ")+c,1,0,1e30,0,2,numeric,false);
    text("baseProvenance","Mask color source","",numeric,false);
    button("lockNumeric","Set group mask from values",numeric);

    auto* limits=section("limitsSection","Scanner limits and output",advanced);
    pluginWrites(select("policy","Scanner black policy",{"Photographic (one scanner code)","Strict"},limits));
    number("minTransmission","Strict minimum transmission",0,0,1,0,1,limits);
    button("scanOutput","Output scan / flat only",limits)
        ->setHint("End the preview. Use a linear workflow for the scan.");
    pluginWrites(select("viewChoice","View",{"Processed image","Original scan"},limits));
    label("scanNotice","Yellow border","Reference view · also in exports",limits);
    button("showProcessed","View processed image",limits);

    auto* coords=section("coordinatesSection","Rectangle coordinates",debug);
    constexpr const char* areas[]{"Empty gate","Mask color","Statistical area"};
    constexpr const char* sides[]{"left","top","right","bottom"};
    for (int r=0;r<3;++r) for (int i=0;i<4;++i)
        integer(Regions::names[r][i],std::string(areas[r])+" "+sides[i],0,r==2,coords);

    // Saved OFX fields, separate from the visible scanner selector.
    for (auto key:{"flatPurpose","flatStorage","baseGuide","exposureScope"})
        label(key,key,"",advanced)->setIsSecret(true);
    button("makePositive","Make positive",advanced)->setIsSecret(true);
    auto* exposure=number("exposure","Previous exposure",-3.5,-32,32,-12,4,advanced);
    exposure->setIsSecret(true);
    exposure->setDigits(2); pluginWrites(exposure);
    auto* input=select("scannerInput","Saved input",{"Unset","Retired","Verified linear RGB",
        "Custom matrix","Filmkorn Raw Scanner"},advanced);
    pluginWrites(input); input->setIsSecret(true);
    auto* viewer=select("viewerRectangle","Active region",{"Off","Empty gate","Mask color","Picture area"},advanced,0,false);
    pluginWrites(viewer); viewer->setIsSecret(true);
    check("referenceVerified","Saved reference declaration",advanced,false)->setIsSecret(true);
    auto* ref=check("referenceView","Reference view",advanced);
    pluginWrites(ref); ref->setIsSecret(true);
    auto* curve=select("curve","Saved film response",{"Straight line","Base-subtracted"},advanced);
    pluginWrites(curve); curve->setIsSecret(true);
    auto* stops=number("rollStops","Saved roll exposure",-3.5,-32,32,-12,4,advanced);
    pluginWrites(stops); stops->setIsSecret(true);
    auto* record=text("decoderRecord","Embedded Decoder calibration","",advanced);
    record->setCanUndo(true); record->setIsSecret(true); record->setIsPersistant(true); pluginWrites(record);
    auto* binding=text("inputBinding","Scanner record identity","",advanced);
    binding->setIsSecret(true); binding->setIsPersistant(true); binding->setCanUndo(true); pluginWrites(binding);
    auto* initDiagnostic=text("initializationDiagnostic","Pending setup diagnostic","",advanced,false);
    initDiagnostic->setIsSecret(true); initDiagnostic->setIsPersistant(true); initDiagnostic->setCanUndo(false); pluginWrites(initDiagnostic);
    auto* guard=check("publicationUnsafe","Incomplete calibration publication",advanced,false);
    guard->setCanUndo(false); guard->setIsSecret(true); guard->setIsPersistant(true); pluginWrites(guard);
    auto* marker=check("recordLocked","Has embedded calibration",advanced,false);
    marker->setIsSecret(true); marker->setIsPersistant(true); pluginWrites(marker);
}

ImageEffect* Factory::createInstance(OfxImageEffectHandle h,ContextEnum) { return new DecoderEffect(h); }
}

void OFX::Plugin::getPluginIDs(PluginFactoryArray& factories)
{
    static Factory factory("org.filmkorn.decoder",1,0);
    factories.push_back(&factory);
}
