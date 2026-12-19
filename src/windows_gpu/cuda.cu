// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "backend.hpp"
#include <cuda_runtime.h>
#include <cuda.h>
#include <stdexcept>
#include <memory>
#include <mutex>
#include <map>

namespace cineprint::windows_gpu {
namespace {
#define GLOBAL
#define FN __device__ inline
#define NEXT_FLOAT nextafterf
#define KERNEL __global__
#define THREAD_INDEX (blockIdx.x*blockDim.x+threadIdx.x)
#define TO_FLOAT __uint_as_float
#define TO_UINT __float_as_uint
#define RESERVE(p) atomicAdd(p,1u)
#include "process.inc"
#include "kernel.inc"

void check(cudaError_t code)
{
    if (code!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(code));
}

// Retain roughly one 4K scratch allocation per device while the plug-in
// is in use. Each action still owns a separate stream-ordered allocation.
// Leave the host's default memory pool and release threshold untouched.
struct PrivatePool {
    cudaMemPool_t handle=nullptr;
    explicit PrivatePool(int device) {
        cudaMemPoolProps props{};
        props.allocType=cudaMemAllocationTypePinned;
        props.location.type=cudaMemLocationTypeDevice;
        props.location.id=device;
        check(cudaMemPoolCreate(&handle,&props));
        unsigned long long bytes=224ull<<20;
        auto code=cudaMemPoolSetAttribute(handle,cudaMemPoolAttrReleaseThreshold,&bytes);
        if (code!=cudaSuccess) {
            cudaMemPoolDestroy(handle);
            check(code);
        }
    }
    ~PrivatePool() { cudaMemPoolDestroy(handle); }
};

std::shared_ptr<PrivatePool> acquirePool(int device) {
    static std::mutex lock;
    static std::map<int,std::weak_ptr<PrivatePool>> pools;
    std::lock_guard<std::mutex> guard(lock);
    auto& entry=pools[device];
    auto pool=entry.lock();
    if (!pool) entry=pool=std::make_shared<PrivatePool>(device);
    return pool;
}

struct Scratch {
    cudaStream_t stream;
    void* memory=nullptr;
    bool pool;
    Scratch(cudaStream_t s, size_t n, cudaMemPool_t handle) : stream(s), pool(handle!=nullptr) {
        check(pool ? cudaMallocFromPoolAsync(&memory,n,handle,s) : cudaMalloc(&memory,n));
    }
    ~Scratch() {
        if (pool) cudaFreeAsync(memory,stream);
        else cudaFree(memory);
        cudaStreamSynchronize(stream);
    }
};

// Resolve can supply a different context on the same device. Look up
// driver functions through cudart to keep CPU-only installations loadable.
template<class T> T driverFunction(const char* name) {
    void* fn=nullptr;
    check(cudaGetDriverEntryPoint(name,&fn,cudaEnableDefault));
    if (!fn) throw std::runtime_error("CUDA driver function unavailable");
    return reinterpret_cast<T>(fn);
}

struct DeviceGains {
    const decltype(&cuPointerGetAttribute) attribute=
        driverFunction<decltype(&cuPointerGetAttribute)>("cuPointerGetAttribute");
    float* data=nullptr;
    unsigned long long allocation=0;
    bool bufferId(unsigned long long& id) const {
        return attribute(&id,CU_POINTER_ATTRIBUTE_BUFFER_ID,reinterpret_cast<CUdeviceptr>(data))==CUDA_SUCCESS;
    }
    explicit DeviceGains(size_t bytes) {
        check(cudaMalloc(&data,bytes));
        if (!bufferId(allocation)) {
            cudaFree(data);
            throw std::runtime_error("Cannot identify the CUDA gain buffer");
        }
    }
    ~DeviceGains() {
        if (ownsCudaAllocation(allocation,[this](auto& id) { return bufferId(id); }))
            cudaFree(data);
    }
};

struct Cuda final : Backend {
    cudaStream_t stream;
    int device=-1;
    std::shared_ptr<PrivatePool> storage;
    GainCache<DeviceGains> gains;
    unsigned long long contextId=0;
    const float* gainMap(const Work& w) {
        static const auto current=driverFunction<decltype(&cuCtxGetCurrent)>("cuCtxGetCurrent");
        static const auto identify=driverFunction<decltype(&cuCtxGetId)>("cuCtxGetId");
        CUcontext context=nullptr;
        unsigned long long id;
        if (current(&context)!=CUDA_SUCCESS || !context || identify(context,&id)!=CUDA_SUCCESS)
            throw std::runtime_error("Cannot identify the current CUDA context");
        if (id!=contextId) gains.reset();
        contextId=id;
        return gains.get(w.profile,w.params.mode,[&] {
            auto next=std::make_unique<DeviceGains>(w.gridBytes);
            check(cudaMemcpyAsync(next->data,w.grid,w.gridBytes,cudaMemcpyHostToDevice,stream));
            check(cudaStreamSynchronize(stream));
            return next;
        }).data;
    }
    explicit Cuda(void* q) { bind(q); }
    void bind(void* q) override {
        stream=static_cast<cudaStream_t>(q);
        int current;
        check(cudaGetDevice(&current));
        if (current!=device) {
            storage.reset();
            gains.reset();
        }
        device=current;
    }
    void* start(Region r) {
        cudaPointerAttributes a{};
        check(cudaPointerGetAttributes(&a,r.memory));
        if (a.type!=cudaMemoryTypeDevice || a.device!=device)
            throw std::runtime_error("Expected device memory on the current CUDA device");
        return static_cast<char*>(r.memory)+r.y*r.pitch+r.xBytes;
    }
    void transfer(void* dst,size_t dp,const void* src,size_t sp,Region r,cudaMemcpyKind kind) {
        check(cudaMemcpy2DAsync(dst,dp,src,sp,r.widthBytes,r.height,kind,stream));
        check(cudaStreamSynchronize(stream));
    }
    void read(Region r,void* p) override {
        transfer(p,r.widthBytes,start(r),r.pitch,r,cudaMemcpyDeviceToHost);
    }
    void write(Region r,const void* p) override {
        transfer(start(r),r.pitch,p,r.widthBytes,r,cudaMemcpyHostToDevice);
    }
    void copy(Region s,Region d) override {
        void* a=start(s);
        void* b=start(d);
        if (a!=b || s.pitch!=d.pitch) transfer(b,d.pitch,a,s.pitch,d,cudaMemcpyDeviceToDevice);
    }
    bool process(const Work& w,Region src,Region dst) override {
        const auto k=w.params;
        const auto source=static_cast<const unsigned*>(start(src));
        auto target=start(dst);
        if (reinterpret_cast<size_t>(source)%4) return false;
        int pool=0;
        check(cudaDeviceGetAttribute(&pool,cudaDevAttrMemoryPoolsSupported,device));
        const size_t bytes=size_t(k.width)*k.height*16;
        FilmStatus host{};
        if (pool && !storage) storage=acquirePool(device);
        const auto grid=w.gridBytes ? gainMap(w) : nullptr;
        Scratch scratch(stream,bytes+w.axisBytes+sizeof(host),storage ? storage->handle : nullptr);
        auto result=static_cast<unsigned*>(scratch.memory);
        auto axes=reinterpret_cast<double*>(result+bytes/4);
        auto status=reinterpret_cast<FilmStatus*>(axes+w.axisBytes/8);
        if (w.axisBytes)
            check(cudaMemcpyAsync(axes,w.axes,w.axisBytes,cudaMemcpyHostToDevice,stream));
        check(cudaMemsetAsync(status,0,sizeof(host),stream));
        decodeFilm<<<(k.width*k.height+255)/256,256,0,stream>>>(k,source,result,grid,axes,status);
        check(cudaGetLastError());
        check(cudaMemcpyAsync(&host,status,sizeof(host),cudaMemcpyDeviceToHost,stream));
        check(cudaStreamSynchronize(stream));
        if (!w.validate(w.user,host)) return false;
        if (host.count) {
            check(cudaMemcpyAsync(status,&host,sizeof(host),cudaMemcpyHostToDevice,stream));
            patchFilm<<<(host.count+127)/128,128,0,stream>>>(result,status);
            check(cudaGetLastError());
        }
        const size_t pitch=size_t(k.width)*16;
        transfer(target,dst.pitch,result+(k.windowY*pitch+k.windowX*16)/4,pitch,dst,cudaMemcpyDeviceToDevice);
        return true;
    }
};
}
Backend* cudaBackend(void* stream) { return new Cuda(stream); }
}
