// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "scanner_input.hpp"
#include "film_base.hpp"
#include "render_geometry.hpp"
#include "window.hpp"
#include "../render_observer.hpp"
#include <cmath>
#include <iomanip>
#include <limits>
#include <vector>

namespace cineprint {

inline bool fullNegativeBuffer(Buffer b, Geometry g)
{
    return b.bounds.x1 == 0 && b.bounds.y1 == 0 && b.bounds.x2 == g.width && b.bounds.y2 == g.height
        && b.covers(b.bounds);
}

inline RGB measureBaseRegion(Buffer source, Geometry g, Rectangle region, const ReconstructionSettings& settings)
{
    if (!supportedRaster(g) || !fullNegativeBuffer(source, g) || !withinCapture(region, g))
        throw std::invalid_argument("select a valid film-base rectangle within the complete Source raster");
    const auto count = std::size_t(region.right-region.left)*(region.bottom-region.top);
    if (count > 512*512) throw std::invalid_argument("select at most 262144 pixels of unexposed film");
    ScannerSignalReconstruction recon(settings);
    std::vector<ScannerSample> samples;
    samples.reserve(count);
    for (int y = region.top; y < region.bottom; ++y) {
        for (int x = region.left; x < region.right; ++x) {
            const auto p = source.pixel(x, g.height-1-y);
            samples.push_back(recon.reconstruct({{p[0],p[1],p[2]},p[3]}, settings.decodedSource));
        }
    }
    return measureFilmBase(samples).pixel().rgb;
}

struct NegativeResponse {
    FilmCurve model = FilmCurve::StraightLine;
    std::array<ChannelCurve, 3> color{};
    std::optional<ChannelCurve> monochrome;
    RGB weights{1,1,1};
};

inline NegativeConversion prepareNegative(const FilmBaseState& base, const ReconstructionSettings& settings,
                                          const NegativeResponse& response)
{
    if (filmBaseInputKey(settings) != base.inputKey)
        throw std::invalid_argument("input or upstream flat profile and mode changed. Restore it or lock a matching film base");
    // The base is already in reconstructed units. Adopt it in the same scanner
    // domain without reapplying the target reconstruction or black subtraction.
    const std::string baseSource = "Reconstructed film base";
    ScannerSignalReconstruction adopt({baseSource, settings.scannerDomain, BlackLevel::RemovedUpstream});
    const auto anchor = adopt.reconstruct({base.rgb,1},baseSource);
    return response.monochrome
        ? NegativeConversion(anchor,response.model,*response.monochrome,response.weights)
        : NegativeConversion(anchor,response.model,response.color);
}

template<class Abort>
bool renderNegative(Buffer source, Buffer output, OfxRectI window, const FilmBaseState& base,
                    Rectangle picture, const ReconstructionSettings& settings,
                    const NegativeResponse& response, Geometry raster, Abort abort, const RejectedSample& rejected = {})
{
    if (!supportedRaster(raster) || !supportedRaster(base.geometry)
        || !fullNegativeBuffer(source, raster) || !fullNegativeBuffer(output, raster)
        || !source.covers(window) || !output.covers(window) || !withinCapture(picture, base.geometry))
        throw std::invalid_argument("negative conversion requires matching full buffers and a valid picture rectangle");
    ScannerSignalReconstruction recon(settings);
    const auto converter = prepareNegative(base,settings,response);
    picture = pictureInRenderRaster(picture,base.geometry,raster);
    for (int y = 0; y < raster.height; ++y) {
        if (abort()) return false;
        const int row = raster.height-1-y;
        for (int x = 0; x < raster.width; ++x) {
            const auto p = source.pixel(x,y);
            RGB out{};
            if (row >= picture.top && row < picture.bottom && x >= picture.left && x < picture.right) {
                try {
                    const auto s = recon.reconstruct({{p[0],p[1],p[2]},p[3]},settings.decodedSource);
                    out = converter.invert(s).rgb;
                } catch (const std::domain_error& e) {
                    if (rejected) rejected({{p[0],p[1],p[2]},p[3]}, x, row, e.what());
                    throw std::domain_error("picture pixel (" + std::to_string(x) + "," +
                                            std::to_string(row) + ") " + e.what());
                } catch (const std::overflow_error& e) {
                    if (rejected) rejected({{p[0],p[1],p[2]},p[3]}, x, row, e.what());
                    throw std::overflow_error("picture pixel (" + std::to_string(x) + "," +
                                               std::to_string(row) + ") " + e.what());
                } catch (const std::exception& e) {
                    if (rejected) rejected({{p[0],p[1],p[2]},p[3]}, x, row, e.what());
                    throw;
                }
            }
            if (y < window.y1 || y >= window.y2 || x < window.x1 || x >= window.x2) continue;
            auto* dst = output.address(x,y);
            std::memcpy(dst,out.data(),3*sizeof(float));
            std::memmove(dst+3*sizeof(float),p.data()+3,sizeof(float));
        }
    }
    return true;
}

template<class Abort>
bool renderNegative(Buffer source, Buffer output, OfxRectI window, const FilmBaseState& base,
                    Rectangle picture, const ReconstructionSettings& settings,
                    const NegativeResponse& response, Abort abort)
{
    return renderNegative(source,output,window,base,picture,settings,response,base.geometry,abort);
}

} // namespace cineprint
