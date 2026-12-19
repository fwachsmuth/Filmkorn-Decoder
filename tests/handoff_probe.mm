// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include "handoff_probe.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace filmkorn_test {
void handoffProbe(void* handle, cineprint::metal::Image image, double time, const char* stage,
                  const cineprint::ReconstructionSettings* reconstruction) {
    constexpr int width = 4056, height = 3040, x = 3444, y = 455;
    if (time != 794 || image.bounds.left != 0 || image.bounds.top != 0 ||
        image.bounds.right != width || image.bounds.bottom != height) return;
    static std::atomic<unsigned> samples{0};
    if (samples.load() >= 128 || samples.fetch_add(1) >= 128) return;
    auto queue = (__bridge id<MTLCommandQueue>)handle;
    auto buffer = (__bridge id<MTLBuffer>)image.handle;
    auto offset = size_t(height-1-y)*image.rowBytes + x*sizeof(cineprint::Pixel);
    if (!queue || !buffer || buffer.device != queue.device || image.rowBytes < width*16 ||
        buffer.length < offset + sizeof(cineprint::Pixel))
        throw std::runtime_error("invalid handoff probe image");
    auto result = [queue.device newBufferWithLength:sizeof(cineprint::Pixel)
                                           options:MTLResourceStorageModeShared];
    auto cb = [queue commandBuffer];
    auto encoder = [cb blitCommandEncoder];
    if (!result || !encoder) throw std::runtime_error("cannot encode handoff probe");
    [encoder copyFromBuffer:buffer sourceOffset:offset toBuffer:result destinationOffset:0 size:sizeof(cineprint::Pixel)];
    [encoder endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) throw std::runtime_error("handoff probe read failed");
    cineprint::Pixel pixel;
    std::memcpy(&pixel,result.contents,sizeof pixel);
    auto print = [&](const char* label, cineprint::Pixel v) {
        std::fprintf(stderr,"Filmkorn handoff time=794 x=3444 y=455 stage=%s rgba=%a,%a,%a,%a\n",
                     label,v.rgb[0],v.rgb[1],v.rgb[2],v.alpha);
    };
    print(stage,pixel);
    if (reconstruction) {
        cineprint::ScannerSignalReconstruction recon(*reconstruction);
        print("reconstructed-flat-input",recon.reconstruct(pixel,reconstruction->decodedSource).pixel());
    }
}
}
