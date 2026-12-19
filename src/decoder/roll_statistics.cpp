// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "roll_statistics.hpp"
#include <algorithm>
#include <cmath>

namespace cineprint {
namespace {
struct Contribution { int index; double weight; };
struct Axis {
    int first,last;
    std::vector<std::vector<Contribution>> pieces;
    Axis(int extent,double lo,double hi,int cells)
    {
        if (!(lo>=0 && hi<=extent && hi>lo && cells>0)) throw std::invalid_argument("Invalid statistics area.");
        first=int(std::floor(lo));
        last=int(std::ceil(hi));
        pieces.resize(last-first);
        for (int i=0;i<cells;++i) {
            const double a=lo+(hi-lo)*i/cells,b=i+1==cells ? hi : lo+(hi-lo)*(i+1)/cells;
            for (int j=int(std::floor(a));j<b;++j) {
                const double overlap=std::min(b,j+1.)-std::max(a,double(j));
                if (overlap>0) pieces.at(j-first).push_back({i,overlap});
            }
        }
    }
};

struct Bin {
    AreaRGB rgb{};
    double area=0;
    bool complete=true;
};

// Distribute each positive pixel once, in row order, to every subcell it covers.
class Areas {
    int cols,rows;
    Axis horizontal,vertical;
    std::vector<Bin> bins;
public:
    Areas(Geometry g,Edges r,int nx,int ny)
        : cols(std::min(nx,int((r[2]-r[0])/3))),rows(std::min(ny,int((r[3]-r[1])/3))),
          horizontal(g.width,r[0],r[2],3*cols),vertical(g.height,r[1],r[3],3*rows),bins(cols*rows*9) {}
    void add(int x,int y,const RGB& value,bool valid)
    {
        if (x<horizontal.first || x>=horizontal.last || y<vertical.first || y>=vertical.last) return;
        for (auto j:vertical.pieces[y-vertical.first]) for (auto i:horizontal.pieces[x-horizontal.first]) {
            auto& bin=bins[j.index*3*cols+i.index];
            bin.complete&=valid;
            const double weight=i.weight*j.weight;
            bin.area+=weight;
            for (int c=0;c<3;++c) bin.rgb[c]+=weight*value[c];
        }
    }
    std::vector<AreaRGB> medians() const
    {
        std::vector<AreaRGB> result;
        for (int j=0;j<rows;++j) for (int i=0;i<cols;++i) {
            std::array<std::array<double,9>,3> channels{};
            bool complete=true;
            for (int k=0;k<9;++k) {
                const auto& b=bins[(3*j+k/3)*3*cols+3*i+k%3];
                if (!b.complete || b.area<=0) { complete=false; break; }
                for (int c=0;c<3;++c) channels[c][k]=b.rgb[c]/b.area;
            }
            if (!complete) continue;
            AreaRGB median{};
            for (int c=0;c<3;++c) {
                std::sort(channels[c].begin(),channels[c].end());
                median[c]=channels[c][4];
            }
            result.push_back(median);
        }
        return result;
    }
};

template<class Visit>
void scan(const DecoderPlan& plan,const NativeReference& source,Geometry g,Edges r,Visit visit)
{
    if (!source.read || (!source.clipped.empty() && source.clipped.size()!=std::size_t(g.width)*g.height))
        throw std::invalid_argument("Incomplete film reference.");
    for (int y=int(r[1]);y<r[3];++y) for (int x=int(r[0]);x<r[2];++x) {
        const auto pixel=source.pixel(x,y);
        bool valid=pixel.alpha==1;
        if (!source.clipped.empty()) {
            const auto flags=source.clipped[y*g.width+x];
            valid=valid && !flags[0] && !flags[1] && !flags[2];
        }
        visit(x,y,valid ? plan.pixel(pixel,x,y).rgb : RGB{},valid);
    }
    source.checkCanceled();
}
}

std::optional<float> areaBrightness(const DecoderPlan& plan,const NativeReference& source,Geometry g,Rectangle area)
{
    if (!withinCapture(area,g)) throw std::invalid_argument("Place the statistics area inside the scan.");
    if (area.right-area.left<3 || area.bottom-area.top<3) return {};
    Edges edges{double(area.left),double(area.top),double(area.right),double(area.bottom)};
    Areas levels(g,edges,100,80);
    scan(plan,source,g,edges,[&](int x,int y,RGB p,bool valid) {
        std::sort(p.begin(),p.end());
        levels.add(x,y,{p[1],p[1],p[1]},valid);
    });
    auto values=levels.medians();
    if (values.size()<64) return {};
    std::sort(values.begin(),values.end());
    const auto q=[&](int p){return values[(values.size()-1)*p/100][0];};
    const double high=q(95);
    if (high<.08 || q(90)-q(10)<=std::max(.04,.12*high)) return {};
    // Leave the starting exposure alone inside the target band. Outside it,
    // move halfway to the nearer edge in stops, by at most one stop.
    return -3.5f+float(std::clamp(.5*std::log2(std::clamp(high,.55,1.1)/high),-1.,1.));
}

std::optional<RGB> areaBalance(const DecoderPlan& plan,const NativeReference& source,Geometry g,const CaptureMapping& fit)
{
    const auto patches=fit.project({250,174,1850,1326});
    const auto normalization=fit.project({250,170,1850,1330});
    if (patches[2]-patches[0]<3 || patches[3]-patches[1]<3) return {};
    Areas cells(g,patches,100,72),grid(g,normalization,134,97);
    scan(plan,source,g,normalization,[&](int x,int y,RGB p,bool valid) {
        cells.add(x,y,p,valid);
        grid.add(x,y,p,valid);
    });
    return rollBalance(cells.medians(),grid.medians());
}
}
