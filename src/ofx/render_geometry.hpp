// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "raster.hpp"
#include <ofxCore.h>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace cineprint {

inline bool validCaptureExtent(double left, double bottom, double right, double top)
{
    return left == 0 && bottom == 0 && right > 0 && right <= maxCaptureSide
        && top > 0 && top <= maxCaptureSide && right == int(right) && top == int(top)
        && supportedRaster({0,0,int(right),int(top)});
}

inline bool sameRect(OfxRectI a, OfxRectI b)
{
    return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2;
}

inline bool unitScale(OfxPointD scale)
{
    return scale.x == 1 && scale.y == 1;
}

struct ImageGeometry {
    OfxRectI rod;
    OfxPointD scale;
    double pixelAspectRatio;
};

inline Geometry checkedRenderRaster(Geometry capture, ImageGeometry source, ImageGeometry output,
                                    OfxPointD actionScale)
{
    const auto consistentScale = [&](OfxPointD imageScale) {
        return unitScale(imageScale) || (imageScale.x == actionScale.x && imageScale.y == actionScale.y);
    };
    const auto r = source.rod;
    // Resolve reports unit image scales for the reduced buffers we observed.
    // Their geometry must still agree with the explicit action scale.
    // Allow numerical rounding in the reported scale, without allowing a whole pixel discrepancy.
    if (!supportedRaster(capture) || !sameRect(r,output.rod)
        || r.x1 != 0 || r.y1 != 0 || r.x2 <= 0 || r.y2 <= 0
        || source.pixelAspectRatio != 1 || output.pixelAspectRatio != 1
        || !(actionScale.x > 0 && actionScale.x <= 1 && actionScale.x == actionScale.y)
        || !consistentScale(source.scale) || !consistentScale(output.scale)
        || std::abs(capture.width*actionScale.x-r.x2) > 1e-8
        || std::abs(capture.height*actionScale.y-r.y2) > 1e-8) {
        throw std::invalid_argument("render requires the native raster or a matching proportional full-frame scale");
    }
    return {0,0,r.x2,r.y2};
}

inline void requireCanonicalCapture(Geometry capture, OfxRectD source,
                                   OfxPointD project, OfxPointD offset)
{
    if (source.x1 != 0 || source.y1 != 0 || source.x2 != capture.width || source.y2 != capture.height
        || project.x != capture.width || project.y != capture.height || offset.x != 0 || offset.y != 0) {
        throw std::invalid_argument("reduced render does not match the locked canonical capture and project raster");
    }
}

inline Rectangle pictureInRenderRaster(Rectangle picture, Geometry capture, Geometry raster)
{
    const auto inward = [](int coordinate, int oldSize, int newSize, bool lowerEdge) {
        return int((std::int64_t(coordinate)*newSize + (lowerEdge ? oldSize-1 : 0))/oldSize);
    };
    // Include only complete scaled pixel footprints inside the native picture.
    return {
        inward(picture.left,capture.width,raster.width,true),
        inward(picture.top,capture.height,raster.height,true),
        inward(picture.right,capture.width,raster.width,false),
        inward(picture.bottom,capture.height,raster.height,false)
    };
}

} // namespace cineprint
