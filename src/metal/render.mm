// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include "render.hpp"
#include "layout.h"
#include "source.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dispatch/dispatch.h>
#include <exception>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace cineprint::metal {
namespace {
using Clock = std::chrono::steady_clock;
static_assert(sizeof(GridCoordinate) == 12 && sizeof(Repair) == 20 && sizeof(FlatGain) == 16 && sizeof(Pixel) == 16);

void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
id<MTLBuffer> buffer(id<MTLDevice> device, Image img, Rectangle w) {
    auto b = img.bounds;
    int64_t width = int64_t(b.right) - b.left, height = int64_t(b.bottom) - b.top;
    require(width > 0 && height > 0 && img.rowBytes >= 16 * width && img.rowBytes % 4 == 0 &&
                w.left >= b.left && w.right <= b.right && w.top >= b.top && w.bottom <= b.bottom &&
                w.right > w.left && w.bottom > w.top,
            "invalid Metal buffer bounds, stride or window");
    id<MTLBuffer> h = (__bridge id<MTLBuffer>)img.handle;
    require(h && h.device == device && h.length >= uint64_t(height - 1) * img.rowBytes + 16 * width,
            "incompatible or truncated Metal buffer");
    return h;
}
id<MTLComputePipelineState> pipeline(id<MTLDevice> d, id<MTLLibrary> lib, NSString* name) {
    NSError* error = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    require(fn != nil, "missing Metal kernel");
    auto p = [d newComputePipelineStateWithFunction:fn error:&error];
    if (!p)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "Metal pipeline failed");
    return p;
}
void wait(id<MTLCommandBuffer> cb) {
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(cb.error.localizedDescription.UTF8String ?: "Metal execution failed");
}
void reconstruction(KernelParams& k, const ReconstructionSettings& s) {
    k.scale = s.scale;
    k.decodeInput = s.decodedSource==managedTechnicalV1;
    k.simpleReconstruction =
        !s.inverse && s.decodedBlack == RGB{} && s.scale >= 0x1p-16f && s.scale <= 0x1p16f;
}
void response(KernelParams& k,RGB base,const std::array<ChannelCurve,3>& curves,const std::optional<RGB>& weights) {
    double sum = weights ? double((*weights)[0]) + (*weights)[1] + (*weights)[2] : 1;
    for (int c = 0; c < 3; ++c) {
        k.base[c] = base[c];
        k.gamma[c] = curves[c].gamma;
        k.normalization[c] = curves[c].scale;
        // Binomial coefficients for K*((1+u)^(1/gamma)-1). Split each
        // binary64 coefficient for the small color-toe interval in MSL.
        if (k.toe && !weights && curves[c].gamma >= .25f && curves[c].gamma <= 8 &&
            curves[c].scale >= 0x1p-16f && curves[c].scale <= 64) {
            double coefficient = curves[c].scale, power = 1. / curves[c].gamma;
            for (int j = 0; j < 10; ++j) {
                coefficient *= (power - j) / (j + 1);
                k.toeUpper[c][j] = float(coefficient);
                k.toeLower[c][j] = float(coefficient - k.toeUpper[c][j]);
            }
        }
        // First binary32 signal satisfying the binary64 threshold.
        double floor = double(base[c]) * curves[c].minimumTransmission;
        k.minimum[c] = float(floor);
        if (k.minimum[c] < floor)
            k.minimum[c] = std::nextafter(k.minimum[c], INFINITY);
        if (weights) {
            k.weight[c] = float((*weights)[c] / sum);
            if ((*weights)[c] != 0 && k.weight[c] < 0x1p-16f)
                k.simpleReconstruction = 0;
        }
    }
}
} // namespace

// The OFX adapter declares instance-safe rendering. Each instance has one
// scratch arena. A retaining command buffer owns all bound resources through
// completion, and each action checks its own writes before returning.
struct Renderer::State {
    id<MTLDevice> device;
    id<MTLComputePipelineState> process, patch;
    id<MTLBuffer> counter, records, gains, axes;
    id<MTLBuffer> intermediate, result;
    std::array<int,8> coordinateShape{};
    std::string identity;
    int gridWidth{}, gridHeight{};
    void prepare(id<MTLCommandQueue> q) {
        require(q != nil, "host did not supply a Metal command queue");
        if (device == q.device && process)
            return;
        auto d = q.device;
        NSError* error = nil;
        MTLCompileOptions* options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) {
            options.mathMode = MTLMathModeSafe;
            options.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
        } else {
            options.fastMathEnabled = NO;
        }
        auto lib = [d newLibraryWithSource:@(shaderSource) options:options error:&error];
        if (!lib)
            throw std::runtime_error(error.localizedDescription.UTF8String
                                         ?: "Metal shader compilation failed");
        auto main = pipeline(d, lib, @"process"), repair = pipeline(d, lib, @"patch");
        auto counts = [d newBufferWithLength:8 options:MTLResourceStorageModeShared];
        auto slots = [d newBufferWithLength:repairCapacity * sizeof(Repair)
                                    options:MTLResourceStorageModeShared];
        require(counts && slots, "cannot allocate Metal validation buffers");
        device = d;
        process = main;
        patch = repair;
        counter = counts;
        records = slots;
        intermediate = nil;
        result = nil;
        gains = nil;
        axes = nil;
        identity.clear();
    }
    void map(const FlatProfile& profile) {
        if (gains && identity == profile.identity)
            return;
        auto grid = profile.flat.gainGrid();
        auto upload = [device newBufferWithBytes:grid.gains.data()
                                          length:grid.gains.size() * sizeof(FlatGain)
                                         options:MTLResourceStorageModeShared];
        require(upload != nil, "cannot allocate Metal gain grid");
        identity = profile.identity;
        gains = upload;
        gridWidth = grid.width;
        gridHeight = grid.height;
    }
    void coordinates(int width, int height, Geometry capture={},const CaptureMapping* mapping=nullptr) {
        require(supportedRaster({0,0,width,height}), "invalid Metal coordinate dimensions");
        const auto aspect=mapping ? mapping->aspect() : std::array<int,2>{};
        const std::array<int,8> shape{width,height,gridWidth,gridHeight,capture.width,capture.height,aspect[0],aspect[1]};
        if (axes && shape==coordinateShape) return;
        auto next=[device newBufferWithLength:(size_t(width)+height)*sizeof(GridCoordinate)
                                      options:MTLResourceStorageModeShared];
        require(next!=nil,"cannot allocate Metal flat coordinates");
        auto data=static_cast<GridCoordinate*>(next.contents);
        const auto axis=[&](GridCoordinate* dest,int size,int grid,int component) {
            for (int i=0;i<size;++i) {
                // Use the reference binary64 coordinate, including its rounding
                // and edge clamp. Split only its fractional part for Metal.
                const double center=mapping ? mapping->center(component==0 ? i : 0,component==1 ? i : 0)[component] : double(i)+0.5;
                const int native=mapping ? (component==0 ? capture.width : capture.height) : size;
                double pos=std::clamp(center*grid/native-0.5,0.0,double(grid-1));
                int cell=int(pos);
                double fraction=pos-cell;
                float hi=float(fraction);
                dest[i]={cell,hi,float(fraction-hi)};
            }
        };
        axis(data,width,gridWidth,0);
        axis(data+width,height,gridHeight,1);
        axes=next;
        coordinateShape=shape;
    }
    id<MTLCommandBuffer> dispatch(id<MTLCommandQueue> q, KernelParams k, id<MTLBuffer> src, id<MTLBuffer> dst,
                                  id<MTLBuffer> repairs = nil) {
        auto cb = [q commandBuffer];
        auto e = [cb computeCommandEncoder];
        require(e != nil, "cannot encode Metal work");
        auto p = repairs ? patch : process;
        cb.label = repairs ? @"Filmkorn reference repairs" : (k.operation == 1 ? @"Filmkorn copy" : @"Filmkorn render");
        [e setComputePipelineState:p];
        if (!repairs)
            [e setBuffer:src offset:0 atIndex:0];
        [e setBuffer:dst offset:0 atIndex:1];
        [e setBytes:&k length:sizeof k atIndex:2];
        if (!repairs) {
            [e setBuffer:(gains ?: counter) offset:0 atIndex:3];
            [e setBuffer:counter offset:0 atIndex:4];
            [e setBuffer:(axes ?: counter) offset:0 atIndex:6];
        }
        [e setBuffer:(repairs ?: records) offset:0 atIndex:5];
        [e dispatchThreads:MTLSizeMake(k.count, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(256, p.maxTotalThreadsPerThreadgroup), 1,
                                              1)];
        [e endEncoding];
        [cb commit];
        return cb;
    }
    bool run(void* queue, Image source, Image output, Rectangle w, KernelParams k, const Reference& reference,
             const Abort& abort, const RejectedSample& rejected = {}) {
        if (abort())
            return false;
        auto started = Clock::now();
        auto q = (__bridge id<MTLCommandQueue>)queue;
        prepare(q);
        const Rectangle full{0, 0, k.width, k.height};
        auto dst = buffer(device, output, k.operation >= 2 ? full : w);
        auto src = buffer(device, source, k.operation >= 2 ? full : w);
        if (k.operation >= 2) {
            auto exact = [&](Rectangle r) {
                return r.left == 0 && r.top == 0 && r.right == k.width && r.bottom == k.height;
            };
            require(exact(source.bounds) && exact(output.bounds),
                    "Metal render requires complete capture buffers");
            buffer(device, output, w);
            require(src != dst, "calibrated Metal render requires distinct Source and Output");
        }
        if (k.operation == 1 && !k.prepared && src == dst) {
            require(source.bounds.left == output.bounds.left && source.bounds.top == output.bounds.top &&
                        source.rowBytes == output.rowBytes,
                    "overlapping Metal preview with incompatible layouts");
            return true;
        }
        k.x1 = w.left;
        k.y1 = w.top;
        k.x2 = w.right;
        k.y2 = w.bottom;
        k.srcX = source.bounds.left;
        k.srcY = source.bounds.top;
        k.srcStride = source.rowBytes / 4;
        k.dstX = output.bounds.left;
        k.dstY = output.bounds.top;
        k.dstStride = output.rowBytes / 4;
        k.traceRejections = bool(rejected);
        if (k.operation < 2) {
            k.width = w.right - w.left;
            k.height = w.bottom - w.top;
        }
        auto total = int64_t(k.width) * k.height;
        require(total > 0 && total <= INT32_MAX, "Metal dispatch size outside supported range");
        k.count = int(total);
        if (k.operation < 2) {
            wait(dispatch(q, k, src, dst));
            return !abort();
        }
        uint64_t exceptions = 0;
        double gpuMs = 0, cpuMs = 0;
        int batch = k.count;
        for (int first = 0; first < total;) {
            if (abort())
                return false;
            k.first = first;
            k.count = std::min(batch, int(total) - first);
            std::memset(counter.contents, 0, 8);
            auto cb = dispatch(q, k, src, dst);
            // The action must know whether to publish a persistent error or
            // enqueue repairs. No host buffers are mapped for this decision.
            wait(cb);
            if (abort()) return false;
            gpuMs += (cb.GPUEndTime - cb.GPUStartTime) * 1000;
            uint32_t counts[2];
            std::memcpy(counts, counter.contents, sizeof counts);
            if (counts[1])
                throw std::domain_error("nonfinite decoded RGB");
            if (counts[0] > repairCapacity) {
                // Repeat from untouched Source in bounded slices. No overflow
                // of the record list is interpreted as a numerical failure.
                // Choose a range from the observed exception density. Local
                // concentrations can force further subdivision, with a final
                // slice of at most repairCapacity guaranteed to fit.
                auto estimated = int(int64_t(k.count) * repairCapacity * 3 / (4LL * counts[0]));
                batch = std::max(int(repairCapacity), std::min(k.count / 2, estimated));
                continue;
            }
            first += k.count;
            exceptions += counts[0];
            if (!counts[0])
                continue;
            auto cpuStart = Clock::now();
            auto rows = static_cast<Repair*>(records.contents);
            const auto fix = [&](unsigned i) {
                Pixel pixel;
                std::memcpy(&pixel, rows[i].rgba, sizeof pixel);
                int x = rows[i].index % k.width, y = k.height - 1 - int(rows[i].index / k.width);
                try {
                    auto value = reference(pixel, x, y);
                    std::memcpy(rows[i].rgba, value.rgb.data(), sizeof(RGB));
                } catch (const std::exception& e) {
                    if (rejected) rejected(pixel, x, y, e.what());
                    throw;
                }
            };
            for (unsigned begin = 0; begin < counts[0]; begin += 1024) {
                if (abort())
                    return false;
                const unsigned n = std::min(1024u, counts[0] - begin);
                // Mixed-sign densities can invoke the 640-bit reference even
                // for photographic input. Bound the work and join each group
                // before releasing CPU snapshots or inspecting its exceptions.
                if (k.mono && n >= 128) {
                    std::array<std::exception_ptr, 8> errors{};
                    auto* failures = errors.data();
                    dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t lane) {
                      try {
                          for (unsigned i = n * lane / 8; i < n * (lane + 1) / 8; ++i)
                              fix(begin + i);
                      } catch (...) {
                          failures[lane] = std::current_exception();
                      }
                    });
                    for (auto& failure : errors)
                        if (failure)
                            std::rethrow_exception(failure);
                } else {
                    for (unsigned i = 0; i < n; ++i)
                        fix(begin + i);
                }
            }
            cpuMs += std::chrono::duration<double, std::milli>(Clock::now() - cpuStart).count();
            k.count = counts[0];
            wait(dispatch(q, k, src, dst, records));
        }
        if (std::getenv("FILMKORN_METAL_TIMING")) {
            double ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            std::fprintf(stderr,
                         "Filmkorn Metal op=%d raster=%dx%d window=%d,%d,%d,%d gpu_ms=%.4f reference_ms=%.4f "
                         "submit_ms=%.4f exceptions=%llu sourceStorage=%lu dstStorage=%lu\n",
                         k.operation, k.width, k.height, w.left, w.top, w.right, w.bottom, gpuMs, cpuMs, ms,
                         (unsigned long long)exceptions, (unsigned long)src.storageMode,
                         (unsigned long)dst.storageMode);
        }
        return !abort();
    }
};

Renderer::Renderer() : state_(std::make_unique<State>()) {}
Renderer::~Renderer() = default;
bool Renderer::copy(void* q, Image src, Image dst, Rectangle w, const Abort& abort) {
    KernelParams k{};
    k.operation = 1;
    return state_->run(q, src, dst, w, k, {}, abort);
}
bool Renderer::referenceView(void* queue, Image src, Image dst, Rectangle window, Geometry raster,
                             PositiveOutput transfer, const Abort& abort) {
    KernelParams k{};
    k.operation=1;
    k.prepared=1;
    k.intermediate=transfer==PositiveOutput::Intermediate;
    k.supportBottom=raster.height;
    return state_->run(queue,src,dst,window,k,{},abort);
}

bool Renderer::warning(void* q, Image dst, Rectangle w, const Abort& abort) {
    if (abort())
        return false;
    auto queue = (__bridge id<MTLCommandQueue>)q;
    require(queue != nil, "missing queue for Metal warning");
    auto output = buffer(queue.device, dst, w);
    const int width = w.right - w.left, height = w.bottom - w.top;
    // Successive rows of the diagonal pattern differ by a one-pixel shift.
    // A single short shared strip paints private Output even when the compute
    // pipeline or calibration could not be created.
    const size_t count = size_t(width) + height - 1;
    auto strip = [queue.device newBufferWithLength:count * sizeof(Pixel)
                                           options:MTLResourceStorageModeShared];
    require(strip != nil, "cannot allocate Metal warning strip");
    const int64_t diagonal = int64_t(w.left) - dst.bounds.left + int64_t(w.top) - dst.bounds.top;
    const int64_t rasterWidth = int64_t(dst.bounds.right) - dst.bounds.left;
    auto pixels = static_cast<Pixel*>(strip.contents);
    for (size_t i = 0; i < count; ++i) {
        float v = ((diagonal + int64_t(i)) * 12 / rasterWidth) % 2 == 0 ? 1.f : 0.f;
        pixels[i] = {{v, 0, v}, 1};
    }
    auto command = [queue commandBuffer];
    command.label = @"Filmkorn diagnostic";
    auto encoder = [command blitCommandEncoder];
    require(encoder != nil, "cannot encode Metal warning");
    for (int dy = 0; dy < height; ++dy) {
        size_t offset = size_t(int64_t(w.top) + dy - dst.bounds.top) * dst.rowBytes +
                        size_t(int64_t(w.left) - dst.bounds.left) * sizeof(Pixel);
        [encoder copyFromBuffer:strip
                   sourceOffset:size_t(dy) * sizeof(Pixel)
                       toBuffer:output
              destinationOffset:offset
                           size:size_t(width) * sizeof(Pixel)];
    }
    [encoder endEncoding];
    [command commit];
    wait(command);
    return !abort();
}
bool Renderer::flat(void* q, Image src, Image dst, Rectangle w, Geometry raster, const FlatProfile& profile,
                    const FlatField& map, FlatMode mode, const Abort& abort, const RejectedSample& rejected) {
    KernelParams k{};
    require(supportedRaster(raster), "invalid Metal flat raster");
    k.operation = 2;
    k.width = raster.width;
    k.height = raster.height;
    reconstruction(k, profile.config.reconstruction);
    state_->prepare((__bridge id<MTLCommandQueue>)q);
    k.mode = mode == FlatMode::FullRGB ? 1 : mode == FlatMode::BrightnessOnly ? 2 : 0;
    if (k.mode) {
        state_->map(profile);
        state_->coordinates(raster.width,raster.height);
        k.gridWidth = state_->gridWidth;
        k.gridHeight = state_->gridHeight;
    }
    return state_->run(
        q, src, dst, w, k,
        [&](Pixel p, int x, int y) {
            auto sample = profile.reconstruction.reconstruct(p, profile.config.reconstruction.decodedSource);
            return map.apply(sample, raster, x, y, mode).pixel();
        },
        abort, rejected);
}
bool Renderer::negative(void* q, Image src, Image dst, Rectangle w, Geometry raster, Rectangle picture,
                        const ReconstructionSettings& settings, RGB base, FilmCurve model,
                        const std::array<ChannelCurve, 3>& curves, const std::optional<RGB>& weights,
                        const Reference& reference, const Abort& abort, const RejectedSample& rejected) {
    KernelParams k{};
    require(supportedRaster(raster), "invalid Metal negative raster");
    k.operation = 3;
    k.width = raster.width;
    k.height = raster.height;
    k.left = picture.left;
    k.right = picture.right;
    k.top = picture.top;
    k.bottom = picture.bottom;
    k.mono = weights.has_value();
    k.toe = model == FilmCurve::CalibratedToe;
    reconstruction(k, settings);
    response(k,base,curves,weights);
    return state_->run(q, src, dst, w, k, reference, abort, rejected);
}
bool Renderer::combined(void* queue, Image src, Image dst, Rectangle window,
                        const PreviewRequest& host, const DecoderPlan& plan, const Abort& abort) {
    const auto s=plan.settings();
    if (!plan.mapping()) return copy(queue,src,dst,window,abort);
    auto q=(__bridge id<MTLCommandQueue>)queue;
    state_->prepare(q);
    const auto& mapping=*plan.mapping();
    const auto raster=host.source,native=mapping.reference();
    const Rectangle full{0,0,raster.width,raster.height};
    const auto support=mapping.capturedCenters();
    const auto picture=s.negative ? plan.picture() : support;
    KernelParams k{};
    k.operation=4;
    k.width=raster.width; k.height=raster.height;
    k.left=picture.left; k.top=picture.top; k.right=picture.right; k.bottom=picture.bottom;
    k.supportLeft=support.left; k.supportTop=support.top;
    k.supportRight=support.right; k.supportBottom=support.bottom;
    k.mode=static_cast<int>(s.flat);
    k.converting=s.negative;
    k.photographic=s.negative && s.policy==InversionPolicy::Photographic;
    reconstruction(k,plan.reconstruction());
    if (k.mode) {
        state_->map(plan.profile());
        state_->coordinates(k.width,k.height,native,&mapping);
        k.gridWidth=state_->gridWidth; k.gridHeight=state_->gridHeight;
    }
    buffer(q.device,src,full);
    buffer(q.device,dst,full);
    buffer(q.device,dst,window);
    const size_t bytes=size_t(k.width)*k.height*sizeof(Pixel);
    require(bytes<=q.device.maxBufferLength,"Decoder raster exceeds the Metal buffer limit");
    if (!state_->result || state_->result.length!=bytes)
        state_->result=[q.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    require(state_->result!=nil,"cannot allocate Decoder result");
    const Image result{(__bridge void*)state_->result,full,k.width*int(sizeof(Pixel))};
    Image operand=result;
    const bool encodeFlat=!s.negative && plan.encodeFlat() && s.output==PositiveOutput::Intermediate;
    const bool finish=s.negative || encodeFlat || s.reversal;
    if (finish) {
        if (!state_->intermediate || state_->intermediate.length!=bytes)
            state_->intermediate=[q.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        require(state_->intermediate!=nil,"cannot allocate Decoder intermediate");
        operand.handle=(__bridge void*)state_->intermediate;
    }
    // Repair the scanner values before inversion. Near the film base, a
    // one-bit rounding difference can move a sample across the toe's zero.
    const auto prepare=[&](Pixel p,int x,int y) { return plan.preparePixel(p,x,y); };
    if (!state_->run(queue,src,operand,finish ? full : window,k,prepare,abort)) return false;
    if (!finish) return copy(queue,result,dst,window,abort);
    k.operation=s.negative ? 3 : 5;
    k.prepared=1;
    k.simpleReconstruction=1;
    k.intermediate=s.output==PositiveOutput::Intermediate;
    if (s.reversal) {
        const auto v=plan.reversalTransform();
        k.reversal=1;
        k.mono=v.mono;
        k.black=v.black;
        k.gain=v.gain;
        for (int c=0;c<3;++c) k.gate[c]=v.gate[c];
    }
    if (s.negative) {
        k.toe=s.model==FilmCurve::CalibratedToe;
        k.mono=s.monochrome.has_value();
        auto curves=s.color;
        if (s.monochrome) curves.fill(*s.monochrome);
        if (k.photographic) for (auto& curve:curves) curve.minimumTransmission=0;
        response(k,plan.baseRGB(),curves,k.mono ? std::optional<RGB>(s.weights) : std::nullopt);
    }
    if (!state_->run(queue,operand,result,window,k,
        [&](Pixel p,int x,int y) { return plan.finishPixel(p,x,y); },abort)) return false;
    return copy(queue,result,dst,window,abort);
}
} // namespace cineprint::metal
