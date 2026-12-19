// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "flat_profile.hpp"
#include "render_geometry.hpp"
#include "window.hpp"
#include "../render_observer.hpp"
#include <stdexcept>

namespace cineprint {

inline void validateFlatGeometry(Geometry capture, OfxRectI sourceRoD, OfxRectI outputRoD,
                                 OfxPointD actionScale, OfxPointD sourceScale, OfxPointD outputScale,
                                 double sourcePAR, double outputPAR)
{
    const OfxRectI expected{0, 0, capture.width, capture.height};
    if (!supportedRaster(capture) || !sameRect(sourceRoD, expected) || !sameRect(outputRoD, expected)
        || actionScale.x != 1 || actionScale.y != 1 || sourceScale.x != 1 || sourceScale.y != 1
        || outputScale.x != 1 || outputScale.y != 1 || sourcePAR != 1 || outputPAR != 1) {
        throw std::invalid_argument("profile requires matching full-resolution, origin-zero, square-pixel geometry");
    }
}

inline FlatField calibrateFlat(const FlatProfileConfig& p, Buffer source)
{
    const auto g = p.geometry;
    const OfxRectI full{0, 0, g.width, g.height};
    const std::string raster = std::to_string(g.width) + " x " + std::to_string(g.height);
    if (!supportedRaster(g)) {
        throw std::invalid_argument("calibration raster " + raster +
            " exceeds the supported capture limits. Match the timeline to the source dimensions");
    }
    if (!sameRect(source.bounds, full)) {
        const auto b = source.bounds;
        throw std::invalid_argument("calibration received Source bounds [" +
            std::to_string(b.x1) + "," + std::to_string(b.y1) + "," +
            std::to_string(b.x2) + "," + std::to_string(b.y2) +
            "] for a " + raster + " raster. Use a full native-resolution render");
    }
    if (!source.covers(full)) {
        throw std::invalid_argument("calibration did not receive readable full-raster float RGBA pixels");
    }
    const auto read = [&](int x, int y) {
        const auto px = source.pixel(x, g.height-1-y);
        return Pixel{{px[0], px[1], px[2]}, px[3]};
    };
    return FlatField::calibrateDecoded(read, g, p.region, p.reconstruction, {}, true);
}

inline FlatField mapForRenderRaster(const FlatProfile& profile, Geometry raster)
{
    // Keep every gain sample and its normalized grid position. The core
    // evaluates that same grid at the centers of the validated preview raster.
    return FlatField::fromGainGrid(raster,profile.reconstruction.domain(),{},
                                   profile.flat.diagnostics(),profile.flat.gainGrid());
}

template<class Abort>
bool renderFlat(const FlatProfile& profile, const FlatField& map, Geometry raster,
                FlatMode mode, Buffer source, Buffer output, OfxRectI window, Abort abort, const RejectedSample& rejected = {})
{
    const OfxRectI full{0, 0, raster.width, raster.height};
    if (!supportedRaster(raster) || !sameRect(source.bounds, full) || !sameRect(output.bounds, full)
        || !source.covers(window) || !output.covers(window)
        || window.x1 >= window.x2 || window.y1 >= window.y2) {
        throw std::invalid_argument("flat correction requires full capture buffers and a valid render window");
    }
    for (int y = 0; y < raster.height; ++y) {
        if (abort()) return false;
        for (int x = 0; x < raster.width; ++x) {
            const auto p = source.pixel(x, y);
            try {
                const auto sample = profile.reconstruction.reconstruct(
                    {{p[0], p[1], p[2]}, p[3]}, profile.config.reconstruction.decodedSource);
                // OFX integer Y is bottom-up. The calibration grid has top-left indices.
                const auto corrected = map.apply(sample, raster, x, raster.height - 1 - y, mode);
                if (y < window.y1 || y >= window.y2 || x < window.x1 || x >= window.x2) continue;
                auto* dst = output.address(x, y);
                std::memcpy(dst, corrected.pixel().rgb.data(), 3*sizeof(float));
                std::memmove(dst + 3*sizeof(float), p.data() + 3, sizeof(float));
            } catch (const std::exception& e) {
                if (rejected) rejected({{p[0],p[1],p[2]},p[3]}, x, raster.height-1-y, e.what());
                throw;
            }
        }
    }
    return true;
}

template<class Abort>
bool renderFlat(const FlatProfile& profile, FlatMode mode, Buffer source, Buffer output,
                OfxRectI window, Abort abort)
{
    return renderFlat(profile,profile.flat,profile.config.geometry,mode,source,output,window,abort);
}

} // namespace cineprint
