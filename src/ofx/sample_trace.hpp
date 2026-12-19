// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "../render_observer.hpp"
#include <ofxsImageEffect.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace cineprint {
class ActionRejections {
public:
    ActionRejections(const char* effect, const void* instance, const OFX::RenderArguments& args)
        : effect_(effect), instance_(instance), args_(args) {}

    RejectedSample observe(Geometry raster, const ReconstructionSettings& settings,
                           RGB base = {}, RGB floors = {}, RGB weights = {1,1,1}) {
        static const bool enabled = std::getenv("FILMKORN_TRACE_REJECTIONS") != nullptr;
        if (!enabled || reports_.load(std::memory_order_relaxed) >= limit_) return {};
        const auto id = sequence_.fetch_add(1, std::memory_order_relaxed);
        return [this,id,raster,&settings,base,floors,weights](Pixel p, int x, int y, const char* reason) {
            if (reported_.exchange(true) || reports_.fetch_add(1) >= limit_) return;
            RGB signal{};
            bool reconstructed = false;
            try {
                ScannerSignalReconstruction recon(settings);
                signal = recon.reconstruct(p,settings.decodedSource).pixel().rgb;
                reconstructed = true;
            } catch (const std::exception&) {}
            unsigned mask = 0;
            for (int c=0;c<3;++c)
                if (base[c]>0 && weights[c]!=0 && reconstructed &&
                    (!(signal[c]>0) || signal[c]<double(base[c])*floors[c])) mask |= 1u<<c;
            std::fprintf(stderr,
                "Filmkorn rejection effect=%s instance=%p action=%llu time=%.12g backend=%s "
                "raster=%dx%d window=%d,%d,%d,%d witness_top_left=%d,%d raw=%a,%a,%a,%a "
                "reconstructed=%d signal=%a,%a,%a base=%a,%a,%a floor=%a,%a,%a "
                "transmission_channel_mask=%u reason=%s\n",
                effect_,instance_,(unsigned long long)id,args_.time,args_.isEnabledMetalRender?"Metal":"CPU",
                raster.width,raster.height,args_.renderWindow.x1,args_.renderWindow.y1,
                args_.renderWindow.x2,args_.renderWindow.y2,x,y,p.rgb[0],p.rgb[1],p.rgb[2],p.alpha,
                reconstructed,signal[0],signal[1],signal[2],base[0],base[1],base[2],
                floors[0],floors[1],floors[2],mask,reason);
        };
    }
private:
    static constexpr unsigned limit_=128;
    inline static std::atomic<unsigned> reports_{0};
    inline static std::atomic<std::uint64_t> sequence_{1};
    std::atomic<bool> reported_{false};
    const char* effect_;
    const void* instance_;
    const OFX::RenderArguments& args_;
};

} // namespace cineprint
