// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include "decoder_transport.hpp"
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <sstream>
#include <iomanip>

namespace filmkorn_test {
// Optional verification build only. Inspect the host's actual source and
// completed output before the next Resolve colour node or display transform.
void checkQuarterAction(void* handle,cineprint::metal::Image source,cineprint::metal::Image output,
                        double time,const cineprint::DecoderState& state,const cineprint::DecoderPlan& plan)
{
    using namespace cineprint;
    const auto& s=state.settings();
    if (!std::getenv("FILMKORN_TEST_QUARTER") || (time!=6 && time!=794) || !s.input || !s.negative || !s.picture) return;
    const int w=source.bounds.right,h=source.bounds.bottom;
    if (w*4!=s.input->capture.width || h*4!=s.input->capture.height) return;
    const auto q=(__bridge id<MTLCommandQueue>)handle;
    const size_t bytes=size_t(w)*h*sizeof(Pixel);
    auto read=[&](metal::Image img) {
        auto src=(__bridge id<MTLBuffer>)img.handle;
        auto dst=[q.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        auto cmd=[q commandBuffer];
        auto blit=[cmd blitCommandEncoder];
        if (!dst || !blit) throw std::runtime_error("Cannot read Quarter verification image");
        for (int y=0;y<h;++y)
            [blit copyFromBuffer:src sourceOffset:size_t(y)*img.rowBytes toBuffer:dst
                destinationOffset:size_t(y)*w*sizeof(Pixel) size:w*sizeof(Pixel)];
        [blit endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        if (cmd.status!=MTLCommandBufferStatusCompleted) throw std::runtime_error("Quarter readback failed");
        return dst;
    };
    auto in=read(source),out=read(output);
    const auto* src=static_cast<const Pixel*>(in.contents);
    const auto* dst=static_cast<const Pixel*>(out.contents);
    const auto p=*s.picture;
    Rectangle edge{(p.left+3)/4,(p.top+3)/4,p.right/4,p.bottom/4};
    double worst=0;
    int samples=0,invalid=0;
    for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
        const bool atEdge=x==edge.left-1 || x==edge.left || x==edge.right-1 || x==edge.right
                       || y==edge.top-1 || y==edge.top || y==edge.bottom-1 || y==edge.bottom;
        if (!atEdge && (x%37 || y%31)) continue;
        const int offset=(h-1-y)*w+x;
        const auto got=dst[offset],want=plan.pixel(src[offset],x,y);
        const bool outside=x<edge.left || x>=edge.right || y<edge.top || y>=edge.bottom;
        invalid+=std::memcmp(&got.alpha,&src[offset].alpha,sizeof(float))!=0;
        for (int c=0;c<3;++c) {
            double e=std::abs(double(got.rgb[c])-want.rgb[c])/(1e-6+1e-5*std::abs(double(want.rgb[c])));
            invalid+=!std::isfinite(e) || e>1 || (outside && got.rgb[c]!=0);
            worst=std::max(worst,e);
        }
        ++samples;
    }
    std::fprintf(stderr,"Decoder Quarter verification time=%.0f raster=%dx%d edges=%d,%d,%d,%d samples=%d errors=%d fraction=%g\n",
                 time,w,h,edge.left,edge.top,edge.right,edge.bottom,samples,invalid,worst);
}

void decoderTransport(void* handle,cineprint::metal::Image image,double time,const char* stage)
{
    if (time!=6 && time!=794 && time!=4631 && time!=4642) return;
    const auto b=image.bounds;
    if (b.left || b.top || b.right<100 || b.bottom<32) return;
    const auto queue=(__bridge id<MTLCommandQueue>)handle;
    const auto src=(__bridge id<MTLBuffer>)image.handle;
    constexpr int n=64;
    const auto row=b.bottom/2;
    if (!src || !queue || src.device!=queue.device || image.rowBytes<b.right*16
        || src.length<size_t(row)*image.rowBytes+size_t(b.right)*16)
        throw std::runtime_error("Invalid transport witness buffer");
    auto result=[queue.device newBufferWithLength:n*16 options:MTLResourceStorageModeShared];
    auto cb=[queue commandBuffer];
    auto enc=[cb blitCommandEncoder];
    if (!result || !enc) throw std::runtime_error("Cannot encode transport readback");
    for (int i=0;i<n;++i) {
        const auto x=(2*i+1)*b.right/(2*n);
        [enc copyFromBuffer:src sourceOffset:size_t(row)*image.rowBytes+x*16 toBuffer:result destinationOffset:i*16 size:16];
    }
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if (cb.status!=MTLCommandBufferStatusCompleted) throw std::runtime_error("Transport witness read failed");
    auto pixels=static_cast<const cineprint::Pixel*>(result.contents);
    std::ostringstream line;
    line<<"Decoder boundary "<<stage<<' '<<int(time)<<' '<<b.right<<' '<<b.bottom<<std::setprecision(10);
    for (int i=0;i<n;++i) for (float v:pixels[i].rgb) line<<' '<<v;
    std::fprintf(stderr,"%s\n",line.str().c_str());

    // The test chart places 48 x 32 patches inside the asymmetric 2K
    // picture lock. Capture physical producer and receiver on the same row.
    const int divisor=b.right==2028 && b.bottom==1520 ? 1 :
                      (b.right==1014 && b.bottom==760 ? 2 : 0);
    if (!divisor || time!=6 || !std::getenv("FILMKORN_TEST_DECODER_SWEEP")) return;
    const auto stride=size_t(b.right)*sizeof(cineprint::Pixel);
    auto rows=[queue.device newBufferWithLength:stride*32 options:MTLResourceStorageModeShared];
    cb=[queue commandBuffer];
    enc=[cb blitCommandEncoder];
    if (!rows || !enc) throw std::runtime_error("Cannot encode chart readback");
    for (int j=0;j<32;++j) {
        const auto y=b.bottom-1-(540+j*14+7)/divisor;
        [enc copyFromBuffer:src sourceOffset:size_t(y)*image.rowBytes toBuffer:rows
          destinationOffset:j*stride size:stride];
    }
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if (cb.status!=MTLCommandBufferStatusCompleted) throw std::runtime_error("Chart read failed");
    const auto samples=static_cast<const cineprint::Pixel*>(rows.contents);
    for (int j=0;j<32;++j) {
        std::ostringstream values;
        values<<"Decoder chart "<<stage<<' '<<b.right<<' '<<j<<std::setprecision(10);
        for (int i=0;i<48;++i) {
            const auto x=(700+i*13+6)/divisor;
            const auto& pixel=samples[j*b.right+x];
            for (float v:pixel.rgb) values<<' '<<v;
            values<<' '<<pixel.alpha;
        }
        std::fprintf(stderr,"%s\n",values.str().c_str());
    }
}
}
