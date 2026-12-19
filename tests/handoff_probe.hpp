// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "render.hpp"

namespace filmkorn_test {
// Native Resolve regression at source 794, top-left (3444,455). Called only
// in a separately configured host-test build during an active Metal action.
void handoffProbe(void* queue, cineprint::metal::Image image, double time, const char* stage,
                  const cineprint::ReconstructionSettings* reconstruction = nullptr);
}
