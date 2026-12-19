// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "cineprint.hpp"
#include <functional>

namespace cineprint {
// Report failures during render, with coordinates from the top left of the raster.
using RejectedSample = std::function<void(Pixel, int, int, const char*)>;
}
