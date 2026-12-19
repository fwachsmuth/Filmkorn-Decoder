// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "backend.hpp"
#include <windows.h>
#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>
#include <stdexcept>
#include <string>
#include "opencl_source.hpp"

namespace cineprint::windows_gpu {
namespace {
// A CPU installation need not have an OpenCL loader.
struct Api {
    // Keep the ICD loaded for the process lifetime, including OFX teardown.
    HMODULE library=LoadLibraryExW(L"OpenCL.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    template<class T> T lookup(const char* name) {
        auto fn=library ? GetProcAddress(library,name) : nullptr;
        if (!fn) throw std::runtime_error("OpenCL runtime unavailable");
        return reinterpret_cast<T>(fn);
    }
#define ENTRY(f) decltype(&::f) f=lookup<decltype(&::f)>(#f)
    ENTRY(clGetCommandQueueInfo);
    ENTRY(clGetDeviceInfo);
    ENTRY(clGetMemObjectInfo);
    ENTRY(clCreateBuffer);
    ENTRY(clReleaseMemObject);
    ENTRY(clCreateProgramWithSource);
    ENTRY(clBuildProgram);
    ENTRY(clGetProgramBuildInfo);
    ENTRY(clCreateKernel);
    ENTRY(clReleaseProgram);
    ENTRY(clReleaseKernel);
    ENTRY(clSetKernelArg);
    ENTRY(clEnqueueNDRangeKernel);
    ENTRY(clEnqueueReadBuffer);
    ENTRY(clEnqueueWriteBuffer);
    ENTRY(clEnqueueReadBufferRect);
    ENTRY(clEnqueueWriteBufferRect);
    ENTRY(clEnqueueCopyBufferRect);
    ENTRY(clFinish);
    ENTRY(clGetEventInfo);
    ENTRY(clReleaseEvent);
#undef ENTRY
};
const Api& api() { static const Api a; return a; }
void check(cl_int code) {
    if (code!=CL_SUCCESS) throw std::runtime_error("OpenCL error "+std::to_string(code));
}
struct Command {
    cl_event event=nullptr;
    Command()=default;
    Command(const Command&)=delete;
    Command& operator=(const Command&)=delete;
    ~Command() { if (event) api().clReleaseEvent(event); }
    void finish(cl_command_queue queue) const {
        // A queue can finish even when an individual command failed.
        check(api().clFinish(queue));
        if (!event) throw std::runtime_error("Missing OpenCL completion event");
        cl_int status;
        check(api().clGetEventInfo(event,CL_EVENT_COMMAND_EXECUTION_STATUS,sizeof status,&status,nullptr));
        if (status!=CL_COMPLETE)
            throw std::runtime_error("OpenCL command did not complete successfully ("+std::to_string(status)+")");
    }
};
struct Memory {
    cl_mem object;
    Memory(cl_context ctx,size_t size,const void* pointer=nullptr) {
        cl_int code;
        object=api().clCreateBuffer(ctx,pointer ? CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR : CL_MEM_READ_WRITE,
                                    size,const_cast<void*>(pointer),&code);
        check(code);
    }
    ~Memory() { api().clReleaseMemObject(object); }
};

struct OpenCL final : Backend {
    const Api& cl=api();
    cl_command_queue q=nullptr;
    cl_context context=nullptr;
    cl_device_id device=nullptr;
    cl_kernel processKernel=nullptr, patchKernel=nullptr;
    GainCache<Memory> gains;
    bool capable=false;
    void reset() {
        gains.reset();
        if (processKernel) cl.clReleaseKernel(processKernel);
        if (patchKernel) cl.clReleaseKernel(patchKernel);
        processKernel=patchKernel=nullptr;
    }
    ~OpenCL() override { reset(); }
    void bind(void* queue) override {
        if (!queue) throw std::runtime_error("Missing OpenCL queue");
        q=static_cast<cl_command_queue>(queue);
        cl_context ctx;
        cl_device_id dev;
        cl_command_queue_properties props;
        check(cl.clGetCommandQueueInfo(q,CL_QUEUE_CONTEXT,sizeof ctx,&ctx,nullptr));
        check(cl.clGetCommandQueueInfo(q,CL_QUEUE_DEVICE,sizeof dev,&dev,nullptr));
        check(cl.clGetCommandQueueInfo(q,CL_QUEUE_PROPERTIES,sizeof props,&props,nullptr));
        if (props&CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE)
            throw std::runtime_error("Expected an ordered OpenCL queue");
        if (ctx==context && dev==device) return;
        reset();
        cl_device_fp_config fp=0,dp=0;
        check(cl.clGetDeviceInfo(dev,CL_DEVICE_SINGLE_FP_CONFIG,sizeof fp,&fp,nullptr));
        const auto required=CL_FP_DENORM|CL_FP_ROUND_TO_NEAREST|CL_FP_INF_NAN;
        capable=cl.clGetDeviceInfo(dev,CL_DEVICE_DOUBLE_FP_CONFIG,sizeof dp,&dp,nullptr)==CL_SUCCESS &&
                (dp&fp&required)==required;
        context=ctx;
        device=dev;
    }
    void compile() {
        if (processKernel && patchKernel) return;
        reset();
        const char* text=programSource;
        cl_int code;
        auto program=cl.clCreateProgramWithSource(context,1,&text,nullptr,&code);
        check(code);
        code=cl.clBuildProgram(program,1,&device,"-cl-std=CL1.2",nullptr,nullptr);
        if (code==CL_SUCCESS) processKernel=cl.clCreateKernel(program,"decodeFilm",&code);
        if (code==CL_SUCCESS) patchKernel=cl.clCreateKernel(program,"patchFilm",&code);
        if (code!=CL_SUCCESS) {
            char log[4096]{};
            cl.clGetProgramBuildInfo(program,device,CL_PROGRAM_BUILD_LOG,sizeof(log)-1,log,nullptr);
            cl.clReleaseProgram(program);
            throw std::runtime_error(std::string("OpenCL compilation failed. ")+log);
        }
        cl.clReleaseProgram(program);
    }
    cl_mem buffer(Region r) {
        auto mem=static_cast<cl_mem>(r.memory);
        size_t bytes;
        cl_context ctx;
        check(cl.clGetMemObjectInfo(mem,CL_MEM_CONTEXT,sizeof ctx,&ctx,nullptr));
        check(cl.clGetMemObjectInfo(mem,CL_MEM_SIZE,sizeof bytes,&bytes,nullptr));
        if (ctx!=context || (r.y+r.height-1)*r.pitch+r.xBytes+r.widthBytes>bytes)
            throw std::runtime_error("Invalid OpenCL image bounds or context");
        return mem;
    }
    void read(Region r,void* p) override {
        const size_t a[]={r.xBytes,r.y,0},b[]={0,0,0},size[]={r.widthBytes,r.height,1};
        check(cl.clEnqueueReadBufferRect(q,buffer(r),CL_TRUE,a,b,size,r.pitch,0,0,0,p,0,nullptr,nullptr));
    }
    void write(Region r,const void* p) override {
        const size_t a[]={r.xBytes,r.y,0},b[]={0,0,0},size[]={r.widthBytes,r.height,1};
        check(cl.clEnqueueWriteBufferRect(q,buffer(r),CL_TRUE,a,b,size,r.pitch,0,0,0,p,0,nullptr,nullptr));
    }
    void copy(Region s,Region d) override {
        const size_t a[]={s.xBytes,s.y,0},b[]={d.xBytes,d.y,0},size[]={d.widthBytes,d.height,1};
        if (s.memory==d.memory && s.xBytes==d.xBytes && s.y==d.y && s.pitch==d.pitch) {
            check(cl.clFinish(q));
            return;
        }
        Command command;
        check(cl.clEnqueueCopyBufferRect(q,buffer(s),buffer(d),a,b,size,s.pitch,0,d.pitch,0,0,nullptr,&command.event));
        command.finish(q);
    }
    void launch(cl_kernel kernel, size_t count) {
        Command command;
        check(cl.clEnqueueNDRangeKernel(q,kernel,1,nullptr,&count,nullptr,0,nullptr,&command.event));
        command.finish(q);
    }
    bool process(const Work& w,Region src,Region dst) override {
        if (!capable || src.xBytes || src.y) return false;
        compile();
        auto k=w.params;
        auto input=buffer(src);
        FilmStatus host{};
        cl_mem grid=nullptr;
        if (w.gridBytes)
            grid=gains.get(w.profile,k.mode,[&] {
                return std::make_unique<Memory>(context,w.gridBytes,w.grid);
            }).object;
        Memory axes(context,w.axisBytes ? w.axisBytes : 8,w.axes);
        Memory status(context,sizeof(host),&host);
        Memory result(context,size_t(k.width)*k.height*16);
        check(cl.clSetKernelArg(processKernel,0,sizeof k,&k));
        int index=1;
        for (auto arg:{input,result.object,grid,axes.object,status.object})
            check(cl.clSetKernelArg(processKernel,index++,sizeof arg,&arg));
        launch(processKernel,size_t(k.width)*k.height);
        check(cl.clEnqueueReadBuffer(q,status.object,CL_TRUE,0,sizeof host,&host,0,nullptr,nullptr));
        if (!w.validate(w.user,host)) return false;
        if (host.count) {
            check(cl.clEnqueueWriteBuffer(q,status.object,CL_TRUE,0,sizeof host,&host,0,nullptr,nullptr));
            check(cl.clSetKernelArg(patchKernel,0,sizeof(cl_mem),&result.object));
            check(cl.clSetKernelArg(patchKernel,1,sizeof(cl_mem),&status.object));
            launch(patchKernel,host.count);
        }
        copy({result.object,size_t(k.width)*16,size_t(k.windowX)*16,size_t(k.windowY),
              dst.widthBytes,dst.height},dst);
        return true;
    }
};
}
Backend* openclBackend(void*) { return new OpenCL; }
bool hasOpenCL() {
    try { api(); return true; } catch (...) { return false; }
}
}
