// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <ofxsImageEffect.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <set>
#include <sstream>

namespace cineprint {

inline const char* renderBackend(const OFX::RenderArguments& args)
{
    return args.isEnabledMetalRender ? "Metal" : args.isEnabledCudaRender ? "CUDA" :
           args.isEnabledOpenCLRender ? "OpenCL" : "CPU";
}

// Keep every request, including repeated thumbnails and failures before dispatch.
// The optional file works when the host discards standard error.
class DecoderTrace {
    const OFX::RenderArguments& args_;
    OfxRectI raster_{};
    const bool& thumbnail_;
    const char* result_="cancelled";
    char diagnostic_[512]{};
    using Clock=std::chrono::system_clock;
    Clock::time_point start_{};
#ifdef _WIN32
    static auto path() { return _wgetenv(L"FILMKORN_HOST_TRACE_FILE"); }
#else
    static auto path() { return std::getenv("FILMKORN_HOST_TRACE_FILE"); }
#endif
public:
    DecoderTrace(const OFX::RenderArguments& args,const bool& thumbnail)
        : args_(args),thumbnail_(thumbnail) {
        static const bool enabled=[] { const auto p=path(); return p && *p; }();
        if (enabled) start_=Clock::now();
    }
    void sourceBounds(OfxRectI bounds) { raster_=bounds; }
    void finish(const char* result, const char* detail=nullptr) {
        result_=result;
        if (detail && start_!=Clock::time_point{}) {
            std::snprintf(diagnostic_,sizeof diagnostic_,"%s",detail);
            for (char& c:diagnostic_) if (c=='\r' || c=='\n') c=' ';
        }
    }
    ~DecoderTrace() {
        if (start_==Clock::time_point{}) return;
        static std::mutex mutex;
        std::lock_guard<std::mutex> guard(mutex);
        const auto dest=path();
        if (!dest || !*dest) return;
#ifdef _WIN32
        FILE* file=_wfopen(dest,L"ab");
#else
        FILE* file=std::fopen(dest,"ab");
#endif
        if (!file) return;
        const auto w=args_.renderWindow;
        std::fprintf(file,"render start_ms=%lld time=%.12g backend=%s thumbnail=%d bounds=%d,%d,%d,%d "
                          "window=%d,%d,%d,%d scale=%.9g,%.9g result=%s diagnostic=%s\n",
            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(start_.time_since_epoch()).count()),
            args_.time,renderBackend(args_),int(thumbnail_),raster_.x1,raster_.y1,raster_.x2,raster_.y2,
            w.x1,w.y1,w.x2,w.y2,args_.renderScale.x,args_.renderScale.y,
            std::uncaught_exceptions() ? "failed" : result_,diagnostic_);
        std::fclose(file);
    }
};

class ActionTiming {
public:
    ActionTiming(const char* effect, const OFX::RenderArguments& args)
        : effect_(effect), args_(args) {
        if (enabled()) start_=Clock::now();
    }
    ~ActionTiming() {
        if (!enabled()) return;
        const double ms=std::chrono::duration<double,std::milli>(Clock::now()-start_).count();
        std::fprintf(stderr,"Filmkorn action effect=%s backend=%s window=%dx%d time=%.8g action_ms=%.4f\n",
                     effect_,renderBackend(args_),
                     args_.renderWindow.x2-args_.renderWindow.x1,args_.renderWindow.y2-args_.renderWindow.y1,
                     args_.time,ms);
    }
private:
    using Clock=std::chrono::steady_clock;
    static bool enabled() {
        static const bool trace=std::getenv("FILMKORN_METAL_TIMING")!=nullptr;
        return trace;
    }
    const char* effect_;
    const OFX::RenderArguments& args_;
    Clock::time_point start_{};
};

inline bool traceHost()
{
    static const bool enabled = std::getenv("FILMKORN_TRACE_HOST") != nullptr
                             || std::getenv("CINEPRINT_TRACE_HOST") != nullptr;
    return enabled;
}

inline void traceOnce(const std::string& text)
{
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard<std::mutex> lock(mutex);
    if (seen.size() < 128 && seen.insert(text).second) std::fprintf(stderr,"%s\n",text.c_str());
}

template<class Rectangle>
void traceRect(std::ostream& out, Rectangle r)
{
    out << r.x1 << ',' << r.y1 << ',' << r.x2 << ',' << r.y2;
}

inline void traceRender(const char* effect, const OFX::RenderArguments& args,
                        const OFX::Image& in, const OFX::Image& out,
                        OFX::Clip& source, const OFX::ImageEffect& instance)
{
    if (!traceHost()) return;
    std::ostringstream line;
    line << "Filmkorn Decoder host geometry " << effect << " scale=" << args.renderScale.x << ','
         << args.renderScale.y << " window=";
    traceRect(line,args.renderWindow);
    line << " backend=" << renderBackend(args)
         << " thumbnail=" << source.getPropertySet().propGetInt("kOfxImageClipPropThumbnail",0,false)
         << " actionField=" << args.fieldToRender
         << " sourceFieldOrder=" << source.getPropertySet().propGetString(kOfxImageClipPropFieldOrder,0,false);
    for (const auto* image : {&in,&out}) {
        line << " imageField=" << image->getPropertySet().propGetString(kOfxImagePropField,0,false) << " bounds=";
        traceRect(line,image->getBounds());
        line << " pixelRoD=";
        traceRect(line,image->getRegionOfDefinition());
        line << " imageScale=" << image->getRenderScale().x << ',' << image->getRenderScale().y
             << " PAR=" << image->getPixelAspectRatio();
    }
    try {
        line << " SourceCanonicalRoD=";
        traceRect(line,source.getRegionOfDefinition(args.time));
        const auto projectSize = instance.getProjectSize();
        const auto projectOffset = instance.getProjectOffset();
        line << " projectSize=" << projectSize.x << ',' << projectSize.y
             << " projectOffset=" << projectOffset.x << ',' << projectOffset.y;
    } catch (const std::exception& e) {
        line << " canonical trace unavailable: " << e.what();
    }
    traceOnce(line.str());
}

} // namespace cineprint
