// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "backend.hpp"
#include "decoder.hpp"
#include "window.hpp"
#include <functional>
#include <memory>

namespace cineprint::windows_gpu {
class Renderer {
public:
    using Cancel=std::function<bool()>;
    using Cpu=std::function<bool(Buffer,Buffer)>;
    void bind(bool cuda,void* queue);
    bool copy(Buffer,Buffer,OfxRectI,const Cancel&);
    bool staged(Buffer,Buffer,OfxRectI,OfxRectI,const Cpu&,const Cancel&);
    bool combined(Buffer,Buffer,OfxRectI,const PreviewRequest&,
                  const DecoderPlan&,const Cpu&,const Cancel&);
    bool warning(Buffer,OfxRectI,const Cancel&);
private:
    GainCache<FlatGainGrid> gains_;
    std::unique_ptr<Backend> cl_,cuda_;
    Backend* backend_=nullptr;
};
}
