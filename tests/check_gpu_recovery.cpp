// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "renderer.hpp"
#include "managed.hpp"
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>

using namespace cineprint;
using namespace cineprint::windows_gpu;

namespace {
bool failCurves=false;
void require(bool ok) {
    if (!ok) throw std::runtime_error("GPU recovery check failed");
}
struct Transport final : Backend {
    int calls=0,reads=0,writes=0;
    bool broken=false;
    void read(Region r,void* p) override {
        if (broken) throw std::runtime_error("Read unavailable");
        ++reads;
        std::memcpy(p,r.memory,r.widthBytes*r.height);
    }
    void write(Region r,const void* p) override {
        if (broken) throw std::runtime_error("Write unavailable");
        ++writes;
        std::memcpy(r.memory,p,r.widthBytes*r.height);
    }
    void copy(Region,Region) override { throw std::runtime_error("Copy failed"); }
    bool process(const Work&,Region,Region) override {
        ++calls;
        throw std::runtime_error("Device command failed");
    }
};
Transport* transport;
}

// Reject one curve allocation while leaving the reference buffers available.
void* operator new(std::size_t n) {
    // MSVC may reserve extra bytes to align a large vector.
    constexpr auto bytes=sizeof(double)*8*(FILM_INPUT+3*FILM_INVERSE+FILM_OUTPUT);
    if (failCurves && n>=bytes && n<bytes+64) {
        failCurves=false;
        throw std::bad_alloc();
    }
    if (auto p=std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }

namespace cineprint::windows_gpu {
Backend* cudaBackend(void*) { return transport=new Transport; }
Backend* openclBackend(void*) { return transport=new Transport; }
}

int main() {
    for (int failures : {0,1,2}) {
        for (auto current : {42ull,43ull}) {
            int calls=0;
            const bool owned=ownsCudaAllocation(42,[&](auto& id) {
                id=current;
                return ++calls>failures;
            });
            require(owned==(failures<2 && current==42));
            require(calls==(failures ? 2 : 1));
        }
    }
    auto settings=managed_test::scanner(true).settings();
    settings.negative=true;
    settings.output=PositiveOutput::Intermediate;
    auto state=managed_test::scanner(true).configure(settings).supplyBase({.24f,.24f,.24f},"test");
    auto host=PreviewRequest::native(settings.input->capture);
    DecoderPlan plan(state,host);
    Renderer renderer;
    renderer.bind(false,nullptr);
    auto cancel=[] { return false; };
    OfxRectI win{0,0,1,1};
    std::vector<Pixel> source(2028*1520,Pixel{{.25f,.2f,.4f},-.0f});
    Pixel pixel{};
    Buffer src{source.data(),{0,0,2028,1520},2028*16},dst{&pixel,win,16};
    auto cpu=[&](Buffer in,Buffer out) {
        require(in.bounds.x2==2028 && in.bounds.y2==1520);
        auto p=plan.pixel(*static_cast<Pixel*>(in.data),0,1519);
        std::memcpy(out.data,&p,sizeof p);
        return true;
    };
    const auto expected=plan.pixel(source.front(),0,1519);
    for (bool inject:{false,true,false}) {
        pixel={};
        failCurves=inject;
        transport->calls=transport->reads=transport->writes=0;
        require(renderer.combined(src,dst,win,host,plan,cpu,cancel));
        require(!failCurves && transport->calls==int(!inject));
        require(transport->reads==1 && transport->writes==1);
        require(std::memcmp(&pixel,&expected,sizeof pixel)==0);
    }
    require(renderer.copy(src,dst,win,cancel));
    require(std::memcmp(&pixel,source.data(),sizeof pixel)==0);
    transport->broken=true;
    bool failed=false;
    try { renderer.copy(src,dst,win,cancel); }
    catch (const std::runtime_error&) { failed=true; }
    require(failed);
    failed=false;
    try { renderer.warning(dst,win,cancel); }
    catch (const std::runtime_error&) { failed=true; }
    require(failed);
    transport->broken=false;
    require(renderer.warning(dst,win,cancel));
    require(pixel.rgb[0]==1 && pixel.rgb[1]==0 && pixel.rgb[2]==1 && pixel.alpha==1);
}
