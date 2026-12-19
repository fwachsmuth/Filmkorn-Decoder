// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "geometry.hpp"
#include "film_base.hpp"
#include <cmath>
#include <algorithm>

namespace cineprint {
void requireSetupGeometry(Geometry declared, const PreviewRequest& host)
{
    const CaptureMapping verified(declared,host);
    const std::array<double,2> one{1,1};
    if (host.thumbnail || !(host.source==declared) || !(host.canonical==declared)
        || host.actionScale!=one || host.sourceScale!=one || host.outputScale!=one)
        throw std::invalid_argument("Acquire the reference from the native full-resolution source");
}

void requireNativeReference(Geometry declared, const PreviewRequest& host)
{
    requireSetupGeometry(declared,host);
    if (!host.verifiedFullQuality)
        throw std::invalid_argument("Acquire the reference from the native full-resolution source");
}

PreviewRequest PreviewRequest::native(Geometry capture)
{
    return {capture,capture,capture,capture};
}

std::optional<Geometry> nativeCapture(Acquisition acquisition)
{
    switch (acquisition) {
    case Acquisition::Other: return std::nullopt;
    case Acquisition::Filmkorn2K12: return Geometry{0,0,2028,1520};
    case Acquisition::Filmkorn4K12: return Geometry{0,0,4056,3040};
    }
    throw std::invalid_argument("Unknown acquisition preset");
}

static void validatePresentation(const PreviewRequest& h)
{
    const auto r=h.source,c=h.canonical;
    // Resolve reports the thumbnail scale rounded to binary32, even in the
    // double-valued OFX property (notably 576/507 on a 2K Quarter timeline).
    const auto matchesScale=[](double actual,int pixels,int canonical) {
        const double ratio=double(pixels)/canonical;
        return std::abs(actual-ratio)<=1e-8 || actual==double(float(ratio));
    };
    const auto unit = std::array<double,2>{1,1};
    if (!supportedRaster(r) || !supportedRaster(c)
        || !(r==h.output) || !(c==h.project)
        || !matchesScale(h.actionScale[0],r.width,c.width)
        || !matchesScale(h.actionScale[1],r.height,c.height)
        || (h.sourceScale!=unit && h.sourceScale!=h.actionScale)
        || (h.outputScale!=unit && h.outputScale!=h.actionScale)
        || !h.progressive || h.transformed || h.sourcePAR!=1 || h.outputPAR!=1)
        throw std::invalid_argument("Use native square-pixel progressive media and place transforms after Decoder");
}

// Compare centers to the optical edges before converting to the gate raster.
// The gate itself can have a fractional Fit offset on a rounded timeline.
CaptureMapping::CaptureMapping(int across,int down,Geometry reference,const PreviewRequest& h)
    : capture_(reference),aspect_{across,down}
{
    validatePresentation(h);
    if (!supportedRaster(reference) || across<=0 || down<=0 || across>maxCaptureSide || down>maxCaptureSide)
        throw std::invalid_argument("Invalid scan shape or gate image.");
    const std::int64_t a=across,b=down,w=h.source.width,height=h.source.height;
    p_=std::min(w*b,height*a);
    q_=std::min(reference.width*b,reference.height*a);
    padX_=w*q_-reference.width*p_;
    padY_=height*q_-reference.height*p_;
    const auto edge=[&](std::int64_t size,std::int64_t unit,int sign) {
        return int((size*unit+sign*p_+unit-1)/(2*unit));
    };
    support_={edge(w,b,-1),edge(height,a,-1),edge(w,b,1),edge(height,a,1)};
}

CaptureMapping::CaptureMapping(Geometry capture, const PreviewRequest& h, Acquisition acquisition) : capture_(capture)
{
    const auto r = h.source, c = h.canonical;
    const bool native = c == capture;
    const bool half = std::int64_t(c.width)*2 == capture.width && std::int64_t(c.height)*2 == capture.height;
    const bool quarter = std::int64_t(c.width)*4 == capture.width && std::int64_t(c.height)*4 == capture.height;
    const auto qualified = nativeCapture(acquisition);
    if (qualified && !(*qualified==capture))
        throw std::invalid_argument("Declared acquisition and native capture size disagree");
    // Resolve 21.2.1, original framing. These are geometry observations
    // only. Other custom scans retain the native-canonical contract.
    const bool measured = capture==Geometry{0,0,6000,4000};
    // Resolve chooses the thumbnail canvas. Only a flagged thumbnail may
    // need padding to fit the complete scan at a different aspect ratio.
    const bool proportional = std::int64_t(r.width)*c.height == std::int64_t(r.height)*c.width
                           && r.width<=c.width && r.height<=c.height;
    validatePresentation(h);
    if (!supportedRaster(capture) || !(native || ((qualified || measured) && (half || quarter)))
        || (!h.thumbnail && !(r==c || (native && proportional))))
        throw std::invalid_argument("Use native square-pixel progressive media and place transforms after Decoder");
    // Uniform fit. Store twice each padding offset in units of 1/q to keep
    // inward rounding exact even on an integer edge with fractional scale.
    if (std::int64_t(r.width)*capture.height <= std::int64_t(r.height)*capture.width) {
        p_=r.width; q_=capture.width;
    } else {
        p_=r.height; q_=capture.height;
    }
    padX_=r.width*q_-capture.width*p_;
    padY_=r.height*q_-capture.height*p_;
}

std::array<double,2> CaptureMapping::center(int x, int y) const
{
    return {double((2LL*x+1)*q_-padX_)/(2*p_), double((2LL*y+1)*q_-padY_)/(2*p_)};
}

Rectangle CaptureMapping::capturedCenters() const
{
    if (aspect_[0]) return support_;
    // First integer x with (2*x+1)*q >= 2*p*edge + pad.
    const auto edge=[&](int v,std::int64_t pad) { return int((2*p_*v+pad+q_-1)/(2*q_)); };
    return {edge(0,padX_),edge(0,padY_),edge(capture_.width,padX_),edge(capture_.height,padY_)};
}

std::array<double,4> CaptureMapping::project(Rectangle r) const
{
    if (!withinCapture(r,capture_)) throw std::invalid_argument("Area outside the reference image.");
    const auto edge=[&](int v,std::int64_t pad) { return double(2*p_*v+pad)/(2*q_); };
    return {edge(r.left,padX_),edge(r.top,padY_),edge(r.right,padX_),edge(r.bottom,padY_)};
}

Rectangle CaptureMapping::inward(Rectangle r) const
{
    // A measurement may use only whole pixels inside the original selection.
    // Rounding outwards here can bring a perforation back into a small patch.
    if (!withinCapture(r,capture_)) throw std::invalid_argument("Picture is outside the native capture");
    const auto edge = [&](int v, std::int64_t pad, bool lower) {
        return int((2*p_*v+pad+(lower ? 2*q_-1 : 0))/(2*q_));
    };
    if (aspect_[0]) {
        const auto bounds=capturedCenters();
        return {std::max(bounds.left,edge(r.left,padX_,true)),std::max(bounds.top,edge(r.top,padY_,true)),
                std::min(bounds.right,edge(r.right,padX_,false)),std::min(bounds.bottom,edge(r.bottom,padY_,false))};
    }
    return {edge(r.left,padX_,true),edge(r.top,padY_,true),edge(r.right,padX_,false),edge(r.bottom,padY_,false)};
}
}
