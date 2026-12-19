// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// Exercise the production OpenCL command paths without a GPU or an ICD.
#include <windows.h>
#include <cstring>
#include <cstdlib>
#include <iostream>

using Function=void(*)();
static Function lookupTestFunction(const char*);
#define LoadLibraryExW(...) reinterpret_cast<HMODULE>(1)
#define GetProcAddress(library,name) lookupTestFunction(name)
#include "opencl.cpp"
#undef GetProcAddress
#undef LoadLibraryExW

namespace {
using namespace cineprint::windows_gpu;
enum class Fault { none, enqueue, finish, missing, query, late, pending };
Fault fault;
int target,commands,events,releases;
cl_kernel decode=reinterpret_cast<cl_kernel>(1),patch=reinterpret_cast<cl_kernel>(2);
cl_int enqueue(cl_event* event) {
    ++commands;
    if (!event) std::abort();
    if (commands==target && fault==Fault::enqueue) return CL_OUT_OF_RESOURCES;
    if (commands!=target || fault!=Fault::missing) {
        ++events;
        *event=reinterpret_cast<cl_event>(&commands);
    }
    return CL_SUCCESS;
}
cl_int CL_API_CALL launch(cl_command_queue,cl_kernel kernel,cl_uint,const size_t*,const size_t*,
                          const size_t*,cl_uint,const cl_event*,cl_event* event) {
    if (kernel!=(commands==0 ? decode : patch)) std::abort();
    return enqueue(event);
}
cl_int CL_API_CALL copy(cl_command_queue,cl_mem,cl_mem,const size_t*,const size_t*,const size_t*,
                        size_t,size_t,size_t,size_t,cl_uint,const cl_event*,cl_event* event) {
    return enqueue(event);
}
cl_int CL_API_CALL finish(cl_command_queue) {
    return commands==target && fault==Fault::finish ? CL_OUT_OF_RESOURCES : CL_SUCCESS;
}
cl_int CL_API_CALL status(cl_event,cl_event_info key,size_t,void* value,size_t*) {
    if (key!=CL_EVENT_COMMAND_EXECUTION_STATUS) std::abort();
    if (commands==target && fault==Fault::query) return CL_INVALID_EVENT;
    auto& result=*static_cast<cl_int*>(value);
    result=CL_COMPLETE;
    if (commands==target && fault==Fault::late) result=CL_OUT_OF_RESOURCES;
    if (commands==target && fault==Fault::pending) result=CL_RUNNING;
    return CL_SUCCESS;
}
cl_int CL_API_CALL release(cl_event) { ++releases; return CL_SUCCESS; }
cl_int CL_API_CALL info(cl_mem,cl_mem_info key,size_t,void* value,size_t*) {
    if (key==CL_MEM_CONTEXT) *static_cast<cl_context*>(value)=nullptr;
    else if (key==CL_MEM_SIZE) *static_cast<size_t*>(value)=16;
    else std::abort();
    return CL_SUCCESS;
}
cl_mem CL_API_CALL create(cl_context,cl_mem_flags,size_t,void*,cl_int* result) {
    *result=CL_SUCCESS;
    return reinterpret_cast<cl_mem>(&commands);
}
cl_int CL_API_CALL drop(cl_mem) { return CL_SUCCESS; }
cl_int CL_API_CALL dropKernel(cl_kernel) { return CL_SUCCESS; }
cl_int CL_API_CALL arg(cl_kernel,cl_uint,size_t,const void*) { return CL_SUCCESS; }
cl_int CL_API_CALL read(cl_command_queue,cl_mem,cl_bool,size_t,size_t,void* data,cl_uint,const cl_event*,cl_event*) {
    static_cast<FilmStatus*>(data)->count=1;
    return CL_SUCCESS;
}
cl_int CL_API_CALL write(cl_command_queue,cl_mem,cl_bool,size_t,size_t,const void*,cl_uint,const cl_event*,cl_event*) {
    return CL_SUCCESS;
}
void unexpectedOpenCLCall() { std::abort(); }
}

static Function lookupTestFunction(const char* name) {
#define MOCK(symbol,fn) if (std::strcmp(name,#symbol)==0) return reinterpret_cast<Function>(static_cast<decltype(&symbol)>(&fn))
    MOCK(clEnqueueNDRangeKernel,launch);
    MOCK(clEnqueueCopyBufferRect,copy);
    MOCK(clFinish,finish);
    MOCK(clGetEventInfo,status);
    MOCK(clReleaseEvent,release);
    MOCK(clGetMemObjectInfo,info);
    MOCK(clCreateBuffer,create);
    MOCK(clReleaseMemObject,drop);
    MOCK(clReleaseKernel,dropKernel);
    MOCK(clSetKernelArg,arg);
    MOCK(clEnqueueReadBuffer,read);
    MOCK(clEnqueueWriteBuffer,write);
#undef MOCK
    return unexpectedOpenCLCall;
}

int main() {
    OpenCL driver;
    driver.capable=true;
    driver.processKernel=decode;
    driver.patchKernel=patch;
    Work w{};
    w.params.width=w.params.height=1;
    w.validate=[](void*,FilmStatus& s) { return s.count==1; };
    int a,b;
    Region src{&a,16,0,0,16,1},dst{&b,16,0,0,16,1};
    for (bool bypass:{false,true}) {
        int count=bypass ? 1 : 3;
        for (target=1;target<=count;++target) {
            for (auto f:{Fault::none,Fault::enqueue,Fault::finish,Fault::missing,Fault::query,Fault::late,Fault::pending}) {
                fault=f;
                commands=events=releases=0;
                bool success=false;
                try {
                    if (bypass) { driver.copy(src,dst); success=true; }
                    else success=driver.process(w,src,dst);
                } catch (const std::runtime_error&) {}
                if (success!=(f==Fault::none) || events!=releases || commands!=(success ? count : target)) {
                    std::cerr<<"OpenCL completion failure on command "<<target<<" with fault "<<int(f)<<'\n';
                    return 1;
                }
            }
        }
    }
}
