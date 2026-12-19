// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#if !defined(__APPLE__) || !defined(__arm64__)
#error Filmkorn Metal requires Apple Silicon
#endif
#include "render.hpp"
#include <ofxsImageEffect.h>
#include <cstdlib>

namespace cineprint {
inline Rectangle metalRect(OfxRectI r) {
    return {r.x1, r.y1, r.x2, r.y2};
}
inline metal::Image metalImage(OFX::Image& image) {
    if (image.getPixelDepth() != OFX::eBitDepthFloat ||
        image.getPixelComponents() != OFX::ePixelComponentRGBA)
        throw std::invalid_argument("Metal rendering requires float32 RGBA");
    return {image.getPixelData(), metalRect(image.getBounds()), image.getRowBytes()};
}
inline void describeMetal(OFX::ImageEffectDescriptor& d) {
    if (OFX::getImageEffectHostDescription()->supportsMetalRender && !std::getenv("FILMKORN_FORCE_CPU"))
        d.setSupportsMetalRender(true);
}
} // namespace cineprint
