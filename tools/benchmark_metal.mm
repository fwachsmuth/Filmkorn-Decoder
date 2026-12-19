// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// Run directly on an Apple Silicon workstation. Each measurement includes the
// complete CPU renderer or Metal backend including sparse repairs and completion.
#import <Metal/Metal.h>
#include "render.hpp"
#include "flat_render.hpp"
#include "negative_render.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
using namespace cineprint;
namespace {
using Clock = std::chrono::steady_clock;
struct Frame {
    id<MTLBuffer> data;
    Geometry raster;
    Frame(id<MTLDevice> d, Geometry g)
        : data([d newBufferWithLength:size_t(g.width) * g.height * sizeof(Pixel)
                              options:MTLResourceStorageModeShared]),
          raster(g) {
        if (!data)
            throw std::runtime_error("benchmark frame allocation failed");
    }
    Buffer cpu() const {
        return {data.contents, {0, 0, raster.width, raster.height}, raster.width * 16};
    }
    metal::Image gpu() const {
        return {(__bridge void*)data, {0, 0, raster.width, raster.height}, raster.width * 16};
    }
};
void run(id<MTLDevice> device, Geometry raster, const FlatProfile& profile) {
    auto q = [device newCommandQueue];
    void* queue = (__bridge void*)q;
    Frame src(device, raster), mid(device, raster), dst(device, raster);
    auto pixels = static_cast<Pixel*>(src.data.contents);
    for (int y = 0; y < raster.height; ++y)
        for (int x = 0; x < raster.width; ++x) {
            float v = 0.07f + float((x * 31 + y * 7) % 1024) / 4096;
            pixels[size_t(y) * raster.width + x] = {{v, .8f * v, 1.3f * v}, 1};
        }
    const auto flat = mapForRenderRaster(profile, raster);
    const Rectangle full{0, 0, raster.width, raster.height};
    const auto native = scannerInput(ScannerInputPreset::Native, "benchmark");
    const auto recon = ScannerSignalReconstruction(native);
    const FilmBaseState base{raster, {.18f, .19f, .17f}, filmBaseInputKey(native), {}, 0};
    const auto keep = [] { return false; };
    for (bool cpu : {false, true})
        for (int pass : {0, 1, 2})
            for (int mode : {0, 1, 2, 3}) {
                if (pass == 0 && mode != 0)
                    continue;
                NegativeResponse response;
                response.model = (mode & 1) ? FilmCurve::CalibratedToe : FilmCurve::StraightLine;
                ChannelCurve curve{.6f, .125f, 0};
                response.color.fill(curve);
                if (mode >= 2) {
                    response.monochrome = curve;
                    response.weights = {.25f, .5f, .25f};
                }
                auto inverse = prepareNegative(base, native, response);
                metal::Renderer flatGPU, negativeGPU;
                std::vector<double> samples;
                double cold{};
                const int repeats = cpu ? 3 : 12;
                for (int i = 0; i <= repeats; ++i) {
                    @autoreleasepool {
                        auto start = Clock::now();
                        if (pass != 1) {
                            if (cpu)
                                renderFlat(profile, flat, raster, FlatMode::FullRGB, src.cpu(), mid.cpu(),
                                           src.cpu().bounds, keep);
                            else
                                flatGPU.flat(queue, src.gpu(), mid.gpu(), full, raster, profile, flat,
                                             FlatMode::FullRGB, keep);
                        }
                        if (pass != 0) {
                            auto& input = pass == 2 ? mid : src;
                            if (cpu)
                                renderNegative(input.cpu(), dst.cpu(), dst.cpu().bounds, base, full, native,
                                               response, raster, keep);
                            else
                                negativeGPU.negative(
                                    queue, input.gpu(), dst.gpu(), full, raster, full, native, base.rgb,
                                    response.model, response.color,
                                    response.monochrome ? std::optional<RGB>(response.weights) : std::nullopt,
                                    [&](Pixel p, int, int) {
                                        return inverse.invert(recon.reconstruct(p, native.decodedSource));
                                    },
                                    keep);
                        }
                        if (!cpu) {
                            auto fence = [q commandBuffer];
                            [fence commit];
                            [fence waitUntilCompleted];
                            if (fence.status != MTLCommandBufferStatusCompleted)
                                throw std::runtime_error("benchmark fence failed");
                        }
                        double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                        if (i)
                            samples.push_back(ms);
                        else
                            cold = ms;
                    }
                }
                std::sort(samples.begin(), samples.end());
                std::printf("%d,%s,%d,%d,%.3f,%.3f\n", raster.width, cpu ? "CPU" : "Metal", pass, mode, cold,
                            (samples[(samples.size() - 1) / 2] + samples[samples.size() / 2]) / 2);
                std::fflush(stdout);
            }
}
} // namespace
int main(int argc, char** argv) {
    @autoreleasepool {
        try {
            if (argc != 2)
                throw std::runtime_error("supply a verified native 4K flat profile (.cpf)");
            auto p = loadFlatProfile(argv[1]);
            auto d = MTLCreateSystemDefaultDevice();
            if (!d || p.config.geometry.width != 4056 || p.config.geometry.height != 3040)
                throw std::runtime_error("requires a Metal device and native Filmkorn 4K profile");
            std::puts("width,backend,effect_0flat_1negative_2chain,model_0straight_1toe_2mono_3monotoe,cold_"
                      "ms,median_ms");
            for (Geometry g : {Geometry{0, 0, 2028, 1520}, Geometry{0, 0, 4056, 3040}})
                run(d, g, p);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
    }
    return 0;
}
