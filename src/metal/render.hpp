// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "decoder.hpp"
#include "../render_observer.hpp"
#include <functional>
#include <memory>

namespace cineprint::metal {

// Opaque handles are host-owned. Coordinates and row strides come from OFX.
struct Image {
    void* handle;
    Rectangle bounds; // OFX order: x1, y1, x2, y2
    int rowBytes;
};

using Abort = std::function<bool()>;
using Reference = std::function<Pixel(Pixel, int, int)>; // x, top-down y

class Renderer {
  public:
    Renderer();
    ~Renderer();
    bool copy(void* queue, Image source, Image output, Rectangle window, const Abort&);
    bool referenceView(void* queue, Image source, Image output, Rectangle window, Geometry raster,
                       PositiveOutput transfer, const Abort&);
    bool warning(void* queue, Image output, Rectangle window, const Abort&);
    bool combined(void* queue, Image source, Image output, Rectangle window,
                  const PreviewRequest&, const DecoderPlan&, const Abort&);
    bool flat(void* queue, Image source, Image output, Rectangle window, Geometry raster, const FlatProfile&,
              const FlatField&, FlatMode, const Abort&, const RejectedSample& = {});
    bool negative(void* queue, Image source, Image output, Rectangle window, Geometry raster,
                  Rectangle picture, const ReconstructionSettings&, RGB base, FilmCurve,
                  const std::array<ChannelCurve, 3>& curves, const std::optional<RGB>& weights,
                  const Reference&, const Abort&, const RejectedSample& = {});

  private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace cineprint::metal
