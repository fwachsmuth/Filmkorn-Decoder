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
#include "negative_render.hpp"
#include "flat_profile.hpp"
#include "rectangle_overlay.hpp"
#include <ofxsImageEffect.h>
#include <cstdio>
#include <memory>

namespace {
using namespace OFX;
using namespace cineprint;

constexpr std::array<const char*,4> baseEdges{"baseLeft","baseTop","baseRight","baseBottom"};
constexpr std::array<const char*,4> pictureEdges{"pictureLeft","pictureTop","pictureRight","pictureBottom"};
struct NegativeRectangles {
    static constexpr std::array<std::array<const char*,4>,2> names{baseEdges,pictureEdges};
    static constexpr std::array<bool,2> fullDefault{false,true};
};
constexpr std::array<FlatMode,3> upstreamModes{FlatMode::FullRGB, FlatMode::BrightnessOnly, FlatMode::Bypass};
constexpr std::array<const char*,3> channels{"R","G","B"};

int choice(ChoiceParam& param, double time)
{
    int result;
    param.getValueAtTime(time, result);
    return result;
}

using RGBParams = std::array<DoubleParam*,3>;

RGB triple(const RGBParams& params, double time)
{
    return {float(params[0]->getValueAtTime(time)),float(params[1]->getValueAtTime(time)),
            float(params[2]->getValueAtTime(time))};
}

void requireUnitScale(OfxPointD scale)
{
    if (scale.x != 1 || scale.y != 1)
        throw std::invalid_argument("negative conversion requires full-resolution unit-scale images");
}

Buffer nativeBuffer(Image& image, Geometry g)
{
    requireProgressive(image);
    requireUnitScale(image.getRenderScale());
    const auto rod = image.getRegionOfDefinition();
    if (image.getPixelDepth() != eBitDepthFloat || image.getPixelComponents() != ePixelComponentRGBA)
        throw std::invalid_argument("negative conversion requires float32 RGBA");
    if (image.getPixelAspectRatio() != 1 || rod.x1 != 0 || rod.y1 != 0 || rod.x2 != g.width || rod.y2 != g.height)
        throw std::invalid_argument("image geometry must match the locked origin-zero square-pixel "
                                    + std::to_string(g.width) + " x " + std::to_string(g.height) + " raster");
    Buffer buffer{image.getPixelData(),image.getBounds(),image.getRowBytes()};
    if (!fullNegativeBuffer(buffer,g))
        throw std::invalid_argument("negative conversion requires complete native Source and Output buffers");
    return buffer;
}

class NegativeEffect final : public ImageEffect {
public:
    explicit NegativeEffect(OfxImageEffectHandle h) : ImageEffect(h),
        source_(fetchClip(kOfxImageEffectSimpleSourceClipName)), output_(fetchClip(kOfxImageEffectOutputClipName)),
        state_(fetchStringParam("lockedBase")), status_(fetchStringParam("status")), setup_(fetchStringParam("setup")),
        custom_(fetchStringParam("custom")), flatId_(fetchStringParam("flatId")),
        upstreamPath_(fetchStringParam("upstreamPath")), upstream_(fetchStringParam("upstreamBinding")),
        confirmed_(fetchBooleanParam("confirmed")), verifiedBase_(fetchBooleanParam("verifiedBase")),
        marker_(fetchBooleanParam("hasBase")), preset_(fetchChoiceParam("scannerInput")),
        flatMode_(fetchChoiceParam("flatMode")), type_(fetchChoiceParam("filmType")),
        origin_(fetchChoiceParam("responseOrigin")), curve_(fetchChoiceParam("curve")), units_(fetchChoiceParam("normalizationUnits")),
        monoGamma_(fetchDoubleParam("monoGamma")), monoK_(fetchDoubleParam("monoK")),
        floor_(fetchDoubleParam("minTransmission")), stops_(fetchDoubleParam("rollStops"))
    {
        for (std::size_t i = 0; i < baseEdges.size(); ++i) {
            baseRegion_[i] = fetchIntParam(baseEdges[i]);
            pictureRegion_[i] = fetchIntParam(pictureEdges[i]);
        }
        for (std::size_t i = 0; i < channels.size(); ++i) {
            const std::string channel = channels[i];
            base_[i] = fetchDoubleParam("numericBase" + channel);
            gamma_[i] = fetchDoubleParam("gamma" + channel);
            normalization_[i] = fetchDoubleParam("normalization" + channel);
            weights_[i] = fetchDoubleParam("monoWeights" + channel);
        }
    }

    void changedParam(const InstanceChangedArgs& args, const std::string& name) override
    {
        if (args.reason != eChangeUserEdit) return;
        if (name == "importUpstream") {
            try {
                importUpstream(args.time);
            } catch (const std::exception& e) {
                reportCommandFailure(e.what());
            }
            return;
        }
        if (name != "measureBase" && name != "lockNumeric") {
            if (name == "scannerInput" || name == "flatMode" || name == "flatId" || name == "setup" || name == "custom")
                reportInputBinding(args.time);
            return;
        }
        try {
            requireUnitScale(args.renderScale);
            const auto g = nativeGeometry(args.time);
            const auto settings = input(args.time,g);
            ScannerSignalReconstruction validate(settings);
            FilmBaseState base{g,{},filmBaseInputKey(settings),{},0};
            if (name == "measureBase") {
                if (!verifiedBase_->getValueAtTime(args.time))
                    throw std::invalid_argument("confirm the selected patch is unexposed developed film and unclipped");
                const auto r = rectangle(baseRegion_,args.time,g,false);
                const auto rod = source_->getRegionOfDefinition(args.time);
                std::unique_ptr<Image> source(source_->fetchImage(args.time,rod));
                if (!source) throw std::runtime_error("Resolve did not supply the current pre-inversion Source");
                base.rgb = measureBaseRegion(nativeBuffer(*source,g),g,r,settings);
                base.measured = r;
                base.measurementTime = args.time;
            } else {
                base.rgb = triple(base_,args.time);
            }
            commit(base);
        } catch (const std::exception& e) {
            reportCommandFailure(e.what());
            log("negativeBase",e.what());
        }
    }

    void render(const RenderArguments& args) override
    {
        const cineprint::ActionTiming timing("Negative",args);
        const auto w = args.renderWindow;
        if (w.x1 >= w.x2 || w.y1 >= w.y2) return;
        std::unique_ptr<Image> out;
        Buffer dst{};
        const auto abortRender = [this] { return abort(); };
        try {
            if (args.isEnabledCudaRender || args.isEnabledOpenCLRender
#ifndef FILMKORN_METAL
                || args.isEnabledMetalRender
#endif
            )
                throw std::invalid_argument("negative conversion requires CPU rendering");
            out.reset(output_->fetchImage(args.time));
            if (!out) throw std::runtime_error("Resolve did not supply Output");
#ifdef FILMKORN_METAL
            if (!args.isEnabledMetalRender)
#endif
                dst = cpuBuffer(*out);
            std::string text;
            state_->getValueAtTime(args.time,text);
            if (text.empty() && marker_->getValueAtTime(args.time))
                throw std::invalid_argument("embedded film base is missing from this project");
            std::unique_ptr<Image> in(source_->fetchImage(args.time));
            if (!in) throw std::runtime_error("Resolve did not supply Source");
            traceRender("Negative",args,*in,*out,*source_,*this);
            bool complete;
            if (text.empty()) {
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender)
                    complete = gpu_.copy(args.pMetalCmdQ,metalImage(*in),metalImage(*out),metalRect(w),abortRender);
                else
#endif
                {
                    const auto src = cpuBuffer(*in);
                    if (!src.covers(w) || !dst.covers(w)) throw std::runtime_error("incomplete preview buffers");
                    complete = copyWindow(src,dst,w,abortRender);
                }
            } else {
                requireProgressiveRender(*source_,*in,*out,args.fieldToRender);
                const auto base = decodeFilmBase(text);
                const auto picture = rectangle(pictureRegion_,args.time,base.geometry,true);
                if (!withinCapture(picture,base.geometry)) throw std::invalid_argument("invalid picture rectangle");
                const auto raster = checkedRenderRaster(base.geometry,
                    {in->getRegionOfDefinition(),in->getRenderScale(),in->getPixelAspectRatio()},
                    {out->getRegionOfDefinition(),out->getRenderScale(),out->getPixelAspectRatio()},
                    args.renderScale);
                if (!unitScale(args.renderScale))
                    requireCanonicalCapture(base.geometry,source_->getRegionOfDefinition(args.time),
                                            getProjectSize(),getProjectOffset());
                const auto settings = input(args.time,base.geometry);
                const auto curve = response(args.time);
                auto channels = curve.color;
                if (curve.monochrome) channels.fill(*curve.monochrome);
                ActionRejections trace("Negative",this,args);
                auto rejected = trace.observe(raster,settings,base.rgb,
                    {channels[0].minimumTransmission,channels[1].minimumTransmission,channels[2].minimumTransmission},
                    curve.monochrome ? curve.weights : RGB{1,1,1});
#ifdef FILMKORN_METAL
                if (args.isEnabledMetalRender) {
#ifdef FILMKORN_TEST_HANDOFF
                    filmkorn_test::handoffProbe(args.pMetalCmdQ,metalImage(*in),args.time,"negative-input");
#endif
                    const ScannerSignalReconstruction reconstruction(settings);
                    auto converter = prepareNegative(base,settings,curve);
                    complete = gpu_.negative(args.pMetalCmdQ,metalImage(*in),metalImage(*out),metalRect(w),raster,
                        pictureInRenderRaster(picture,base.geometry,raster),settings,base.rgb,curve.model,
                        channels,curve.monochrome ? std::optional<RGB>(curve.weights) : std::nullopt,
                        [&](Pixel p,int,int) { return converter.invert(reconstruction.reconstruct(p,settings.decodedSource)); },
                        abortRender,rejected);
                } else
#endif
                    complete = renderNegative(cpuBuffer(*in),dst,w,base,picture,settings,curve,raster,abortRender,rejected);
                if (complete && traceHost() && !unitScale(args.renderScale))
                    traceOnce("Filmkorn Negative completed scaled render "
                              + std::to_string(raster.width) + 'x' + std::to_string(raster.height));
            }
            if (complete && !renderError_.empty()) {
                if (getImageEffectHostDescription()->supportsMessageSuiteV2) clearPersistentMessage();
                renderError_.clear();
            }
        } catch (const std::exception& e) {
            bool painted = false;
#ifdef FILMKORN_METAL
            if (args.isEnabledMetalRender) {
                try {
                    if (out) painted = gpu_.warning(args.pMetalCmdQ,cineprint::metalImage(*out),cineprint::metalRect(w),abortRender);
                } catch (const std::exception& failure) {
                    std::fprintf(stderr,"Filmkorn Metal warning failed: %s\n",failure.what());
                }
            } else
#endif
                painted = paintRenderError(dst,w,abortRender);
            if (renderError_ != e.what()) {
                renderError_ = e.what();
                std::fprintf(stderr,"Filmkorn Negative Conversion: %s\n", e.what());
                if (getImageEffectHostDescription()->supportsMessageSuiteV2)
                    setPersistentMessage(Message::eMessageError,"negativeRender",messageFormat(e.what()));
            }
            if (painted) return;
            throwSuiteStatusException(kOfxStatFailed);
        }
    }

private:
    static Buffer cpuBuffer(Image& image)
    {
        if (image.getPixelDepth() != eBitDepthFloat || image.getPixelComponents() != ePixelComponentRGBA)
            throw std::invalid_argument("negative conversion requires float32 RGBA");
        return {image.getPixelData(),image.getBounds(),image.getRowBytes()};
    }

    static std::string messageFormat(std::string_view message)
    {
        // Blackmagic's wrapper forwards this string as a printf-format argument.
        std::string formatted = "Filmkorn Negative Conversion: ";
        for (const char c : std::string_view(message)) {
            if (c == '%') formatted += '%';
            formatted += c;
        }
        return formatted;
    }

    void log(const char* id, const char* message)
    {
        sendMessage(Message::eMessageLog,id,messageFormat(message));
    }

    Geometry nativeGeometry(double time)
    {
        requireProgressive(*source_);
        const auto rod = source_->getRegionOfDefinition(time);
        if (source_->getPixelAspectRatio() != 1 || !validCaptureExtent(rod.x1,rod.y1,rod.x2,rod.y2))
            throw std::invalid_argument("use a complete origin-zero square-pixel Source raster");
        const Geometry g{0,0,int(rod.x2),int(rod.y2)};
        return g;
    }

    void reportCommandFailure(const char* reason)
    {
        std::string active = "Active film base or binding could not be verified.";
        try {
            std::string base, binding;
            state_->getValue(base);
            upstream_->getValue(binding);
            active = base.empty() ? (marker_->getValue() ? "Marked base missing." : "Uncalibrated.")
                                  : baseStatus(decodeFilmBase(base));
            if (!binding.empty()) active += " / upstream " + decodeUpstreamFlatBinding(binding).identity;
        } catch (...) {}
        reportCalibrationFailure(*status_,active + " / " + reason);
    }

    void importUpstream(double time)
    {
        if (choice(*preset_,time) != int(ScannerInputPreset::AfterFlatField))
            throw std::invalid_argument("select After Filmkorn Flat Field as the scanner preset");
        std::string path;
        upstreamPath_->getValue(path);
        if (path.empty() || path.front() != '/')
            throw std::invalid_argument("choose an absolute .cpf profile path");
        const auto profile = loadFlatProfile(path);
        const auto g = nativeGeometry(time);
        if (!(g == profile.config.geometry))
            throw std::invalid_argument("the upstream profile raster differs from Source");
        const auto next = profile.identity + ' ' + std::to_string(g.width) + ' ' + std::to_string(g.height);
        publishState(*upstream_,next);
        reportInputBinding(time,"Upstream profile bound. Match its correction mode, then lock the film base.");
    }

    void reportInputBinding(double time, const char* uncalibrated = "Measure film base to lock the input")
    {
        try {
            std::string text;
            state_->getValue(text);
            if (text.empty()) {
                status_->setValue(uncalibrated);
                return;
            }
            const auto base = decodeFilmBase(text);
            if (filmBaseInputKey(input(time,base.geometry)) != base.inputKey)
                throw std::invalid_argument("input changed. Restore it or lock a matching film base");
            status_->setValue(baseStatus(base));
        } catch (const std::exception& e) {
            status_->setValue(std::string("Check input. ")+e.what());
        }
    }

    ReconstructionSettings input(double time, Geometry geometry)
    {
        std::string setup, custom, id;
        setup_->getValueAtTime(time,setup);
        const auto mode = static_cast<ScannerInputPreset>(choice(*preset_,time));
        if (mode == ScannerInputPreset::Custom) {
            if (!confirmed_->getValueAtTime(time)) throw std::invalid_argument("confirm the custom decode and native geometry");
            custom_->getValueAtTime(time,custom);
            if (custom.size() > 512) throw std::invalid_argument("custom reconstruction is too long");
        }
        FlatMode flat = FlatMode::Bypass;
        if (mode == ScannerInputPreset::AfterFlatField) {
            std::string embedded;
            upstream_->getValueAtTime(time,embedded);
            if (embedded.empty()) {
                flatId_->getValueAtTime(time,id);
                if (id.empty()) throw std::invalid_argument("import the upstream Flat Field profile");
            } else {
                const auto binding = decodeUpstreamFlatBinding(embedded);
                if (!(binding.geometry == geometry)) throw std::invalid_argument("upstream Flat Field profile raster changed");
                id = binding.identity;
            }
            const int option = choice(*flatMode_,time);
            if (option < 0 || option >= int(upstreamModes.size()))
                throw std::invalid_argument("unknown upstream flat mode");
            flat = upstreamModes[option];
        }
        return scannerInput(mode,scannerSetupName(mode,setup),custom,id,flat);
    }

    static Rectangle rectangle(const std::array<IntParam*,4>& params, double time, Geometry g, bool fullDefault)
    {
        std::array<int,4> v{};
        for (std::size_t i=0;i<v.size();++i) v[i] = params[i]->getValueAtTime(time);
        if (fullDefault) {
            if (!v[2]) v[2]=g.width;
            if (!v[3]) v[3]=g.height;
        }
        return {v[0],v[1],v[2],v[3]};
    }

    NegativeResponse response(double time)
    {
        const int mode = choice(*curve_,time), provenance = choice(*origin_,time), type = choice(*type_,time);
        if ((mode != 0 && mode != 1) || (provenance != 0 && provenance != 1) || (type != 0 && type != 1))
            throw std::invalid_argument("unknown film response setting");
        const int units = choice(*units_,time);
        if (units != 0 && units != 1) throw std::invalid_argument("unknown roll normalization units");
        const auto commonK = units ? std::optional{normalizationFromStops(stops_->getValueAtTime(time))} : std::nullopt;
        const float floor = float(floor_->getValueAtTime(time));
        NegativeResponse r;
        r.model = mode == 0 ? FilmCurve::StraightLine : FilmCurve::CalibratedToe;
        if (type == 0) {
            const auto gamma = triple(gamma_,time);
            const auto scale = commonK ? RGB{*commonK,*commonK,*commonK} : triple(normalization_,time);
            for (std::size_t c=0;c<3;++c) r.color[c] = {gamma[c],scale[c],floor};
        } else {
            const auto scale = commonK ? *commonK : float(monoK_->getValueAtTime(time));
            r.monochrome = ChannelCurve{float(monoGamma_->getValueAtTime(time)),scale,floor};
            r.weights = triple(weights_,time);
        }
        return r;
    }

    void commit(const FilmBaseState& base)
    {
        const auto encoded = encodeFilmBase(base);
        publishState(*state_,encoded,marker_);
        const auto status = baseStatus(base);
        status_->setValue(status);
        log("negativeBase",status.c_str());
    }

    static std::string baseStatus(const FilmBaseState& base)
    {
        std::ostringstream result;
        result.imbue(std::locale::classic());
        result << (base.measured ? "Measured" : "Numeric") << " film base RGB "
               << std::setprecision(9) << base.rgb[0] << ", " << base.rgb[1] << ", " << base.rgb[2];
        return result.str();
    }

    Clip *source_,*output_;
    StringParam *state_,*status_,*setup_,*custom_,*flatId_,*upstreamPath_,*upstream_;
    BooleanParam *confirmed_,*verifiedBase_,*marker_;
    ChoiceParam *preset_,*flatMode_,*type_,*origin_,*curve_,*units_;
    DoubleParam *monoGamma_,*monoK_,*floor_,*stops_;
    std::array<IntParam*,4> baseRegion_{}, pictureRegion_{};
    RGBParams base_{}, gamma_{}, normalization_{}, weights_{};
#ifdef FILMKORN_METAL
    cineprint::metal::Renderer gpu_;
#endif
    std::string renderError_;
};

mDeclarePluginFactory(Factory, {}, {})

void Factory::describe(ImageEffectDescriptor& d)
{
    d.setLabels("Filmkorn Negative Conversion","Filmkorn Negative","Filmkorn Negative Conversion");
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
    if (rectangleOverlayAvailable()) d.setOverlayInteractDescriptor(new RectangleOverlayDescriptor<NegativeRectangles>);
}

void Factory::describeInContext(ImageEffectDescriptor& d, ContextEnum)
{
    for (auto name : {kOfxImageEffectSimpleSourceClipName,kOfxImageEffectOutputClipName}) {
        auto* clip = d.defineClip(name);
        clip->addSupportedComponent(ePixelComponentRGBA);
        clip->setSupportsTiles(false);
    }
    auto* page = d.definePageParam("Controls");
    auto* basic = d.defineGroupParam("basic");
    basic->setLabel("Basic");
    basic->setOpen(true);
    page->addChild(*basic);
    auto* advanced = d.defineGroupParam("advanced");
    advanced->setLabel("Advanced");
    advanced->setOpen(false);
    page->addChild(*advanced);
    auto text = [&](const char* key,const char* label,const char* value,bool show) {
        auto* p = d.defineStringParam(key);
        p->setLabel(label);
        p->setDefault(value);
        p->setAnimates(false);
        if (show) p->setParent(*advanced);
        return p;
    };
    auto check = [&](const char* key,const char* label,bool show) {
        auto* p = d.defineBooleanParam(key);
        p->setLabel(label);
        p->setDefault(false);
        p->setAnimates(false);
        if (show) p->setParent(*advanced);
        return p;
    };
    auto stored = [](ValueParamDescriptor& p,bool secret) {
        p.setIsSecret(secret);
        p.setIsPersistant(true);
        p.getPropertySet().propSetInt(kOfxParamPropPluginMayWrite,1,false);
    };
    auto* state = text("lockedBase","Embedded film base","",false);
    stored(*state,true);
    state->setCacheInvalidation(eCacheInvalidateValueAll);
    auto* marker = check("hasBase","Has embedded film base",false);
    stored(*marker,true);
    marker->setEvaluateOnChange(false);
    auto* status = text("status","Film-base status","Uncalibrated. Preview passes Source through.",true);
    status->setParent(*basic);
    stored(*status,false);
    status->setStringType(eStringTypeLabel);
    status->setEvaluateOnChange(false);
    auto select = [&](const char* key,const char* label,std::initializer_list<const char*> names,GroupParamDescriptor& group) {
        auto* p = d.defineChoiceParam(key);
        p->setLabel(label);
        for (const auto* n : names) p->appendOption(n);
        p->setDefault(0);
        p->setAnimates(false);
        p->setParent(group);
        return p;
    };
    select("scannerInput","Scanner preset",{scannerInputLabels[0],scannerInputLabels[1],
                                             scannerInputLabels[2],scannerInputLabels[3]},*basic);
    auto* viewer = select("viewerRectangle","Draw rectangle in viewer",{"Off","Film base","Picture"},*basic);
    viewer->setIsSecret(!rectangleOverlayAvailable());
    viewer->setEvaluateOnChange(false);
    text("setup","Scanner setup label (optional for presets)","",true);
    text("custom","Custom reconstruction","1 upstream 0 0 0 identity",true)
        ->setHint("Scale, upstream/subtract, three decoded offsets, identity/matrix, and nine row-major inverse coefficients for matrix.");
    text("flatId","Legacy upstream profile SHA-256","",true);
    stored(*text("upstreamBinding","Embedded upstream profile binding","",false),true);
    auto* path = text("upstreamPath","Upstream Flat Field profile (.cpf)","",true);
    path->setStringType(eStringTypeFilePath);
    path->setEvaluateOnChange(false);
    select("flatMode","Upstream flat mode",{"Full RGB","Brightness only","Spatial bypass"},*advanced);
    check("confirmed","Confirm custom decode and native geometry",true);
    auto* verified = check("verifiedBase","Patch is unexposed developed film and unclipped",true);
    verified->setParent(*basic);
    verified->setEvaluateOnChange(false);
    auto bounds = [&](const std::array<const char*,4>& names,const std::array<const char*,4>& labels,bool active) {
        for (std::size_t i=0;i<names.size();++i) {
            auto* p = d.defineIntParam(names[i]);
            p->setLabel(labels[i]);
            p->setHint("Top-left full-raster coordinates. Right and bottom are exclusive.");
            p->setDefault(0);
            p->setRange(0,maxCaptureSide);
            p->setDisplayRange(0,maxCaptureSide);
            p->setAnimates(false);
            p->setEvaluateOnChange(active);
            p->setParent(*advanced);
        }
    };
    bounds(baseEdges,{"Base left","Base top","Base right","Base bottom"},false);
    auto action = [&](const char* key,const char* label,GroupParamDescriptor& group) {
        auto* button=d.definePushButtonParam(key);
        button->setLabel(label);
        button->setParent(group);
    };
    action("importUpstream","Import upstream Flat Field profile",*advanced);
    action("measureBase","Measure film base from current frame",*basic);
    auto rgb = [&](const std::string& key,const std::string& label,double value,double displayMax,bool active) {
        for (const auto* c : channels) {
            auto* p = d.defineDoubleParam(key+c);
            p->setLabel(label+" "+c);
            p->setDefault(value);
            p->setRange(0,1e30);
            p->setDisplayRange(0,displayMax);
            p->setDigits(9);
            p->setAnimates(false);
            p->setEvaluateOnChange(active);
            p->setParent(*advanced);
        }
    };
    rgb("numericBase","Numeric film base",0,1,false);
    action("lockNumeric","Lock numeric film base",*advanced);
    bounds(pictureEdges,{"Picture left","Picture top","Picture right","Picture bottom"},true);
    select("filmType","Film type",{"Color negative","Monochrome negative"},*basic);
    select("responseOrigin","Response provenance",{"Nominal values","Measured response values entered"},*advanced)
        ->setHint("Film-base measurement establishes the anchor. Characterizing gamma or response requires separate exposure measurements.");
    select("curve","Inversion model",{"Straight line (base at K)","Base-subtracted (toe, base at zero)"},*basic);
    select("normalizationUnits","Roll normalization",{"Fixed K (existing values)","Common exposure stops"},*basic);
    auto* stops = d.defineDoubleParam("rollStops");
    stops->setLabel("Roll normalization (stops)");
    stops->setHint("Used with Common exposure stops. K = 2 to the power of stops. -3 stops gives K = 0.125.");
    stops->setDefault(-3);
    stops->setRange(-32,32);
    stops->setDisplayRange(-12,4);
    stops->setAnimates(false);
    stops->setParent(*basic);
    rgb("gamma","Color gamma",0.6,2,true);
    rgb("normalization","Fixed normalization K",1,2,true);
    auto scalar = [&](const char* key,const char* label,double value,double max,double displayMax) {
        auto* p=d.defineDoubleParam(key);
        p->setLabel(label);
        p->setDefault(value);
        p->setRange(0,max);
        p->setDisplayRange(0,displayMax);
        p->setDigits(9);
        p->setAnimates(false);
        p->setParent(*advanced);
    };
    scalar("monoGamma","Monochrome gamma",0.6,1e30,2);
    scalar("monoK","Monochrome fixed K",1,1e30,2);
    rgb("monoWeights","Monochrome density weight",1,2,true);
    scalar("minTransmission","Minimum valid transmission",0,1,1);
}

ImageEffect* Factory::createInstance(OfxImageEffectHandle h,ContextEnum)
{
    return new NegativeEffect(h);
}

} // namespace

void OFX::Plugin::getPluginIDs(PluginFactoryArray& factories)
{
    static Factory factory("org.cineprint.negative",1,1);
    factories.push_back(&factory);
}
