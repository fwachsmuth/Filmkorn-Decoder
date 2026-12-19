// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <ofxCore.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cineprint {

struct Buffer {
    void* data;
    OfxRectI bounds;
    int rowBytes;

    bool covers(OfxRectI window) const
    {
        const auto width = static_cast<std::int64_t>(bounds.x2) - bounds.x1;
        const auto stride = static_cast<std::int64_t>(rowBytes);
        return data && bounds.x1 <= window.x1 && window.x2 <= bounds.x2 &&
               bounds.y1 <= window.y1 && window.y2 <= bounds.y2 &&
               (stride < 0 ? -stride : stride) >= width * 16;
    }

    std::array<float,4> pixel(int x, int y) const
    {
        std::array<float,4> rgba;
        std::memcpy(rgba.data(), address(x,y), sizeof(rgba));
        return rgba;
    }

    std::byte* address(int x, int y) const
    {
        const auto row = static_cast<std::ptrdiff_t>(y) - bounds.y1;
        const auto col = static_cast<std::ptrdiff_t>(x) - bounds.x1;
        return static_cast<std::byte*>(data) + row * rowBytes + col * 16;
    }
};

// Both float RGBA buffers must cover the requested window. OFX bounds are half-open.
template<class Abort>
bool copyWindow(Buffer source, Buffer output, OfxRectI window, Abort abort)
{
    const auto bytes = (static_cast<std::ptrdiff_t>(window.x2) - window.x1) * 16;
    for (int y = window.y1; y < window.y2; ++y) {
        if (abort()) return false;
        std::memmove(output.address(window.x1, y), source.address(window.x1, y), bytes);
    }
    return true;
}

// Render failures can be converted to Source passthrough by the host. An opaque
// magenta/black diagonal pattern is a delivery-visible substitute when CPU
// Output is writable. Never report success with an incompletely written window.
template<class Abort>
bool paintRenderError(Buffer output, OfxRectI window, Abort abort)
{
    if (window.x1 >= window.x2 || window.y1 >= window.y2 || !output.covers(window)) return false;
    const auto width = output.bounds.x2 - std::int64_t(output.bounds.x1);
    for (int y = window.y1; y < window.y2; ++y) {
        if (abort()) return false;
        for (int x = window.x1; x < window.x2; ++x) {
            const auto diagonal = (std::int64_t(x) - output.bounds.x1) + (std::int64_t(y) - output.bounds.y1);
            const float warning = ((diagonal * 12) / width) % 2 == 0 ? 1.f : 0.f;
            const float rgba[]{warning, 0.f, warning, 1.f};
            std::memcpy(output.address(x,y), rgba, sizeof(rgba));
        }
    }
    return true;
}

} // namespace cineprint
