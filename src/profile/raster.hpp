// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "cineprint.hpp"
#include <cstdint>

namespace cineprint {

// Profile and Decoder rasters are complete, origin-zero scans. This is
// independent of gain-grid storage and the core's mapped coordinate space.
inline constexpr int maxCaptureSide = 8192;
inline constexpr std::int64_t maxCapturePixels = 24'000'000;
inline constexpr std::int64_t legacyCapturePixels = 4056 * 3040;

inline constexpr bool supportedRaster(Geometry g)
{
    return g.left == 0 && g.top == 0 && g.width > 0 && g.height > 0
        && g.width <= maxCaptureSide && g.height <= maxCaptureSide
        && std::int64_t(g.width) * g.height <= maxCapturePixels;
}

inline constexpr bool withinCapture(Rectangle r, Geometry g)
{
    return r.left >= 0 && r.top >= 0 && r.right <= g.width && r.bottom <= g.height
        && r.left < r.right && r.top < r.bottom;
}

} // namespace cineprint
