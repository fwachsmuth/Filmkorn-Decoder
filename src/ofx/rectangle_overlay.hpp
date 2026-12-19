// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "rectangle_commit.hpp"
#include "render_geometry.hpp"

#include "host_trace.hpp"
#include <ofxsImageEffect.h>
#include <ofxsSupportPrivate.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace cineprint {

inline bool rectangleOverlayAvailable()
{
    const auto* host = OFX::getImageEffectHostDescription();
    return host->supportsOverlays && OFX::Private::gDrawSuite;
}

// Edge coordinates are integer boundaries in a top-left native raster. OFX
// canonical coordinates are bottom-up. No center offset is needed for edges.
template<class Layout, bool (*acceptSize)(OFX::ImageEffect&,double,OfxPointI)=nullptr>
class RectangleOverlay : public OFX::OverlayInteract {
public:
    RectangleOverlay(OfxInteractHandle handle, OFX::ImageEffect* effect)
        : OverlayInteract(handle), effect_(effect),
          source_(effect->fetchClip(kOfxImageEffectSimpleSourceClipName)),
          selection_(effect->fetchChoiceParam("viewerRectangle"))
    {
        addParamToSlaveTo(selection_);
        if constexpr (acceptSize!=nullptr) addParamToSlaveTo(effect->fetchBooleanParam("showGateArea"));
        for (std::size_t rect = 0; rect < Layout::names.size(); ++rect) {
            for (std::size_t edge = 0; edge < 4; ++edge) {
                edges_[rect][edge] = effect->fetchIntParam(Layout::names[rect][edge]);
                addParamToSlaveTo(edges_[rect][edge]);
            }
        }
    }

    bool draw(const OFX::DrawArgs& args) override
    {
        if constexpr (acceptSize!=nullptr) {
            if (args.context && source_->isConnected() && source_->getPixelAspectRatio()==1) {
                const auto rod=source_->getRegionOfDefinition(args.time);
                if (validCaptureExtent(rod.x1,rod.y1,rod.x2,rod.y2)) {
                    const OfxPointI size{int(rod.x2),int(rod.y2)};
                    const auto area=Layout::savedGate(*effect_,args.time,size);
                    if (area) {
                        const auto& r=*area;
                        const OfxPointD points[]{{r[0],size.y-r[1]},{r[2],size.y-r[1]},
                                                 {r[2],size.y-r[3]},{r[0],size.y-r[3]}};
                        auto* draw=OFX::Private::gDrawSuite;
                        const OfxRGBAColourF color{.1f,1.f,.9f,1.f};
                        draw->setColour(args.context,&color);
                        draw->setLineWidth(args.context,2);
                        return draw->draw(args.context,kOfxDrawPrimitiveLineLoop,points,4)==kOfxStatOK;
                    }
                }
            }
        }
        const auto g = native(args);
        const int index = selected(args.time);
        if (traceHost() && !tracedDraw_) {
            std::fprintf(stderr,"Filmkorn Decoder overlay draw scale=%g,%g native=%d selected=%d context=%d\n",
                         args.renderScale.x,args.renderScale.y,bool(g),index,args.context != nullptr);
            tracedDraw_ = true;
        }
        if (!g || index < 0 || !args.context) return false;
        EdgeValues rect{};
        if (drag_ && matches(*drag_,*g,index,args.time)) {
            rect = ordered(drag_->start,drag_->end);
        } else {
            for (std::size_t i=0;i<rect.size();++i) rect[i] = edges_[index][i]->getValueAtTime(args.time);
            if (Layout::fullDefault[index]) {
                if (!rect[2]) rect[2] = g->x;
                if (!rect[3]) rect[3] = g->y;
            }
        }
        bool drewPrompt=false;
        if constexpr (acceptSize!=nullptr) {
            const char* prompts[]{"Draw one broad, clean area", "Mark clear film for the mask only", "Drag picture area"};
            if (index==0 && !drag_ && valid(rect,*g)) prompts[0]="Drag again to change the area";
            int polarity=0;
            effect_->fetchChoiceParam("filmPolarity")->getValueAtTime(args.time,polarity);
            if (polarity==1) prompts[1]="Drag to mark a sample area";
            const OfxPointD pos{g->x*.04,g->y*.84};
            const OfxPointD shadow{pos.x+args.pixelScale.x,pos.y-args.pixelScale.y};
            const OfxRGBAColourF dark{0,0,0,1},light{1,1,1,1};
            auto* draw=OFX::Private::gDrawSuite;
            draw->setColour(args.context,&dark);
            draw->drawText(args.context,prompts[index],&shadow,kOfxDrawTextAlignmentLeft);
            draw->setColour(args.context,&light);
            drewPrompt=draw->drawText(args.context,prompts[index],&pos,kOfxDrawTextAlignmentLeft)==kOfxStatOK;
        }
        if (!valid(rect,*g)) return drewPrompt;
        const double left=rect[0], top=g->y-rect[1], right=rect[2], bottom=g->y-rect[3];
        const OfxPointD points[]{{left,top},{right,top},{right,bottom},{left,bottom}};
        const OfxRGBAColourF color = index == 0 ? OfxRGBAColourF{.1f,1.f,.9f,1.f}
                                               : OfxRGBAColourF{1.f,.72f,.1f,1.f};
        auto* draw = OFX::Private::gDrawSuite;
        if constexpr (acceptSize!=nullptr) {
            const OfxRGBAColourF dark{0,0,0,1}, light{1,1,1,1};
            draw->setColour(args.context,&dark);
            draw->setLineWidth(args.context,5);
            if (draw->draw(args.context,kOfxDrawPrimitiveLineLoop,points,4)!=kOfxStatOK) return false;
            draw->setColour(args.context,&light);
        } else {
            draw->setColour(args.context,&color);
        }
        draw->setLineWidth(args.context,2);
        return draw->draw(args.context,kOfxDrawPrimitiveLineLoop,points,4) == kOfxStatOK;
    }

    bool penDown(const OFX::PenArgs& args) override
    {
        const auto g = native(args);
        const auto position = args.penPosition;
        const int index = selected(args.time);
        if (traceHost()) std::fprintf(stderr,"Filmkorn Decoder overlay penDown scale=%g,%g native=%d selected=%d at=%g,%g\n",
                                      args.renderScale.x,args.renderScale.y,bool(g),index,position.x,position.y);
        if (!g || index < 0 || !(position.x >= 0 && position.x <= g->x
                               && position.y >= 0 && position.y <= g->y)) return false;
        const auto pt = boundary(position,*g);
        drag_ = Drag{pt,pt,*g,index,args.time};
        return true;
    }

    bool penMotion(const OFX::PenArgs& args) override
    {
        if (!drag_) return false;
        drag_->end = boundary(args.penPosition,drag_->size);
        requestRedraw();
        return true;
    }

    bool penUp(const OFX::PenArgs& args) override
    {
        if (!drag_) return false;
        const auto drag = *drag_;
        drag_.reset();
        const auto size = native(args);
        const auto rect = ordered(drag.start,boundary(args.penPosition,drag.size));
        if (traceHost()) std::fprintf(stderr,"Filmkorn Decoder overlay penUp bounds=%d,%d,%d,%d native=%d\n",
                                      rect[0],rect[1],rect[2],rect[3],bool(size));
        if (size && matches(drag,*size,selected(args.time),args.time) && valid(rect,*size)) {
            effect_->beginEditBlock("Select Filmkorn rectangle");
            try {
                auto& edges = edges_[drag.index];
                commitRectangle(rect,[&](std::size_t i) { return edges[i]->getValue(); },
                                     [&](std::size_t i,int value) { edges[i]->setValue(value); });
            } catch (...) {
                effect_->endEditBlock();
                throw;
            }
            effect_->endEditBlock();
            // The host may omit change notifications for the four edge writes.
            if constexpr (acceptSize!=nullptr) {
                if (drag.index==0) Layout::flatSelected(*effect_,args.time,*size);
            }
        }
        requestRedraw();
        return true;
    }

    void loseFocus(const OFX::FocusArgs&) override
    {
        drag_.reset();
        requestRedraw();
    }

private:
    using EdgeValues = std::array<int,4>;
    struct Drag { OfxPointI start,end,size; int index; double time; };

    static bool matches(const Drag& drag, OfxPointI size, int index, double time)
    {
        return drag.size.x == size.x && drag.size.y == size.y && drag.index == index && drag.time == time;
    }

    int selected(double time)
    {
        int value{};
        selection_->getValueAtTime(time,value);
        return value > 0 && value <= int(edges_.size()) ? value - 1 : -1;
    }

    std::optional<OfxPointI> native(const OFX::InteractArgs& args)
    {
        if (!source_->isConnected() || args.renderScale.x != 1 || args.renderScale.y != 1
            || source_->getPixelAspectRatio() != 1) return {};
        const auto rod = source_->getRegionOfDefinition(args.time);
        if (!validCaptureExtent(rod.x1,rod.y1,rod.x2,rod.y2)) return {};
        const OfxPointI size{int(rod.x2),int(rod.y2)};
        if constexpr (acceptSize!=nullptr) {
            if (!acceptSize(*effect_,args.time,size)) return {};
        }
        return size;
    }

    static OfxPointI boundary(OfxPointD point, OfxPointI g)
    {
        if (!std::isfinite(point.x) || !std::isfinite(point.y)) return {};
        return {int(std::lround(std::clamp(point.x,0.,double(g.x)))),
                int(std::lround(std::clamp(g.y-point.y,0.,double(g.y))))};
    }

    static EdgeValues ordered(OfxPointI a, OfxPointI b)
    {
        return {std::min(a.x,b.x),std::min(a.y,b.y),std::max(a.x,b.x),std::max(a.y,b.y)};
    }

    static bool valid(const EdgeValues& r, OfxPointI size)
    {
        return r[0] >= 0 && r[1] >= 0 && r[2] <= size.x && r[3] <= size.y && r[0] < r[2] && r[1] < r[3];
    }

    OFX::ImageEffect* effect_;
    OFX::Clip* source_;
    OFX::ChoiceParam* selection_;
    std::array<std::array<OFX::IntParam*,4>, Layout::names.size()> edges_{};
    std::optional<Drag> drag_;
    bool tracedDraw_ = false;
};

template<class Layout, bool (*acceptSize)(OFX::ImageEffect&,double,OfxPointI)=nullptr>
struct RectangleOverlayDescriptor : OFX::DefaultEffectOverlayDescriptor<RectangleOverlayDescriptor<Layout,acceptSize>,
                                                                       RectangleOverlay<Layout,acceptSize>> {};

} // namespace cineprint
