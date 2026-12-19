// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#ifdef FILMKORN_METAL
#include "metal_images.hpp"
#endif
#include "calibration_state.hpp"
#include "host_trace.hpp"
#include "sample_trace.hpp"
#ifdef FILMKORN_TEST_HANDOFF
#include "handoff_probe.hpp"
#endif
#include "flat_render.hpp"
#include "rectangle_overlay.hpp"
#include "scanner_input.hpp"
#include <ofxsImageEffect.h>
#include <cstdio>
#include <memory>
#include <mutex>

namespace {
using namespace OFX;

struct FlatRectangles {
    static constexpr std::array<std::array<const char*,4>,1> names{{{"left","top","right","bottom"}}};
    static constexpr std::array<bool,1> fullDefault{true};
};

cineprint::Buffer buffer(Image& img)
{
    if (img.getPixelDepth() != eBitDepthFloat || img.getPixelComponents() != ePixelComponentRGBA)
        throw std::invalid_argument("flat correction requires float32 RGBA images");
    return {img.getPixelData(), img.getBounds(), img.getRowBytes()};
}

// The SDK wrapper forwards the message string as the suite's printf format.
std::string messageFormat(std::string_view text)
{
    std::string format;
    for (char ch : text) {
        if (ch == '%') format += '%';
        format += ch;
    }
    return format;
}

class FlatEffect final : public ImageEffect {
public:
    explicit FlatEffect(OfxImageEffectHandle handle) : ImageEffect(handle),
        source_(fetchClip(kOfxImageEffectSimpleSourceClipName)),
        output_(fetchClip(kOfxImageEffectOutputClipName)),
        state_(fetchStringParam("lockedProfile")), marker_(fetchBooleanParam("hasCalibration")),
        status_(fetchStringParam("status")),
        path_(fetchStringParam("profilePath")), setup_(fetchStringParam("scannerSetup")),
        custom_(fetchStringParam("customReconstruction")), confirmed_(fetchBooleanParam("confirmedInput")),
        unclipped_(fetchBooleanParam("verifiedUnclipped")), preset_(fetchChoiceParam("reconstruction")),
        mode_(fetchChoiceParam("mode")), edges_{fetchIntParam("left"), fetchIntParam("top"),
                                                fetchIntParam("right"), fetchIntParam("bottom")} {}

    void changedParam(const InstanceChangedArgs& args, const std::string& name) override
    {
        if (args.reason != eChangeUserEdit) return;
        try {
            if (name == "calibrate") {
                calibrate(args);
            } else if (name == "loadProfile") {
                const auto bytes = cineprint::readFlatProfileFile(profilePath());
                const auto profile = cineprint::parseFlatProfile(bytes);
                if (!source_->isConnected()) throw std::invalid_argument("connect the native Source before importing");
                cineprint::requireProgressive(*source_);
                const auto rod = source_->getRegionOfDefinition(args.time);
                if (source_->getPixelAspectRatio() != 1 || rod.x1 != 0 || rod.y1 != 0 ||
                    rod.x2 != profile.config.geometry.width || rod.y2 != profile.config.geometry.height)
                    throw std::invalid_argument("profile raster differs from native Source");
                commit(bytes, "Loaded");
            } else if (name == "saveProfile") {
                std::string text;
                state_->getValue(text);
                if (text.empty()) throw std::invalid_argument("calibrate before saving a profile");
                const auto bytes = cineprint::decodeFlatState(text);
                const auto profile = cineprint::parseFlatProfile(bytes);
                cineprint::saveNewFlatProfile(profilePath(), bytes);
                status_->setValue("Saved " + profile.identity);
            }
        } catch (const std::exception& error) {
            std::string active = "Active calibration could not be verified.";
            try {
                std::string current;
                state_->getValue(current);
                const auto profile = snapshot(current);
                active = profile ? "Active SHA-256 " + profile->identity :
                    marker_->getValue() ? "Marked calibration is missing." : "Uncalibrated.";
            } catch (...) {}
            const std::string msg = active + " " + error.what();
            cineprint::reportCalibrationFailure(*status_,msg);
            // Resolve turns the error message type into a generic modal.
            sendMessage(Message::eMessageLog, "flatCommand", messageFormat(msg));
        }
    }

    void render(const RenderArguments& args) override
    {
        const cineprint::ActionTiming timing("Flat",args);
        const auto w = args.renderWindow;
        if (w.x2 <= w.x1 || w.y2 <= w.y1) return;
        std::unique_ptr<Image> output;
        cineprint::Buffer dst{};
        const auto abortRender = [this] { return abort(); };
        try {
            if (args.isEnabledCudaRender || args.isEnabledOpenCLRender
#ifndef FILMKORN_METAL
                || args.isEnabledMetalRender
#endif
            )
                throw std::invalid_argument("flat correction requires CPU rendering");
            output.reset(output_->fetchImage(args.time));
            if (!output) throw std::runtime_error("Resolve did not supply Output");
#ifdef FILMKORN_METAL
            if (!args.isEnabledMetalRender)
#endif
                dst = buffer(*output);
            std::string encoded;
            state_->getValueAtTime(args.time, encoded);
            bool hadCalibration;
            marker_->getValueAtTime(args.time, hadCalibration);
            if (encoded.empty() && hadCalibration)
                throw std::runtime_error("embedded calibration is missing from this project");
            auto profile = snapshot(encoded);
            std::unique_ptr<Image> input(source_->fetchImage(args.time));
            if (!input) throw std::runtime_error("Resolve did not supply Source");
            cineprint::traceRender("Flat Field",args,*input,*output,*source_,*this);
            bool complete;
            if (profile) {
                cineprint::requireProgressiveRender(*source_,*input,*output,args.fieldToRender);
                int option;
                mode_->getValueAtTime(args.time, option);
                if (option < 0 || option > 2) throw std::invalid_argument("unknown flat correction mode");
                const cineprint::FlatMode modes[] = {cineprint::FlatMode::FullRGB,
                    cineprint::FlatMode::BrightnessOnly, cineprint::FlatMode::Bypass};
                const auto capture = profile->config.geometry;
                const auto raster = cineprint::checkedRenderRaster(capture,
                    {input->getRegionOfDefinition(),input->getRenderScale(),input->getPixelAspectRatio()},
                    {output->getRegionOfDefinition(),output->getRenderScale(),output->getPixelAspectRatio()},
                    args.renderScale);
                if (!cineprint::unitScale(args.renderScale))
                    cineprint::requireCanonicalCapture(capture,source_->getRegionOfDefinition(args.time),
                                                       getProjectSize(),getProjectOffset());
                const auto map = renderMap(*profile,raster);
                cineprint::ActionRejections trace("Flat",this,args);
                auto rejected = trace.observe(raster,profile->config.reconstruction);
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender) {
#ifdef FILMKORN_TEST_HANDOFF
                    filmkorn_test::handoffProbe(args.pMetalCmdQ,cineprint::metalImage(*input),args.time,
                                                "flat-input",&profile->config.reconstruction);
#endif
                    complete = gpu_.flat(args.pMetalCmdQ,cineprint::metalImage(*input),cineprint::metalImage(*output),
                                         cineprint::metalRect(w),raster,*profile,map,modes[option],abortRender,rejected);
#ifdef FILMKORN_TEST_HANDOFF
                    if (complete) filmkorn_test::handoffProbe(args.pMetalCmdQ,cineprint::metalImage(*output),
                                                              args.time,"flat-output");
#endif
                } else
#endif
                    complete = cineprint::renderFlat(*profile,map,raster,modes[option],buffer(*input),dst,w,abortRender,rejected);
                if (complete && cineprint::traceHost() && !cineprint::unitScale(args.renderScale))
                    cineprint::traceOnce("Filmkorn Flat Field completed scaled render "
                                        + std::to_string(raster.width) + 'x' + std::to_string(raster.height));
            } else {
                // Initial preview lets the operator inspect and select the blank reference.
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender)
                    complete = gpu_.copy(args.pMetalCmdQ,cineprint::metalImage(*input),cineprint::metalImage(*output),
                                         cineprint::metalRect(w),abortRender);
                else
#endif
                {
                    const auto src = buffer(*input);
                    if (!src.covers(w) || !dst.covers(w)) throw std::invalid_argument("incomplete preview buffers");
                    complete = cineprint::copyWindow(src,dst,w,abortRender);
                }
            }
            if (complete && !renderError_.empty()) {
                if (getImageEffectHostDescription()->supportsMessageSuiteV2) clearPersistentMessage();
                renderError_.clear();
            }
        } catch (const std::exception& error) {
            const std::string message = std::string("Filmkorn Flat Field Correction: ") + error.what();
            bool painted = false;
#ifdef FILMKORN_METAL
            if (args.isEnabledMetalRender) {
                try {
                    if (output) painted = gpu_.warning(args.pMetalCmdQ,cineprint::metalImage(*output),cineprint::metalRect(w),abortRender);
                } catch (const std::exception& failure) {
                    std::fprintf(stderr,"Filmkorn Metal warning failed: %s\n",failure.what());
                }
            } else
#endif
                painted = cineprint::paintRenderError(dst,w,abortRender);
            if (message != renderError_) {
                renderError_ = message;
                std::fprintf(stderr,"%s\n",message.c_str());
                if (getImageEffectHostDescription()->supportsMessageSuiteV2)
                    setPersistentMessage(Message::eMessageError, "flatRender", messageFormat(message));
            }
            if (painted) return;
            throwSuiteStatusException(kOfxStatFailed);
        }
    }

private:
    std::filesystem::path profilePath()
    {
        std::string path;
        path_->getValue(path);
        const auto file=std::filesystem::u8path(path);
        if (!file.is_absolute())
            throw std::invalid_argument("enter an absolute profile file path");
        return file;
    }

    cineprint::ReconstructionSettings settings()
    {
        int index{};
        preset_->getValue(index);
        if (index < 0 || index > 2) throw std::invalid_argument("unknown scanner reconstruction preset");
        const auto preset = static_cast<cineprint::ScannerInputPreset>(index);
        std::string custom, setup;
        setup_->getValue(setup);
        if (preset == cineprint::ScannerInputPreset::Custom) {
            if (!confirmed_->getValue()) throw std::invalid_argument("confirm the custom decode and native geometry");
            custom_->getValue(custom);
            if (custom.size() > 512) throw std::invalid_argument("custom reconstruction is too long");
        }
        return cineprint::scannerInput(preset,cineprint::scannerSetupName(preset,setup),custom);
    }

    void calibrate(const InstanceChangedArgs& args)
    {
        if (!unclipped_->getValue()) throw std::invalid_argument("confirm the reference is blank and unclipped");
        cineprint::requireProgressive(*source_);
        const auto reconstruction = settings();
        const auto& setup = reconstruction.scannerDomain.scannerSetup;
        const auto rod = source_->getRegionOfDefinition(args.time);
        if (args.renderScale.x != 1 || args.renderScale.y != 1 || !cineprint::validCaptureExtent(rod.x1,rod.y1,rod.x2,rod.y2)
            || source_->getPixelAspectRatio() != 1) {
            throw std::invalid_argument("calibration requires the full native raster at unit scale and square pixels");
        }
        std::unique_ptr<Image> input(source_->fetchImage(args.time, rod));
        if (!input) {
            throw std::runtime_error("Resolve did not provide Source to the calibration button at frame "
                                     + std::to_string(args.time));
        }
        cineprint::requireProgressive(*input);
        const cineprint::Geometry native{0,0,int(rod.x2),int(rod.y2)};
        cineprint::validateFlatGeometry(native, input->getRegionOfDefinition(), input->getRegionOfDefinition(),
                                         args.renderScale, input->getRenderScale(), input->getRenderScale(),
                                         input->getPixelAspectRatio(), input->getPixelAspectRatio());
        std::array<int,4> r{};
        for (std::size_t i = 0; i < edges_.size(); ++i) r[i] = edges_[i]->getValue();
        const cineprint::FlatProfileConfig config{
            setup, "Current Source at OFX time " + std::to_string(args.time) + " / " + setup,
            "Operator verified unclipped blank; sensor clipping flags unavailable",
            native, {r[0],r[1],r[2] ? r[2] : native.width,r[3] ? r[3] : native.height}, reconstruction};
        const auto flat = cineprint::calibrateFlat(config, buffer(*input));
        input.reset();
        commit(cineprint::makeFlatProfile(config, flat), "Calibrated");
    }

    void commit(const std::string& bytes, const char* action)
    {
        const auto profile = cineprint::parseFlatProfile(bytes);
        const auto next = cineprint::encodeFlatState(bytes);
        cineprint::publishState(*state_,next,marker_);
        const auto& d = profile.flat.diagnostics();
        const std::string details = std::string(action) + " " + profile.config.name + " / "
            + std::to_string(profile.config.geometry.width) + "x" + std::to_string(profile.config.geometry.height)
            + " / max gain " + std::to_string(std::max({d.maximumRGBGain[0], d.maximumRGBGain[1],
                                                       d.maximumRGBGain[2], d.maximumBrightnessGain}))
            + "\nSHA-256 " + profile.identity;
        status_->setValue(details);
        if (getImageEffectHostDescription()->supportsMessageSuiteV2) clearPersistentMessage();
        sendMessage(Message::eMessageLog, "flatCommand", messageFormat(details));
    }

    std::shared_ptr<const cineprint::FlatProfile> snapshot(const std::string& encoded)
    {
        if (encoded.empty()) return {};
        std::lock_guard<std::mutex> lock(cacheMutex_);
        if (encoded != cachedState_) {
            auto next = std::make_shared<const cineprint::FlatProfile>(
                cineprint::parseFlatProfile(cineprint::decodeFlatState(encoded)));
            cachedState_ = encoded;
            cachedProfile_ = std::move(next);
        }
        return cachedProfile_;
    }

    cineprint::FlatField renderMap(const cineprint::FlatProfile& profile, cineprint::Geometry raster)
    {
        if (raster == profile.config.geometry) return profile.flat;
        std::lock_guard<std::mutex> lock(cacheMutex_);
        if (!preview_ || preview_->identity != profile.identity || !(preview_->raster == raster)) {
            preview_ = PreviewMap{profile.identity,raster,cineprint::mapForRenderRaster(profile,raster)};
        }
        return preview_->map;
    }

    Clip* source_;
    Clip* output_;
    StringParam* state_;
    BooleanParam* marker_;
    StringParam *status_, *path_, *setup_, *custom_;
    BooleanParam *confirmed_, *unclipped_;
    ChoiceParam *preset_, *mode_;
    std::array<IntParam*,4> edges_;
    std::mutex cacheMutex_;
    std::string cachedState_;
    std::shared_ptr<const cineprint::FlatProfile> cachedProfile_;
    struct PreviewMap {
        std::string identity;
        cineprint::Geometry raster;
        cineprint::FlatField map;
    };
    std::optional<PreviewMap> preview_;
#ifdef FILMKORN_METAL
    cineprint::metal::Renderer gpu_;
#endif
    std::string renderError_;  // OFX declares one render at a time per instance.
};

mDeclarePluginFactory(Factory, {}, {})
void Factory::describe(ImageEffectDescriptor& d)
{
    d.setLabels("Filmkorn Flat Field Correction", "Filmkorn Flat Field", "Filmkorn Flat Field Correction");
    d.setPluginGrouping("Filmkorn Decoder");
    d.addSupportedContext(eContextFilter);
    d.addSupportedBitDepth(eBitDepthFloat);
    d.setRenderThreadSafety(eRenderInstanceSafe);
    d.setHostFrameThreading(false);
#ifdef FILMKORN_METAL
    cineprint::describeMetal(d);
#endif
    d.setSupportsTiles(false);
    d.setSupportsMultiResolution(false);
    if (cineprint::rectangleOverlayAvailable())
        d.setOverlayInteractDescriptor(new cineprint::RectangleOverlayDescriptor<FlatRectangles>);
}

void Factory::describeInContext(ImageEffectDescriptor& d, ContextEnum)
{
    for (auto name : {kOfxImageEffectSimpleSourceClipName, kOfxImageEffectOutputClipName}) {
        auto* clip = d.defineClip(name);
        clip->addSupportedComponent(ePixelComponentRGBA);
        clip->setSupportsTiles(false);
    }
    auto* page = d.definePageParam("Controls");
    auto* basic = d.defineGroupParam("basic");
    basic->setLabel("Basic");
    basic->setOpen(true);
    page->addChild(*basic);
    auto* state = d.defineStringParam("lockedProfile");
    state->setLabel("Embedded calibration");
    state->setIsSecret(true);
    state->setIsPersistant(true);
    state->getPropertySet().propSetInt(kOfxParamPropPluginMayWrite, 1, false);
    state->setAnimates(false);
    state->setEvaluateOnChange(true);
    state->setCacheInvalidation(eCacheInvalidateValueAll);
    auto* marker = d.defineBooleanParam("hasCalibration");
    marker->setLabel("Has embedded calibration");
    marker->setIsSecret(true);
    marker->setIsPersistant(true);
    marker->getPropertySet().propSetInt(kOfxParamPropPluginMayWrite, 1, false);
    marker->setAnimates(false);
    marker->setEvaluateOnChange(false);
    auto* status = d.defineStringParam("status");
    status->setLabel("Calibration status");
    status->setStringType(eStringTypeLabel);
    status->setDefault("Uncalibrated");
    status->setAnimates(false);
    status->setIsPersistant(true);
    status->getPropertySet().propSetInt(kOfxParamPropPluginMayWrite, 1, false);
    status->setEvaluateOnChange(false);
    status->setParent(*basic);
    auto* setup = d.defineStringParam("scannerSetup");
    setup->setLabel("Scanner setup label (optional for presets)");
    setup->setHint("Record lens/aperture, lamp/filter, shutter/gain and the verified input configuration.");
    setup->setAnimates(false);
    setup->setEvaluateOnChange(false);
    auto* preset = d.defineChoiceParam("reconstruction");
    preset->setLabel("Scanner preset for next calibration");
    for (int i=0;i<3;++i) preset->appendOption(cineprint::scannerInputLabels[i]);
    preset->setDefault(0);
    preset->setAnimates(false);
    preset->setEvaluateOnChange(false);
    preset->setParent(*basic);
    if (cineprint::rectangleOverlayAvailable()) {
        auto* viewer = d.defineChoiceParam("viewerRectangle");
        viewer->setLabel("Draw rectangle in viewer");
        viewer->appendOption("Off");
        viewer->appendOption("Flat reference");
        viewer->setAnimates(false);
        viewer->setEvaluateOnChange(false);
        viewer->setParent(*basic);
    }
    auto* advanced = d.defineGroupParam("advanced");
    advanced->setLabel("Advanced");
    advanced->setOpen(false);
    page->addChild(*advanced);
    setup->setParent(*advanced);
    auto* custom = d.defineStringParam("customReconstruction");
    custom->setLabel("Custom reconstruction");
    custom->setHint("Scale, upstream/subtract, three decoded offsets, identity/matrix, and nine coefficients for matrix.");
    custom->setDefault("1 upstream 0 0 0 identity");
    custom->setAnimates(false);
    custom->setEvaluateOnChange(false);
    custom->setParent(*advanced);
    auto* confirmed = d.defineBooleanParam("confirmedInput");
    confirmed->setLabel("Confirm custom decode and native geometry");
    confirmed->setHint("Confirm scanner setup, decode, black convention and uncropped native orientation at unit scale.");
    confirmed->setDefault(false);
    confirmed->setAnimates(false);
    confirmed->setEvaluateOnChange(false);
    confirmed->setParent(*advanced);
    auto* unclipped = d.defineBooleanParam("verifiedUnclipped");
    unclipped->setLabel("Reference is blank and unclipped");
    unclipped->setHint("Use an unclipped empty-gate Filmkorn frame with matching optics and native geometry.");
    unclipped->setDefault(false);
    unclipped->setAnimates(false);
    unclipped->setEvaluateOnChange(false);
    unclipped->setParent(*basic);
    const auto& names = FlatRectangles::names[0];
    const char* labels[] = {"Reference left", "Reference top", "Reference right", "Reference bottom"};
    for (int i = 0; i < 4; ++i) {
        auto* edge = d.defineIntParam(names[i]);
        edge->setLabel(labels[i]);
        edge->setHint("Top-left full-raster coordinates. Right/bottom are exclusive. Zero right/bottom selects the outside edge.");
        edge->setRange(0,cineprint::maxCaptureSide);
        edge->setDisplayRange(0,cineprint::maxCaptureSide);
        edge->setDefault(0);
        edge->setAnimates(false);
        edge->setEvaluateOnChange(false);
        edge->setParent(*advanced);
    }
    auto* button = d.definePushButtonParam("calibrate");
    button->setLabel("Calibrate from current frame");
    button->setParent(*basic);
    auto* mode = d.defineChoiceParam("mode");
    mode->setLabel("Correction mode");
    mode->appendOption("Full RGB");
    mode->appendOption("Brightness only");
    mode->appendOption("Spatial bypass (reconstruct only)");
    mode->setDefault(0);
    mode->setAnimates(false);
    mode->setCacheInvalidation(eCacheInvalidateValueAll);
    mode->setParent(*basic);
    auto* path = d.defineStringParam("profilePath");
    path->setLabel("Optional profile file path");
    path->setHint("Absolute path to a reusable .cpf file.");
    path->setAnimates(false);
    path->setEvaluateOnChange(false);
    path->setParent(*advanced);
    auto* load = d.definePushButtonParam("loadProfile");
    load->setLabel("Load reusable calibration");
    load->setParent(*advanced);
    auto* save = d.definePushButtonParam("saveProfile");
    save->setLabel("Save reusable calibration");
    save->setParent(*advanced);
}

ImageEffect* Factory::createInstance(OfxImageEffectHandle handle, ContextEnum)
{
    return new FlatEffect(handle);
}

} // namespace

void OFX::Plugin::getPluginIDs(PluginFactoryArray& factories)
{
    static Factory factory("org.cineprint.flatfield", 1, 1);
    factories.push_back(&factory);
}
