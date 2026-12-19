// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "roll_statistics.hpp"
#include "numeric.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <cmath>

namespace cineprint {
namespace {
using Triple = std::array<double,3>;
double luma(const Triple& p) { return .2126*p[0]+.7152*p[1]+.0722*p[2]; }
double quantile(std::vector<double>& values,double fraction)
{
    std::sort(values.begin(),values.end());
    const double position=fraction*(values.size()-1);
    const auto index=static_cast<std::size_t>(position);
    return values[index]+(position-index)*(values[std::min(index+1,values.size()-1)]-values[index]);
}

// Statistical support is defined on a 2028 x 1520 raster, in top-left order.
// Preserve the study's positive-light averaging before any ratios or logs.
std::optional<RGB> measureBalance(const DecoderPlan& plan,const NativeReference& ref,int d)
{
    struct Patch { Triple rgb{}; int count=0; };
    std::vector<Patch> cells(100*72);
    std::vector<Triple> grid;
    for (int j=0;j<1160;++j) {
        ref.checkCanceled();
        for (int i=0;i<1600;++i) {
            const bool center=j>=4 && j<1156;
            const bool sample=i%12==0 && j%12==0;
            if (!center && !sample) continue;
            RGB sum{};
            bool valid=true;
            for (int y=d*(170+j);y<d*(171+j);++y) for (int x=d*(250+i);x<d*(251+i);++x) {
                const auto p=ref.pixel(x,y);
                if (p.alpha<=0) { valid=false; continue; }
                if (!ref.clipped.empty()) {
                    const auto& mask=ref.clipped[y*2028*d+x];
                    if (mask[0] || mask[1] || mask[2]) { valid=false; continue; }
                }
                const auto positive=plan.pixel(p,x,y).rgb;
                for (int c=0;c<3;++c) sum[c]+=positive[c];
            }
            if (!valid) continue;
            Triple rgb{};
            for (int c=0;c<3;++c) {
                if (!std::isfinite(sum[c])) throw std::overflow_error("Balance sample exceeds float range");
                rgb[c]=sum[c]/double(d*d);
            }
            if (sample) {
                grid.push_back(rgb);
            }
            if (center) {
                auto& cell=cells[100*((j-4)/16)+i/16];
                for (int c=0;c<3;++c) cell.rgb[c]+=rgb[c];
                ++cell.count;
            }
        }
    }
    ref.checkCanceled();
    std::vector<Triple> complete;
    for (auto& cell:cells) if (cell.count==256) {
        for (double& v:cell.rgb) v/=256;
        complete.push_back(cell.rgb);
    }
    return rollBalance(complete,grid);

}
}

std::optional<RGB> rollBalance(const std::vector<Triple>& cells,const std::vector<Triple>& grid)
{
    std::vector<double> luminances,levels;
    for (const auto& p:cells) luminances.push_back(luma(p));
    for (const auto& p:grid) levels.push_back(luma(p));
    if (luminances.size()<40 || levels.empty()) return {};
    const double lo=quantile(luminances,.70),hi=quantile(luminances,.97);
    std::vector<std::pair<double,Triple>> candidates;
    std::vector<double> spans;
    for (const auto& p:cells) {
        const double y=luma(p);
        const auto bounds=std::minmax_element(p.begin(),p.end());
        if (y<lo || y>hi || *bounds.first<=.02) continue;
        const double span=std::log2(*bounds.second / *bounds.first);
        candidates.emplace_back(span,p);
        spans.push_back(span);
    }
    if (spans.size()<40) return {};
    // Among the brighter patches, use the quarter with the least channel
    // spread to estimate red and blue relative to green.
    const double limit=quantile(spans,.25);
    std::vector<double> red,blue;
    for (const auto& [span,p]:candidates) if (span<=limit) {
        red.push_back(std::log2(p[1]/p[0]));
        blue.push_back(std::log2(p[1]/p[2]));
    }
    const double r=std::exp2(quantile(red,.5)),b=std::exp2(quantile(blue,.5));
    const double ceiling=quantile(levels,.98);
    std::vector<double> shifts;
    for (const auto& p:grid) {
        const double y=luma(p);
        if (y>.02 && y<ceiling && *std::min_element(p.begin(),p.end())>0)
            shifts.push_back(std::log2(luma({p[0]*r,p[1],p[2]*b})/y));
    }
    if (shifts.empty()) return {};
    // Undo the median exposure shift introduced by those two gains.
    const double g=std::exp2(-quantile(shifts,.5));
    RGB result{checkedFloat(r*g),checkedFloat(g),checkedFloat(b*g)};
    for (float v:result) if (!(v>=.25f && v<=4.f)) return {};
    return result;
}

DecoderSettings DecoderState::renderSettings() const
{
    auto s=settings_;
    if (balance_ && s.negative && !s.monochrome)
        for (int c=0;c<3;++c)
            s.color[c].scale=checkedFloat(double(s.color[c].scale)*(*balance_)[c]);
    return s;
}

bool DecoderState::balanceInput() const
{
    if (!settings_.input) return false;
    const auto& input=*settings_.input;
    return input.reconstruction.decodedSource==managedTechnicalV1 &&
        (input.acquisition==Acquisition::Filmkorn4K12 || input.acquisition==Acquisition::Filmkorn2K12)
        && input.capture==*nativeCapture(input.acquisition);
}

void DecoderState::validateBalance() const
{
    const bool pending=balanceOrigin_==BalanceOrigin::Pending;
    if (pending!=(brightnessOrigin_==BrightnessOrigin::Pending) ||
        (!pending && (!settings_.input || !base_)) ||
        (balanceOrigin_==BalanceOrigin::Measured)!=balance_.has_value())
        throw std::invalid_argument("Inconsistent roll initialization");
    if (balanceOrigin_==BalanceOrigin::Fallback && !balanceInput())
        throw std::invalid_argument("Invalid roll balance fallback");
    if (!balance_) return;
    if (!balanceInput() || brightnessOrigin_!=BrightnessOrigin::RepresentativeFrame ||
        balanceSource_.empty() || balanceSource_.size()>4096 || !std::isfinite(balanceFrame_) ||
        balanceSource_.find_first_of("\r\n\0",0,3)!=std::string::npos)
        throw std::invalid_argument("Invalid roll balance reference");
    for (float v:*balance_) if (!(v>=.25f && v<=4.f))
        throw std::invalid_argument("Invalid roll balance");
}

DecoderState DecoderState::initializeRoll(const PreviewRequest& host,const NativeReference& ref,
                                          double frame,std::string source) const
{
    // One acquisition for brightness and balance. All changes remain local until validated.
    auto next=measureBrightness(host,ref);
    next.balanceOrigin_=BalanceOrigin::Skipped;
    if (balanceInput() && !settings_.monochrome && settings_.policy==InversionPolicy::Photographic) {
        next.balanceOrigin_=BalanceOrigin::Fallback;
        if (next.brightnessOrigin_==BrightnessOrigin::RepresentativeFrame) {
            auto probe=next.settings_;
            probe.output=PositiveOutput::Linear;
            const DecoderPlan plan(next.configure(probe),host);
            next.balance_=measureBalance(plan,ref,settings_.input->capture.width==4056?2:1);
            if (next.balance_) {
                next.balanceOrigin_=BalanceOrigin::Measured;
                next.balanceSource_=std::move(source);
                next.balanceFrame_=frame;
            }
        }
    }
    next.validateBalance();
    if (next.balance_) {
        if (next.pair_) next.validatePair(false);
        else next.validateBaseResponse();
    }
    ref.checkCanceled();
    return next;
}
}
