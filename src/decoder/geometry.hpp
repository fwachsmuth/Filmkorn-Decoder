// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "cineprint.hpp"
#include <cstdint>

namespace cineprint {
enum class Acquisition { Other, Filmkorn2K12, Filmkorn4K12 };

std::optional<Geometry> nativeCapture(Acquisition acquisition);

// All rectangles and pixel centers supplied by the adapter are already top-left.
struct PreviewRequest {
    Geometry source{}, output{}, canonical{}, project{};
    std::array<double,2> actionScale{1,1}, sourceScale{1,1}, outputScale{1,1};
    double sourcePAR = 1, outputPAR = 1;
    bool thumbnail = false, progressive = true, transformed = false;
    // The adapter must independently establish native-quality sampling for calibration.
    bool verifiedFullQuality = false;
    static PreviewRequest native(Geometry capture);
};

void requireSetupGeometry(Geometry presented, const PreviewRequest& host);
void requireNativeReference(Geometry declared, const PreviewRequest& host);

class CaptureMapping {
public:
    CaptureMapping(Geometry declared, const PreviewRequest& host, Acquisition acquisition = Acquisition::Other);
    CaptureMapping(int across,int down,Geometry reference,const PreviewRequest&);
    Geometry reference() const { return capture_; }
    std::array<int,2> aspect() const { return aspect_; }
    std::array<double,2> center(int x, int y) const;
    Rectangle capturedCenters() const;
    Rectangle inward(Rectangle native) const;
    std::array<double,4> project(Rectangle reference) const;
private:
    Geometry capture_;
    std::array<int,2> aspect_{};
    Rectangle support_{};
    std::int64_t p_, q_, padX_, padY_;
};
}
