// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "renderer.hpp"
#include "curves.hpp"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <cstdarg>

namespace cineprint::windows_gpu {
namespace {
// Resolve on Windows can discard standard error. An explicit development
// trace records only raster sizes, dispatches, repair counts and timings.
void traceAction(const char* format,...) {
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    FILE* out=stderr;
#ifdef _WIN32
    const auto path=_wgetenv(L"FILMKORN_GPU_TRACE_FILE");
    if (path && *path) out=_wfopen(path,L"ab");
#endif
    if (!out) return;
    va_list args;
    va_start(args,format);
    std::vfprintf(out,format,args);
    va_end(args);
    if (out!=stderr) std::fclose(out);
}

static_assert(sizeof(FlatGain)==16 && sizeof(Pixel)==16 && sizeof(FilmRepair)==20);
Region region(Buffer b,OfxRectI w) {
    auto dx=int64_t(w.x2)-w.x1,dy=int64_t(w.y2)-w.y1;
    if (dx<=0 || dy<=0 || dx>INT32_MAX/16 || dx*dy>INT32_MAX || b.rowBytes<=0 || !b.covers(w))
        throw std::invalid_argument("Invalid GPU image bounds, pitch or window");
    return {b.data,size_t(b.rowBytes),size_t(int64_t(w.x1)-b.bounds.x1)*16,
            size_t(int64_t(w.y1)-b.bounds.y1),size_t(dx)*16,size_t(dy)};
}
struct HostPixels {
    std::vector<Pixel> data;
    Buffer buffer;
    HostPixels(Region r,OfxRectI w) : data(r.widthBytes/16*r.height),
        buffer{data.data(),w,int(r.widthBytes)} {}
};

struct Validation {
    const DecoderPlan& plan;
    const Renderer::Cancel& cancel;
    int width,height;
    unsigned repairs=0;
    static bool check(void* user,FilmStatus& status) {
        auto& self=*static_cast<Validation*>(user);
        self.repairs=status.count;
        // The kernel counts every miss even when the repair list fills up.
        // If any are missing, retry the frame on the CPU.
        if (status.count>FILM_REPAIRS || self.cancel()) return false;
        for (unsigned i=0;i<status.count;++i) {
            if (i%32==0 && self.cancel()) return false;
            auto& record=status.data[i];
            if (record.index>=unsigned(self.width*self.height)) return false;
            Pixel p;
            std::memcpy(&p,record.rgba,sizeof p);
            // Repair indices count from the OFX bottom row. The CPU plan starts at the top.
            p=self.plan.pixel(p,record.index%self.width,self.height-1-record.index/self.width);
            std::memcpy(record.rgba,&p,sizeof p);
        }
        return true;
    }
};

struct Frame {
    FilmParams k{};
    const FlatGainGrid* gains=nullptr;
    std::string_view profile;
    std::vector<double> axes;
    Frame(const DecoderPlan& plan,const PreviewRequest& host,GainCache<FlatGainGrid>& cache) {
        const auto& s=plan.settings();
        const auto& mapping=*plan.mapping();
        const auto native=mapping.reference();
        const auto support=mapping.capturedCenters();
        const auto picture=s.negative ? plan.picture() : support;
        k.width=host.source.width;
        k.height=host.source.height;
        k.left=picture.left; k.top=picture.top; k.right=picture.right; k.bottom=picture.bottom;
        k.x0=support.left; k.y0=support.top; k.x1=support.right; k.y1=support.bottom;
        const auto& r=plan.reconstruction();
        k.scale=r.scale;
        k.decode=r.decodedSource==managedTechnicalV1;
        k.matrix=r.inverse.has_value();
        k.mode=int(s.flat);
        k.negative=s.negative;
        k.reversal=s.reversal;
        k.encode=(s.negative || s.reversal || plan.encodeFlat()) && s.output==PositiveOutput::Intermediate;
        k.photographic=s.negative && s.policy==InversionPolicy::Photographic;
        k.floorStep=1.f/3839.f;
        for (int c=0;c<3;++c) {
            k.offset[c]=r.decodedBlack[c];
            for (int i=0;i<3;++i)
                k.coefficient[c*3+i]=r.inverse ? (*r.inverse)[c][i] : float(c==i);
        }
        if (s.negative) {
            auto base=plan.baseRGB();
            k.mono=s.monochrome.has_value();
            k.toe=s.model==FilmCurve::CalibratedToe;
            for (int c=0;c<3;++c) {
                auto curve=s.monochrome.value_or(s.color[c]);
                k.base[c]=base[c]; k.gammaValue[c]=curve.gamma;
                k.normalization[c]=curve.scale; k.minimum[c]=curve.minimumTransmission;
                k.weight[c]=s.weights[c];
            }
        }
        if (s.reversal) {
            auto v=plan.reversalTransform();
            k.mono=v.mono; k.black=v.black; k.gain=v.gain;
            std::copy(v.gate.begin(),v.gate.end(),k.gate);
        }
        if (k.mode) {
            const auto& flat=plan.profile();
            profile=flat.identity;
            const auto& grid=cache.get(profile,k.mode,[&] {
                return std::make_unique<FlatGainGrid>(flat.flat.gainGrid());
            });
            gains=&grid;
            k.gridWidth=grid.width; k.gridHeight=grid.height;
            // The profile can survive a resize. Its sampling coordinates cannot.
            axes.reserve(k.width+k.height);
            for (int x=0;x<k.width;++x)
                axes.push_back(std::clamp(mapping.center(x,0)[0]*grid.width/native.width-.5,0.,double(grid.width-1)));
            for (int y=0;y<k.height;++y)
                axes.push_back(std::clamp(mapping.center(0,y)[1]*grid.height/native.height-.5,0.,double(grid.height-1)));
        }
        prepareCurves(k,axes);
    }
};
}

void Renderer::bind(bool cuda,void* queue) {
    backend_=nullptr;
    if (cuda && !cuda_) cuda_.reset(cudaBackend(queue));
    if (!cuda && !cl_) cl_.reset(openclBackend(queue));
    auto backend=cuda ? cuda_.get() : cl_.get();
    backend->bind(queue);
    backend_=backend;
}

bool Renderer::copy(Buffer src,Buffer dst,OfxRectI w,const Cancel& cancel) {
    if (cancel()) return false;
    const auto s=region(src,w),d=region(dst,w);
    try {
        backend_->copy(s,d);
    } catch (const std::exception&) {
        if (cancel()) return false;
        HostPixels pixels(s,w);
        backend_->read(s,pixels.data.data());
        if (cancel()) return false;
        backend_->write(d,pixels.data.data());
    }
    return true;
}

bool Renderer::staged(Buffer src,Buffer dst,OfxRectI full,OfxRectI w,const Cpu& cpu,const Cancel& cancel) {
    if (cancel()) return false;
    auto s=region(src,full),d=region(dst,w);
    HostPixels in(s,full),out(d,w);
    backend_->read(s,in.data.data());
    if (!cpu(in.buffer,out.buffer) || cancel()) return false;
    backend_->write(d,out.data.data());
    return true;
}

bool Renderer::combined(Buffer src,Buffer dst,OfxRectI w,const PreviewRequest& host,
                        const DecoderPlan& plan,const Cpu& cpu,const Cancel& cancel) {
    if (cancel()) return false;
    const OfxRectI full{0,0,host.source.width,host.source.height};
    auto s=region(src,full),d=region(dst,w);
    if (w.x1<0 || w.y1<0 || w.x2>full.x2 || w.y2>full.y2)
        throw std::invalid_argument("Render window outside the capture");
    if (!plan.mapping()) return copy(src,dst,w,cancel);
    static const bool trace=std::getenv("FILMKORN_GPU_TRACE")!=nullptr;
    using Clock=std::chrono::steady_clock;
    const auto start=trace ? Clock::now() : Clock::time_point{};
    if (s.pitch%4==0 && src.data!=dst.data) {
        try {
            Frame f(plan,host,gains_);
            f.k.pitch=int(s.pitch/4); f.k.windowX=w.x1; f.k.windowY=w.y1;
            Validation v{plan,cancel,full.x2,full.y2};
            Work work{f.k,f.gains ? f.gains->gains.data() : nullptr,
                      f.gains ? f.gains->gains.size()*sizeof(FlatGain) : 0,
                      f.axes.empty() ? nullptr : f.axes.data(),f.axes.size()*sizeof(double),
                      &v,Validation::check,f.profile};
            if (backend_->process(work,s,d)) {
                if (trace) traceAction("%s %dx%d repairs=%u ms=%.3f end=%.3f\n",backend_==cuda_.get() ? "CUDA" : "OpenCL",
                                        full.x2,full.y2,v.repairs,
                                        std::chrono::duration<double,std::milli>(Clock::now()-start).count(),
                                        std::chrono::duration<double>(Clock::now().time_since_epoch()).count());
                return true;
            }
        } catch (const std::exception& e) {
            if (trace) std::fprintf(stderr,"GPU retry %s\n",e.what());
        }
    }
    if (trace) traceAction("CPU retry %dx%d\n",full.x2,full.y2);
    return staged(src,dst,full,w,cpu,cancel);
}

bool Renderer::warning(Buffer dst,OfxRectI w,const Cancel& cancel) {
    if (!backend_ || cancel()) return false;
    auto d=region(dst,w);
    HostPixels out(d,w);
    for (int y=w.y1;y<w.y2;++y) {
        if (cancel()) return false;
        for (int x=w.x1;x<w.x2;++x) {
            const auto diagonal=int64_t(x)-dst.bounds.x1+int64_t(y)-dst.bounds.y1;
            const auto width=int64_t(dst.bounds.x2)-dst.bounds.x1;
            float m=(diagonal*12/width)%2==0 ? 1.f : 0.f;
            Pixel p{{m,0,m},1};
            std::memcpy(out.buffer.address(x,y),&p,sizeof p);
        }
    }
    backend_->write(d,out.data.data());
    return true;
}
}
