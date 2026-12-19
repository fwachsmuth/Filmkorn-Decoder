// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include <algorithm>
#include <fstream>
#include <cmath>
#include <limits>
#define main action_main
#include "check_bundle_actions.cpp"
#undef main
#include "backend.hpp"
#include "curves.hpp"
#include <cuda_runtime_api.h>
#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>

namespace {
using namespace cineprint::windows_gpu;
void cudaCheck(cudaError_t v) {
    if (v!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(v));
}
void clCheck(cl_int v) {
    if (v!=CL_SUCCESS) throw std::runtime_error("OpenCL test error "+std::to_string(v));
}

struct Device {
    bool cuda;
    void* queue=nullptr;
    cl_context context=nullptr;
    std::unique_ptr<Backend> driver;
    explicit Device(bool nvidia) : cuda(nvidia) {
        if (cuda) {
            cudaStream_t stream;
            cudaCheck(cudaStreamCreateWithFlags(&stream,cudaStreamNonBlocking));
            cudaDeviceProp info{};
            cudaCheck(cudaGetDeviceProperties(&info,0));
            int version=0;
            cudaCheck(cudaDriverGetVersion(&version));
            std::cout<<"CUDA "<<info.name<<" driver API "<<version<<std::endl;
            queue=stream;
            driver.reset(cudaBackend(queue));
        } else {
            cl_platform_id platform;
            cl_device_id device;
            clCheck(clGetPlatformIDs(1,&platform,nullptr));
            clCheck(clGetDeviceIDs(platform,CL_DEVICE_TYPE_GPU,1,&device,nullptr));
            char name[256]{},version[128]{};
            clCheck(clGetDeviceInfo(device,CL_DEVICE_NAME,sizeof name,name,nullptr));
            clCheck(clGetDeviceInfo(device,CL_DRIVER_VERSION,sizeof version,version,nullptr));
            std::cout<<"OpenCL "<<name<<" driver "<<version<<std::endl;
            cl_int code;
            context=clCreateContext(nullptr,1,&device,nullptr,nullptr,&code);
            clCheck(code);
            queue=clCreateCommandQueue(context,device,0,&code);
            clCheck(code);
            driver.reset(openclBackend(queue));
        }
        driver->bind(queue);
    }
    ~Device() {
        driver.reset();
        if (cuda) cudaStreamDestroy(static_cast<cudaStream_t>(queue));
        else {
            clReleaseCommandQueue(static_cast<cl_command_queue>(queue));
            clReleaseContext(context);
        }
    }
};

struct ImagePair {
    Device& dev;
    Region src{},dst{};
    ImagePair(Device& d,int w,int h) : dev(d) {
        for (auto r:{&src,&dst}) {
            r->widthBytes=r->pitch=w*16;
            r->height=h;
            if (d.cuda) cudaCheck(cudaMalloc(&r->memory,r->pitch*h));
            else {
                cl_int code;
                r->memory=clCreateBuffer(d.context,CL_MEM_READ_WRITE,r->pitch*h,nullptr,&code);
                clCheck(code);
            }
        }
    }
    ~ImagePair() {
        for (auto r:{src,dst}) {
            if (dev.cuda) cudaFree(r.memory);
            else clReleaseMemObject(static_cast<cl_mem>(r.memory));
        }
    }
};

double worst=0;
void compare(const RGBA& v,const RGBA& ref) {
    require(std::memcmp(&v[3],&ref[3],4)==0,"alpha bits");
    for (int c=0;c<3;++c) {
        double fraction=std::abs(double(v[c])-ref[c])/(1.e-6+1.e-5*std::abs(double(ref[c])));
        require(fraction<=1,"RGB comparison");
        worst=std::max(worst,fraction);
    }
}

void checkGainCache(Device& d) {
    ImagePair images(d,1,1);
    RGBA input{1,1,1,-.0f};
    d.driver->write(images.src,&input);
    FilmParams k{};
    k.width=k.height=k.x1=k.y1=k.right=k.bottom=k.gridWidth=k.gridHeight=1;
    k.pitch=4;
    k.scale=1;
    double axes[2]{};
    auto run=[&](const char* key,int mode,float gain,float expected) {
        float grid[]={gain,gain,gain,2*gain};
        k.mode=mode;
        Work w{k,grid,sizeof grid,axes,sizeof axes,nullptr,
               [](void*,FilmStatus& s) { return s.count==0; },key};
        require(d.driver->process(w,images.src,images.dst),"flat cache dispatch");
        RGBA out{};
        d.driver->read(images.dst,&out);
        compare(out,{expected,expected,expected,-.0f});
    };
    run("a",1,1,1);
    // Poison the upload source to detect a redundant transfer on a cache hit.
    run("a",1,3,1);
    run("a",2,3,6);
    run("b",2,4,8);
    if (!d.cuda) {
        Device other(false);
        d.driver->bind(other.queue);
        d.driver->bind(d.queue);
        run("b",2,5,10);
    }
    run("",2,1,2);
    run("",2,2,4);
    std::cout<<"Gain cache passed"<<std::endl;
}

// One row per sample. Only the diagonal is compared. Repeated columns
// exercise the rejection list and preserve the original fractional axes.
void vectors(Device& d) {
    enum { n=12 };
    ImagePair images(d,n,n);
    std::ifstream input("vectors");
    std::ifstream file("flat.cpf",std::ios::binary);
    std::vector<float> grid(256*192*4);
    file.seekg(-std::streamoff(grid.size()*4),std::ios::end);
    require(bool(file.read(reinterpret_cast<char*>(grid.data()),grid.size()*4)),"flat grid");
    for (int group=0;group<96;++group) {
        FilmParams k{};
        k.width=k.height=k.x1=k.y1=k.right=k.bottom=n;
        k.pitch=4*n;
        k.gridWidth=256; k.gridHeight=192;
        k.floorStep=1.f/3839.f;
        double axes[2*n];
        RGBA src[n*n],dst[n*n],expected[n];
        bool fail[n]{};
        for (int i=0;i<n;++i) {
            int x,y,encoded,invalid;
            RGBA p{};
            auto& e=expected[i];
            require(bool(input>>k.mode>>k.negative>>k.photographic>>k.toe>>k.mono>>encoded
                          >>x>>y>>p[0]>>p[1]>>p[2]>>invalid>>e[0]>>e[1]>>e[2]),"vector");
            k.encode=k.negative && encoded;
            k.photographic&=k.negative;
            k.scale=k.mode || k.negative ? .23185391f : 1.f;
            const float gamma[]={.6f,.8f,1.1f};
            for (int c=0;c<3;++c) {
                k.gammaValue[c]=k.mono ? .8f : gamma[c]; k.base[c]=.125f*(c+1);
                k.normalization[c]=.125f;
            }
            k.weight[0]=1; k.weight[2]=3;
            fail[i]=invalid!=0;
            p[3]=e[3]=i%2 ? -.0f : .3125f;
            axes[i]=(x+.5)*256/2028-.5;
            axes[n+n-1-i]=(y+.5)*192/1520-.5;
            for (int row=0;row<n;++row) src[row*n+i]=p;
        }
        d.driver->write(images.src,src);
        Work work{k,grid.data(),grid.size()*4,axes,sizeof axes,fail,[](void* user,FilmStatus& status) {
            bool seen[n*n]{};
            require(status.count<=n*n,"retry count");
            for (unsigned i=0;i<status.count;++i) {
                auto& slot=status.data[i];
                require(slot.index<n*n && !seen[slot.index],"bad retry");
                seen[slot.index]=true;
                std::memset(slot.rgba,0,sizeof slot.rgba);
            }
            for (int i=0;i<n;++i) require(seen[i*n+i]==static_cast<bool*>(user)[i],"unexpected rejection");
            return true;
        }};
        require(d.driver->process(work,images.src,images.dst),"GPU arithmetic unavailable");
        d.driver->read(images.dst,dst);
        for (int i=0;i<n;++i) {
            if (fail[i]) require(dst[i*n+i]==RGBA{},"repair");
            else compare(dst[i*n+i],expected[i]);
        }
    }
    std::cout<<"1152 independent vectors passed. Worst fraction "<<worst<<std::endl;
}

// Compare the managed path directly with independent scalar transfers.
// Include code breakpoints, the exact base and both neighboring codes.
void managedVectors(Device& d) {
    constexpr int n=32768;
    ImagePair images(d,n,1);
    FilmParams k{};
    k.width=k.x1=k.right=n;
    k.height=k.y1=k.bottom=1;
    k.pitch=n*4;
    k.decode=k.encode=k.negative=k.photographic=k.toe=1;
    k.floorStep=1.f/3839;
    k.scale=.23185391f;
    std::vector<RGBA> in(n),out(n),ref(n);
    auto signal=[&](float x) {
        double v=x<=.02740668 ? double(x)/10.44426855 : std::exp2(double(x)/.07329248-7)-.0075;
        return std::max(k.floorStep,float(double(float(v))*k.scale));
    };
    for (int c=0;c<3;c++) {
        const float code=.25f+.125f*c;
        k.base[c]=signal(code);
        k.gammaValue[c]=c==0 ? .5f : c==1 ? .6f : 2.f;
        k.normalization[c]=.125f*(1+c);
        for (int i=0;i<n;i++) {
            float x=float(i)/n;
            if (i<3) x=i==1 ? code : std::nextafter(code,i ? 1.f : 0.f);
            if (i==3) x=.02740668f;
            if (i==4) x=std::nextafter(.02740668f,1.f);
            if (i==5) x=-.5f;
            if (i==6) x=1.125f;
            in[i][c]=x;
            in[i][3]=ref[i][3]=-.0f;
            const double s=signal(x);
            const float p=float(k.normalization[c]*std::expm1(std::log1p((k.base[c]-s)/s)/k.gammaValue[c]));
            ref[i][c]=float(p<=.00262409 ? p*10.44426855 : (std::log2(p+.0075)+7)*.07329248);
        }
    }
    std::vector<double> data;
    prepareCurves(k,data);
    require(k.curves!=0,"managed curves unavailable");
    d.driver->write(images.src,in.data());
    Work work{k,nullptr,0,data.data(),data.size()*sizeof(double),nullptr,[](void*,FilmStatus& status) {
        return status.count==0;
    }};
    require(d.driver->process(work,images.src,images.dst),"unexpected managed reference retry");
    d.driver->read(images.dst,out.data());
    for (int i=0;i<n;i++) {
        compare(out[i],ref[i]);
        for (int c=0;c<3;c++)
            require((ref[i][c]==0 ? out[i][c]==0 : out[i][c]*ref[i][c]>0),"managed sign or anchor");
    }
    std::cout<<"Managed transfer checks passed. Worst fraction "<<worst<<std::endl;
}


void exerciseModule(Device& d,TransitionGrade& g,OfxRectI w,bool timing=false) {
    auto& h=g.host;
    const auto ref=g.picture();
    const int stride=g.w+3;
    ImagePair images(d,stride,g.h);
    const RGBA sentinel{-24,-24,-24,-24};
    std::vector<RGBA> in(stride*g.h,sentinel),out=in;
    for (int y=0;y<g.h;++y) std::copy_n(&g.source[y*g.w],g.w,&in[y*stride]);
    d.driver->write(images.src,in.data());
    d.driver->write(images.dst,out.data());
    h.source.props[kOfxImagePropData]={images.src.memory};
    h.output.props[kOfxImagePropData]={images.dst.memory};
    h.source.props[kOfxImagePropRowBytes]=h.output.props[kOfxImagePropRowBytes]={stride*16};
    Properties args{{kOfxPropTime,{1.}}, {kOfxImageEffectPropRenderScale,{1.,1.}},
        {kOfxImageEffectPropRenderWindow,{w.x1,w.y1,w.x2,w.y2}},
        {kOfxImageEffectPropFieldToRender,{std::string{kOfxImageFieldNone}}},
        {kOfxImageEffectPropInteractiveRenderStatus,{0}},
        {d.cuda ? kOfxImageEffectPropCudaEnabled : kOfxImageEffectPropOpenCLEnabled,{1}},
        {d.cuda ? kOfxImageEffectPropCudaStream : kOfxImageEffectPropOpenCLCommandQueue,{d.queue}}};
    auto submit=[&] { require(action(h,kOfxImageEffectActionRender,args)==kOfxStatOK,"device render"); };
    if (!timing) {
        h.cancel=true;
        submit();
        h.cancel=false;
        d.driver->read(images.dst,out.data());
        require(std::all_of(out.begin(),out.end(),[&](RGBA p){return p==sentinel;}),"cancelled output");
    }
    submit();
    if (timing) {
        std::vector<double> times;
        for (int i=0;i<4;++i) submit();
        constexpr int count=61;
        for (int i=0;i<count;++i) {
            auto start=std::chrono::steady_clock::now();
            submit();
            times.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
        }
        std::sort(times.begin(),times.end());
        std::cout<<g.w<<" x "<<g.h<<(g.state().settings().flat==cineprint::FlatMode::Bypass ? " negative" : " flat + negative")
                 <<" OFX median "<<times[count/2]<<" p95 "<<times[(95*count+99)/100-1]
                 <<" max "<<times.back()<<" ms"<<std::endl;
    }
    d.driver->read(images.dst,out.data());
    for (int y=0;y<g.h;++y) for (int x=0;x<stride;++x) {
        auto actual=out[y*stride+x];
        if (x<w.x1 || y<w.y1 || x>=w.x2 || y>=w.y2) require(actual==sentinel,"window padding");
        else {
            auto expected=ref[y*g.w+x];
            compare(actual,expected);
            for (int c=0;c<3;++c) {
                if (expected[c]==0 || std::fpclassify(expected[c])==FP_SUBNORMAL)
                    require(!std::memcmp(&actual[c],&expected[c],sizeof(float)),"zero or subnormal");
                else require(std::signbit(expected[c])==std::signbit(actual[c]),"sign");
            }
        }
    }
    h.source.props[kOfxImagePropData]={static_cast<void*>(g.source.data())};
    h.output.props[kOfxImagePropData]={static_cast<void*>(g.output.data())};
    h.source.props[kOfxImagePropRowBytes]=h.output.props[kOfxImagePropRowBytes]={g.w*16};
    require(h.source.fetched==h.source.released && h.output.fetched==h.output.released,"image release");
}

void actions(Device& d) {
    resizedRollActions([&](TransitionGrade& roll) {
        exerciseModule(d,roll,{0,0,roll.w,roll.h});
        exerciseModule(d,roll,{5,3,roll.w-5,roll.h-4});
    });
    freshFilmActions([&](TransitionGrade& fresh) {
        exerciseModule(d,fresh,{0,0,fresh.w,fresh.h});
        exerciseModule(d,fresh,{5,3,fresh.w-5,fresh.h-4});
    });
    TransitionGrade g;
    const OfxRectI all{0,0,g.w,g.h},slice{5,3,g.w-5,g.h-4};
    exerciseModule(d,g,slice);
    freshSize(g);
    exerciseModule(d,g,slice);
    g.edit("scannerPreset",3);
    change(g.host,"detectCustom");
    change(g.host,"confirmSize");
    g.edit("policy",1);
    g.edit("outputTransfer",1);
    for (int i=0;i<g.w*g.h;++i) g.source[i]={.3f+i%g.w*.001f,.4f+i/g.w*.001f,.5f,1};
    change(g.host,"manualFlat");
    require(g.state().flat()!=nullptr,"flat");
    g.measure(32,16);
    g.edit("negative",1);
    require(g.state().settings().negative && !g.state().pendingRollSetup(),"mask");
    exerciseModule(d,g,all);
    g.edit("outputTransfer",0);
    exerciseModule(d,g,slice);
    for (float v:{-1.f,0.f,std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()}) {
        g.source.back()[0]=v;
        exerciseModule(d,g,slice);
        require(g.output.front()==RGBA{1,0,1,1},"invalid outside window");
    }
    g.source.back()[0]=.5f;
    g.reopen();
    exerciseModule(d,g,all);
    g.edit("flatEnabled",0);
    g.edit("linkedGamma",1.);
    g.edit("filmResponse",0);
    g.edit("outputTransfer",1);
    const auto settings=g.state().renderSettings();
    require(settings.color[0].gamma==1 && !settings.monochrome,"straight reference");
    const auto mask=g.state().base()->value.rgb;
    for (auto& pixel:g.source) pixel={mask[0]*1.e-30f,mask[1],mask[2],.625f};
    exerciseModule(d,g,all);
    require(g.output.front()[0]>1.e20f,"dense reference retry");
    for (auto& pixel:g.source) pixel={mask[0],mask[1],mask[2],.625f};
    g.source.back()[0]*=1.e-30f;
    exerciseModule(d,g,all);
    require(g.output.back()[0]>1.e20f,"sparse reference retry");
    g.edit("filmResponse",1);
    auto neighbor=std::nextafter(mask[0],1.f);
    g.source[0]={neighbor,mask[1],mask[2],.625f};
    g.source[1]={std::nextafter(mask[0],0.f),mask[1],mask[2],.625f};
    g.source.back()=g.source[0];
    exerciseModule(d,g,all);
    require(g.output[0][0]<0 && g.output[1][0]>0 && g.output[0][1]==0,"signed toe anchors");
    g.edit("filmPolarity",1);
    g.source.back()={-.125f,2.f,.75f,-.0f};
    exerciseModule(d,g,all);
    g.edit("reversalMono",1);
    g.edit("reversalStops",1.);
    exerciseModule(d,g,all);
    g.edit("reversalMono",0);
    g.edit("outputTransfer",1);
    g.source[0]={std::numeric_limits<float>::denorm_min(),-0.f,1.f,-0.f};
    exerciseModule(d,g,all);
    g.source[0][0]=std::numeric_limits<float>::max();
    exerciseModule(d,g,all);
    require(g.output.front()==RGBA{1,0,1,1},"overflow");
    {
        TransitionGrade m(2028,1520);
        freshSize(m);
        m.edit("scannerPreset",2);
        m.edit("policy",0);
        for (int y=0;y<m.h;++y) for (int x=0;x<m.w;++x)
            m.source[y*m.w+x]={.38f+x*.00001f,.37f+y*.00001f,.36f,.875f};
        change(m.host,"manualFlat");
        require(m.state().flat()!=nullptr,"managed flat");
        m.edit("flatEnabled",1);
        m.measure(64,64);
        m.edit("negative",1);
        require(m.state().settings().flat==cineprint::FlatMode::FullRGB &&
                m.state().settings().negative && !m.state().pendingRollSetup(),"managed flat negative");
        for (int y=0;y<m.h;++y) for (int x=0;x<m.w;++x) {
            float v=float((x*313+y*917)%100003)/200000;
            m.source[y*m.w+x]={v-.01f,v*.75f,v*.9f,.875f};
        }
        exerciseModule(d,m,{0,0,m.w,m.h});
        require(m.output.front()[3]==.875f && m.output.front()[0]>m.output[50][0],"managed flat output");
        std::cout<<"Managed 2K nonuniform flat and negative passed"<<std::endl;
    }
    std::cout<<"OFX actions, cancellation, warning, reopen and reversal passed"<<std::endl;
    for (int test:{0,1,2,3}) {
        const int factor=test==1 ? 1 : 2;
        TransitionGrade m(2028*factor,1520*factor);
        freshSize(m);
        m.edit("scannerPreset",factor==1 ? 2 : 1);
        m.edit("policy",0);
        // The small action fixture starts at gamma 1 with a straight line.
        // Keep that control and time the inspector defaults separately.
        if (test) {
            m.edit("linkedGamma",.6);
            m.edit("filmResponse",1);
        }
        if (test==3) {
            for (int y=0;y<m.h;++y) for (int x=0;x<m.w;++x)
                m.source[y*m.w+x]={.38f+x*.000005f,.37f+y*.000005f,.36f,.875f};
            change(m.host,"manualFlat");
            m.edit("flatEnabled",1);
            require(m.state().flat() && m.state().settings().flat==cineprint::FlatMode::FullRGB,"native flat");
        }
        auto& controls=m.host.parameters;
        for (auto key:{"numericBaseR","numericBaseG","numericBaseB"}) controls.at(key).value=.24;
        controls.at("baseProvenance").value=std::string{"synthetic mask"};
        change(m.host,"lockNumeric");
        for (size_t i=0;i<m.source.size();++i) {
            float x=float(i%4096)/4096;
            m.source[i]={.08f+.4f*x,.1f+.35f*x,.05f+.3f*x,.875f};
        }
        m.source.front()={.08f,.1f,.05f,.875f};
        m.source.back()={.48f,.45f,.35f,.875f};
        m.edit("negative",1);
        require(m.state().settings().negative && !m.state().pendingRollSetup(),"managed negative setup");
        const auto z=m.state().renderSettings();
        require(z.color[0].gamma==(test ? .6f : 1.f) &&
                z.model==(test ? cineprint::FilmCurve::CalibratedToe : cineprint::FilmCurve::StraightLine) &&
                z.output==cineprint::PositiveOutput::Intermediate,"timing settings");
        std::cout<<(test ? "Default " : "Control ");
        exerciseModule(d,m,{0,0,m.w,m.h},true);
        require(m.output.front()[3]==.875f && m.output.front()[1]>m.output.back()[1],"managed output");
    }
}
}
int main(int argc,char** argv) try {
    require(argc==3,"Pass module path and cuda or opencl");
    Device d(std::string(argv[2])=="cuda");
    checkGainCache(d);
    vectors(d);
    managedVectors(d);
    OfxModule module(argv[1]);
    plugin=module.plugin();
    action_cache::Scratch cache;
    cache.create();
    OfxHost host{propertyHandle(hostProperties),suite};
    setup();
    hostProperties[d.cuda ? kOfxImageEffectPropCudaRenderSupported : kOfxImageEffectPropOpenCLRenderSupported]={std::string{"true"}};
    hostProperties[kOfxImageEffectPropCudaStreamSupported]={std::string{"true"}};
    plugin->setHost(&host);
    require(plugin->mainEntry(kOfxActionLoad,nullptr,nullptr,nullptr)==kOfxStatOK,"load");
    actions(d);
    std::cout<<"PASS worst fraction "<<worst<<std::endl;
    return 0;
} catch (const std::exception& e) { std::cerr<<"FAIL "<<e.what()<<std::endl; return 1; }
