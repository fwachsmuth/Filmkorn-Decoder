// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "host_trace.hpp"
#include "window.hpp"
#include <ofxsImageEffect.h>
#include <ofxColour.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>

namespace {
using namespace OFX;
using cineprint::Buffer;

struct BoundaryTrial {
    int mode{}, nonce{};
    double time{};
    int messageReply{-1};
    std::string path;
};

thread_local BoundaryTrial* activeTrial = nullptr;

void rect(std::ostream& out, OfxRectI r)
{
    out << r.x1 << ',' << r.y1 << ',' << r.x2 << ',' << r.y2;
}

Buffer buffer(Image& img)
{
    if (img.getPixelDepth() != eBitDepthFloat || img.getPixelComponents() != ePixelComponentRGBA)
        throwSuiteStatusException(kOfxStatErrImageFormat);
    return {img.getPixelData(), img.getBounds(), img.getRowBytes()};
}

void imageInfo(std::ostream& out, const char* name, const Image& img)
{
    out << name << " bounds=";
    rect(out, img.getBounds());
    out << " pixelRoD=";
    rect(out, img.getRegionOfDefinition());
    out << " rowBytes=" << img.getRowBytes() << " PAR=" << img.getPixelAspectRatio()
        << " imageScale=" << img.getRenderScale().x << ',' << img.getRenderScale().y << '\n';
}

void values(std::ostream& out, const float* p)
{
    out << p[0] << ',' << p[1] << ',' << p[2] << ',' << p[3];
}

void sample(std::ostream& out, int x, int y, Buffer src, Buffer dst, OfxRectI win)
{
    out << "pixel " << x << ',' << y;
    if (x >= win.x1 && x < win.x2 && y >= win.y1 && y < win.y2) {
        out << " in=";
        values(out, src.pixel(x,y).data());
        out << " out=";
        values(out, dst.pixel(x,y).data());
    } else {
        out << " outside-window";
    }
    out << '\n';
}

void probePatch(std::ostream& out, int x, int y, Buffer src, OfxRectI win)
{
    const OfxRectI patch{x-8, y-8, x+8, y+8};
    out << "probePatch=";
    rect(out, patch);
    if (patch.x1 < win.x1 || patch.x2 > win.x2 || patch.y1 < win.y1 || patch.y2 > win.y2) {
        out << " outside-window\n";
        return;
    }
    std::array<double, 4> sum{};
    for (int j = patch.y1; j < patch.y2; ++j) {
        for (int i = patch.x1; i < patch.x2; ++i) {
            const auto pixel = src.pixel(i, j);
            for (int c = 0; c < 4; ++c) sum[c] += pixel[c];
        }
    }
    out << " meanRGBA=" << sum[0]/256 << ',' << sum[1]/256 << ','
        << sum[2]/256 << ',' << sum[3]/256 << '\n';
}

void windowStats(std::ostream& out, OfxRectI w, Buffer src, Buffer dst)
{
    std::array<float, 4> lo, hi;
    lo.fill(std::numeric_limits<float>::infinity());
    hi.fill(-std::numeric_limits<float>::infinity());
    std::array<std::uint64_t, 4> nonfinite{};
    bool identical = true;
    const auto bytes = (static_cast<std::ptrdiff_t>(w.x2) - w.x1) * 16;
    for (int y = w.y1; y < w.y2; ++y) {
        identical &= std::memcmp(src.address(w.x1,y), dst.address(w.x1, y), bytes) == 0;
        for (int x = w.x1; x < w.x2; ++x) {
            const auto p = src.pixel(x,y);
            for (int c = 0; c < 4; ++c) {
                if (std::isfinite(p[c])) {
                    lo[c] = std::min(lo[c], p[c]);
                    hi[c] = std::max(hi[c], p[c]);
                } else {
                    ++nonfinite[c];
                }
            }
        }
    }
    out << "windowBitEqual=" << identical << " finiteMin=";
    values(out, lo.data());
    out << " finiteMax=";
    values(out, hi.data());
    out << " nonfiniteRGBA=" << nonfinite[0] << ',' << nonfinite[1] << ','
        << nonfinite[2] << ',' << nonfinite[3] << '\n';
}

class Diagnostic final : public ImageEffect {
public:
    explicit Diagnostic(OfxImageEffectHandle h) : ImageEffect(h),
        sourceClip(fetchClip(kOfxImageEffectSimpleSourceClipName)),
        outputClip(fetchClip(kOfxImageEffectOutputClipName)),
        captureNumber(fetchIntParam("capture")), logPath(fetchStringParam("logPath")),
        probeX(fetchIntParam("x")), probeY(fetchIntParam("y")), failureMode(fetchChoiceParam("failureMode")) {}

    void render(const RenderArguments& a) override
    {
        if (a.isEnabledMetalRender || a.isEnabledCudaRender || a.isEnabledOpenCLRender)
            throwSuiteStatusException(kOfxStatErrUnsupported);
        const auto w = a.renderWindow;
        if (w.x2 <= w.x1 || w.y2 <= w.y1) return;
        std::unique_ptr<Image> input(sourceClip->fetchImage(a.time));
        std::unique_ptr<Image> output(outputClip->fetchImage(a.time));
        if (!input || !output) throwSuiteStatusException(kOfxStatFailed);
        auto src = buffer(*input);
        cineprint::traceRender("Diagnostic",a,*input,*output,*sourceClip,*this);
        auto dst = buffer(*output);
        if (!src.covers(w) || !dst.covers(w)) throwSuiteStatusException(kOfxStatErrImageFormat);

        int mode{};
        failureMode->getValueAtTime(a.time,mode);
        if (mode != 0 && activeTrial) {
            activeTrial->mode = mode;
            activeTrial->nonce = captureNumber->getValueAtTime(a.time);
            activeTrial->time = a.time;
            logPath->getValueAtTime(a.time,activeTrial->path);
            if (mode == 3) {
                if (!cineprint::paintRenderError(dst,w,[this] { return abort(); }))
                    throwSuiteStatusException(kOfxStatFailed);
                return;
            }
            if (mode == 2) {
                try {
                    activeTrial->messageReply = int(sendMessage(Message::eMessageError,"deliberateFailure",
                                                                "Filmkorn Diagnostic: deliberate render failure"));
                } catch (...) {
                    activeTrial->messageReply = -2;
                }
            }
            throwSuiteStatusException(kOfxStatFailed);
        }
        if (!cineprint::copyWindow(src, dst, w, [this] { return abort(); })) return;

        int capture = captureNumber->getValue();
        // Descriptor requests one render at a time per instance.
        if (capture == 0 || capture == lastCapture) return;
        std::string path;
        logPath->getValue(path);
        if (path.empty()) return;
        auto* host = getImageEffectHostDescription();
        std::ostringstream record;
        record.imbue(std::locale::classic());
        // Keep the capture record marker stable for the scanner comparison tools.
        record << std::setprecision(17) << "CinePrint capture=" << capture << " time=" << a.time
               << " host=" << host->hostName << " api=" << host->APIVersionMajor << '.' << host->APIVersionMinor
               << " backend=CPU format=float32-RGBA renderScale=" << a.renderScale.x << ',' << a.renderScale.y
               << " window=";
        rect(record, w);
        record << '\n';
        imageInfo(record, "source", *input);
        imageInfo(record, "output", *output);
        const auto colour = sourceClip->getPropertySet().propGetString(kOfxImageClipPropColourspace, 0, false);
        record << "sourceColourspace=" << (colour.empty() ? "(unreported)" : colour)
               << " sensorClippingEvidence=unavailable-through-diagnostic\n";
        windowStats(record, w, src, dst);
        // Pixel RoD centers also give repeatable probes when the render window is partial.
        const auto r = input->getRegionOfDefinition();
        for (int j = 0; j < 4; ++j) {
            for (int i = 0; i < 4; ++i) {
                int x = r.x1 + (2*i+1) * (static_cast<long long>(r.x2) - r.x1) / 8;
                int y = r.y1 + (2*j+1) * (static_cast<long long>(r.y2) - r.y1) / 8;
                sample(record, x, y, src, dst, w);
            }
        }
        const int x = probeX->getValue();
        const int y = probeY->getValue();
        sample(record, x, y, src, dst, w);
        probePatch(record, x, y, src, w);
        record << "end capture=" << capture << '\n';

        static std::mutex logMutex;
        std::lock_guard<std::mutex> guard(logMutex);
        std::ofstream log;
        if (path.front() == '/') log.open(path, std::ios::app);
        if (log.is_open()) {
            log << record.str();
            log.close();
        }
        if (path.front() != '/' || !log) {
            if (host->supportsMessageSuiteV2) setPersistentMessage(Message::eMessageError, "capture", "Cannot append capture. Check the log path and permissions.");
            throwSuiteStatusException(kOfxStatFailed);
        }
        if (host->supportsMessageSuiteV2) clearPersistentMessage();
        lastCapture = capture;
    }

private:
    Clip* sourceClip;
    Clip* outputClip;
    IntParam* captureNumber;
    StringParam* logPath;
    IntParam* probeX;
    IntParam* probeY;
    ChoiceParam* failureMode;
    int lastCapture = 0;
};

class Factory : public PluginFactoryHelper<Factory> {
public:
    using PluginFactoryHelper<Factory>::PluginFactoryHelper;
    void describe(ImageEffectDescriptor&) override;
    void describeInContext(ImageEffectDescriptor&,ContextEnum) override;
    ImageEffect* createInstance(OfxImageEffectHandle,ContextEnum) override;

    OfxPluginEntryPoint* getMainEntry() override { return observedEntry; }

private:
    static OfxStatus observedEntry(const char* action, const void* handle,
                                   OfxPropertySetHandle in, OfxPropertySetHandle out)
    {
        if (std::strcmp(action,kOfxImageEffectActionRender) != 0) return mainEntry(action,handle,in,out);
        BoundaryTrial trial;
        auto* preceding = activeTrial;
        activeTrial = &trial;
        const auto status = mainEntry(action,handle,in,out);
        activeTrial = preceding;
        if (trial.mode != 0) {
            // This is the final host-facing status, after the SDK translates any
            // exception. No status is inferred from Diagnostic::render.
            try {
                const OFX::PropertySet properties(in);
                const auto flag = [&](const char* property) {
                    if (properties.propGetDimension(property,false) == 0) return -1;
                    return properties.propGetInt(property,0,false);
                };
                std::ostringstream line;
                line << "CinePrint render boundary nonce=" << trial.nonce << " mode=" << trial.mode
                     << " time=" << trial.time << " interactive=" << flag(kOfxPropIsInteractive)
                     << " interactiveRender=" << flag(kOfxImageEffectPropInteractiveRenderStatus)
                     << " messageReply="
                     << trial.messageReply << " status=" << status << '\n';
                static std::mutex logMutex;
                std::lock_guard<std::mutex> guard(logMutex);
                if (!trial.path.empty() && trial.path.front() == '/')
                    std::ofstream(trial.path,std::ios::app) << line.str();
                std::fputs(line.str().c_str(),stdout);
                std::fflush(stdout);
            } catch (...) {
                // Observation must never replace the recorded ABI status.
            }
        }
        return status;
    }
};
void Factory::describe(ImageEffectDescriptor& d)
{
    d.setLabels("Filmkorn Diagnostic", "Filmkorn Diagnostic", "Filmkorn Diagnostic");
    d.setPluginGrouping("Filmkorn Decoder");
    d.addSupportedContext(eContextFilter);
    d.addSupportedBitDepth(eBitDepthFloat);
    d.setRenderThreadSafety(eRenderInstanceSafe);
    d.setHostFrameThreading(false);
    d.setSupportsTiles(false);
    d.setSupportsMultiResolution(true);
}

void Factory::describeInContext(ImageEffectDescriptor& d, ContextEnum)
{
    for (auto name : {kOfxImageEffectSimpleSourceClipName, kOfxImageEffectOutputClipName}) {
        auto* clip = d.defineClip(name);
        clip->addSupportedComponent(ePixelComponentRGBA);
        clip->setSupportsTiles(false);
    }
    auto* page = d.definePageParam("Controls");
    auto* path = d.defineStringParam("logPath");
    path->setLabels("Capture log path", "Log path", "Capture log path");
    path->setHint("Absolute path to a local text log. Captures append to this file.");
    path->setAnimates(false);
    page->addChild(*path);
    for (auto name : {"x", "y", "capture"}) {
        const bool capture = std::string(name) == "capture";
        const std::string label = capture ? "Capture number" : std::string("Probe ") + name;
        auto* p = d.defineIntParam(name);
        p->setLabels(label, label, label);
        p->setDefault(0);
        p->setRange(capture ? 0 : -1000000, 1000000);
        p->setDisplayRange(0, capture ? 100 : 4096);
        p->setAnimates(false);
        if (capture) p->setCacheInvalidation(eCacheInvalidateValueAll);
        page->addChild(*p);
    }
    auto* test = d.defineChoiceParam("failureMode");
    test->setLabel("Render failure experiment");
    test->appendOption("Off (normal diagnostic)");
    test->appendOption("Return Failed");
    test->appendOption("Error message then Failed");
    test->appendOption("Render warning pattern");
    test->setAnimates(false);
    test->setCacheInvalidation(eCacheInvalidateValueAll);
    page->addChild(*test);
}

ImageEffect* Factory::createInstance(OfxImageEffectHandle handle, ContextEnum)
{
    return new Diagnostic(handle);
}
} // namespace

void OFX::Plugin::getPluginIDs(PluginFactoryArray& factories)
{
    static Factory factory("org.cineprint.diagnostic", 1, 1);
    factories.push_back(&factory);
}
