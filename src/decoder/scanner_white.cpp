// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "numeric.hpp"
#include <algorithm>
#include <cmath>

namespace cineprint {
namespace {
constexpr int minCells=8;
constexpr double minLight=1./4096;
using Triplet=std::array<double,3>;
std::string key(const DecoderInput& input)
{
    return contentDigest(std::to_string(int(input.acquisition))+" "+
        std::to_string(input.capture.width)+" "+std::to_string(input.capture.height)+" "+
        filmBaseInputKey(input.reconstruction));
}

// Each retained cell carries the same nine native samples through subsequent
// FFC changes. Coordinates follow deterministically from the region and index.
struct Grid {
    Rectangle area;
    int width,height,nx,ny;
    explicit Grid(Rectangle r) : area(r),width(r.right-r.left),height(r.bottom-r.top),
        nx(std::min(32,width/3)),ny(std::min(24,height/3)) {
        if (nx*ny<minCells) throw std::invalid_argument("Mark a larger neutral area.");
    }
    template<class F> void visit(unsigned index,F fn) const {
        if (index>=unsigned(nx*ny)) throw std::invalid_argument("Invalid white reference location.");
        const int col=int(index)%nx,row=int(index)/nx;
        for (int j=0;j<3;++j) for (int i=0;i<3;++i)
            fn(3*j+i,area.left+(6*col+2*i+1)*width/(6*nx),area.top+(6*row+2*j+1)*height/(6*ny));
    }
};

double quantile(std::vector<double> v,unsigned percent) {
    std::sort(v.begin(),v.end());
    return v[(v.size()-1)*percent/100];
}

// Grain can move the ratios of individual nine-sample cells even when the
// marked surface has a consistent color. Check agreement across the surface
// without changing the estimator or the samples retained for FFC replay.
bool consistentPatch(const Grid& grid,const ScannerWhite& white,
                     const std::vector<double>& red,const std::vector<double>& blue,
                     double r,double b)
{
    struct Region { std::vector<double> red,blue; };
    std::array<Region,16> regions;
    std::size_t nearby=0;
    for (std::size_t i=0;i<red.size();++i) {
        const auto error=std::max(std::abs(red[i]/r-1),std::abs(blue[i]/b-1));
        if (error<.20) ++nearby;
        const int index=int(white.cells[i].index);
        const int x=4*(index%grid.nx)/grid.nx,y=4*(index/grid.nx)/grid.ny;
        auto& region=regions[4*y+x];
        region.red.push_back(red[i]);
        region.blue.push_back(blue[i]);
    }
    if (nearby*10<red.size()*9) return false;
    int agreeing=0;
    for (const auto& region:regions)
        if (region.red.size()>=minCells && std::abs(quantile(region.red,50)/r-1)<.06 &&
            std::abs(quantile(region.blue,50)/b-1)<.06) ++agreeing;
    return agreeing>=12;
}

RGB gains(const Grid& grid,const ScannerWhite& white,const LockedFlat* flat,FlatMode mode)
{
    std::vector<double> red,blue;
    for (const auto& cell:white.cells) {
        Triplet sum{};
        grid.visit(cell.index,[&](int i,int x,int y) {
            const auto g=mode==FlatMode::Bypass ? Triplet{1,1,1} : flat->profile.flat.gainsAt(x+.5,y+.5,mode);
            for (int c=0;c<3;++c) {
                const auto v=cell.samples[i][c];
                if (!(v>=minLight && std::isfinite(v))) throw std::invalid_argument("Invalid scanner white signal.");
                sum[c]+=checkedFloat(v*g[c]);
            }
        });
        red.push_back(sum[0]/sum[1]);
        blue.push_back(sum[2]/sum[1]);
    }
    const double r=quantile(red,50),b=quantile(blue,50);
    if (std::max({r,b,1.})>16*std::min({r,b,1.}))
        throw std::invalid_argument("Extreme scanner white balance. Check the reference.");
    // Use the same support for both ratios. Refuse a mixed scene or noisy patch.
    std::size_t coherent=0;
    for (std::size_t i=0;i<red.size();++i)
        if (std::abs(red[i]/r-1)<.06 && std::abs(blue[i]/b-1)<.06) ++coherent;
    if (coherent*4<red.size()*3) {
        if (!white.manual)
            throw std::invalid_argument("Uneven white reference. Mark an unclipped neutral area.");
        if (coherent*3<red.size() || !consistentPatch(grid,white,red,blue,r,b))
            throw std::invalid_argument("Inconsistent patch color. Mark a larger area of one neutral surface.");
    }
    const auto mean=(r+1+b)/3;
    return {checkedFloat(mean/r),checkedFloat(mean),checkedFloat(mean/b)};
}
}

void DecoderState::deriveScannerWhite(ReversalLevels& l) const
{
    const auto& w=*l.scannerWhite;
    if (!settings_.input || w.scannerKey!=key(*settings_.input) ||
        !withinCapture(w.area,settings_.input->capture) || w.source.empty() || w.source.size()>4096 ||
        w.source.find_first_of("\r\n\0",0,3)!=std::string::npos || !std::isfinite(w.frame) ||
        w.cells.size()<minCells || w.cells.size()>32*24)
        throw std::invalid_argument("Invalid or incompatible scanner white reference.");
    const Grid grid(w.area);
    for (std::size_t i=1;i<w.cells.size();++i)
        if (w.cells[i-1].index>=w.cells[i].index) throw std::invalid_argument("Duplicate scanner white samples.");
    for (auto mode:{FlatMode::Bypass,FlatMode::FullRGB,FlatMode::BrightnessOnly})
        if (mode==FlatMode::Bypass || flat_) l.whiteGains[unsigned(mode)]=gains(grid,w,flat_.get(),mode);
}

DecoderState DecoderState::withScannerWhite(ScannerWhite white) const
{
    if (!settings_.reversal || settings_.reversalMono || !settings_.input ||
        (settings_.flat==FlatMode::FullRGB && !levels().gateIdentity.empty()))
        throw std::invalid_argument("Choose color reversal without gate normalization.");
    auto l=std::make_shared<ReversalLevels>(levels());
    l->scannerWhite=std::make_shared<const ScannerWhite>(std::move(white));
    deriveLevels(*l);
    DecoderState next=*this;
    next.levels_=std::move(l);
    next.settings_.scannerWB=true;
    next.validateReversal();
    return next;
}

DecoderState DecoderState::measureScannerWhite(const PreviewRequest& host,const NativeReference& ref,
                                              double frame,std::string source,std::optional<Rectangle> manual) const
{
    if (!settings_.input || !ref.read || !settings_.reversal || settings_.reversalMono)
        throw std::invalid_argument("Choose the scanner and color reversal first.");
    const auto& input=*settings_.input;
    const auto g=input.capture;
    requireNativeReference(g,host);
    const auto area=manual.value_or(Rectangle{g.width/10,g.height/10,g.width-g.width/10,g.height-g.height/10});
    if (!withinCapture(area,g) || (!ref.clipped.empty() && ref.clipped.size()!=std::size_t(g.width)*g.height))
        throw std::invalid_argument("Invalid white reference region or sensor flags.");
    const Grid grid(area);
    const ScannerSignalReconstruction scanner(input.reconstruction);
    ScannerWhite w{area,std::move(source),key(input),frame,bool(manual),ref.confirmedUnclipped || !ref.clipped.empty(),{}};
    std::vector<double> light;
    for (int n=0;n<grid.nx*grid.ny;++n) {
        ScannerWhite::Cell cell{unsigned(n),{}};
        bool valid=true;
        double peak=0;
        grid.visit(cell.index,[&](int i,int x,int y) {
            if (!ref.clipped.empty()) {
                const auto& mask=ref.clipped[std::size_t(y)*g.width+x];
                if (mask[0] || mask[1] || mask[2]) valid=false;
            }
            const auto p=scanner.reconstruct(ref.pixel(x,y),input.reconstruction.decodedSource).pixel();
            cell.samples[i]=p.rgb;
            if (!(p.alpha>0)) valid=false;
            for (auto v:p.rgb) {
                if (!(v>=minLight)) valid=false;
                peak=std::max(peak,double(v));
            }
        });
        if (valid) { w.cells.push_back(cell); light.push_back(peak); }
    }
    if (light.size()<minCells) throw std::invalid_argument("Too few usable white patches. Check clipping.");
    // OFX does not expose CFA saturation. On a partially clipped leader use
    // dimmer support below the plateau. Do not assume a particular exposure tag.
    const auto high=quantile(light,95);
    const bool varied=quantile(light,10)<high*.95;
    std::size_t count=0;
    for (std::size_t i=0;i<light.size();++i)
        if (light[i]>=.25*high && (!varied || light[i]<.95*high)) w.cells[count++]=w.cells[i];
    if (count<minCells || count*16<light.size())
        throw std::invalid_argument("Insufficient white reference. Mark an unclipped neutral area.");
    w.cells.resize(count);
    ref.checkCanceled();
    return withScannerWhite(std::move(w));
}
} // namespace cineprint
