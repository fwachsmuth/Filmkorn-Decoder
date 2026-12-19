// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "parameters.h"
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace cineprint::windows_gpu {
// A transient driver error can hide a live allocation. Retry the lookup
// once. An address alone never proves ownership after a context change.
template<class Lookup>
bool ownsCudaAllocation(unsigned long long expected, Lookup lookup) {
    unsigned long long id;
    return (lookup(id) || lookup(id)) && id==expected;
}

struct Region {
    void* memory;
    size_t pitch, xBytes, y, widthBytes, height;
};
struct Work {
    FilmParams params;
    const void* grid;
    size_t gridBytes;
    const double* axes;
    size_t axisBytes;
    void* user;
    bool (*validate)(void*,FilmStatus&);
    std::string_view profile{};
};

// Each renderer and device keeps only its last validated flat profile.
// Anonymous grids have no stable identity and must always be rebuilt.
template<class T> class GainCache {
    std::string identity_;
    int mode_=0;
    std::unique_ptr<T> value_;
public:
    void reset() { value_.reset(); }
    template<class Make> T& get(std::string_view identity,int mode,Make make) {
        if (!value_ || identity.empty() || identity!=identity_ || mode!=mode_) {
            std::string key(identity);
            auto next=make();
            value_=std::move(next);
            identity_.swap(key);
            mode_=mode;
        }
        return *value_;
    }
};

struct Backend {
    virtual ~Backend() = default;
    virtual void bind(void*) {}
    virtual void read(Region image, void* destination) = 0;
    virtual void write(Region image, const void* source) = 0;
    virtual void copy(Region source, Region output) = 0;
    virtual bool process(const Work&, Region source, Region output) = 0;
};
Backend* cudaBackend(void* stream);
Backend* openclBackend(void* queue);
bool hasOpenCL();
}
