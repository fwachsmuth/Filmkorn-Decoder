// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "flat_render.hpp"
#include "negative_render.hpp"
#include "ofx_module.hpp"
#include <ofxImageEffect.h>
#include <algorithm>
#include <iostream>

using namespace cineprint;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Call>
void rejects(Call call, const std::string& reason)
{
    try {
        call();
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find(reason) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("expected rejection: " + reason);
}

void bundle(const char* binary)
{
    OfxModule module(binary);
    const auto* plugin=module.plugin();
    require(plugin && std::string_view(plugin->pluginIdentifier) == "org.cineprint.negative"
            && std::string_view(plugin->pluginApi) == kOfxImageEffectPluginApi
            && plugin->mainEntry && plugin->setHost, "wrong Negative descriptor");
}

struct Frame {
    const Geometry g;
    const int pitch;
    std::vector<float> data;

    explicit Frame(Geometry geometry) : g(geometry), pitch(g.width*4+8), data(pitch*g.height) {}
    Buffer buffer() { return {data.data()+(g.height-1)*pitch,{0,0,g.width,g.height},-pitch*4}; }
    float* at(int x, int row) { return reinterpret_cast<float*>(buffer().address(x,g.height-1-row)); }
    void put(int x, int row, RGB rgb, float alpha)
    {
        auto* p = at(x,row);
        std::copy(rgb.begin(),rgb.end(),p);
        p[3] = alpha;
    }
};

struct Error {
    double squared = 0, peak = 0;
    int count = 0;

    void add(float actual, double expected)
    {
        require(std::isfinite(actual), "nonfinite result");
        const double difference = std::abs(double(actual)-expected);
        squared += difference*difference;
        peak = std::max(peak,difference);
        ++count;
    }

    void check(const char* name, double limit) const
    {
        std::cout << name << " RMS absolute " << std::sqrt(squared/count) << ", peak " << peak
                  << " over " << count << " channel samples\n";
        require(peak <= limit, "independent analytic result exceeded limit");
    }
};

constexpr auto noAbort = [] { return false; };
constexpr Geometry geometry{0,0,9,7};
constexpr Rectangle picture{1,2,8,6};
constexpr RGB anchor{.75f,.5f,.25f};
constexpr std::array<double,3> gammas{.5, .75, 1.25};
constexpr std::array<double,3> scales{.5, 1.25, 2};

NegativeResponse response(FilmCurve model)
{
    NegativeResponse r;
    r.model = model;
    for (int c = 0; c < 3; ++c) r.color[c] = {float(gammas[c]),float(scales[c]),0};
    return r;
}

bool inside(int x, int row, Rectangle r)
{
    return x >= r.left && x < r.right && row >= r.top && row < r.bottom;
}

void native()
{
    const auto settings = scannerInput(ScannerInputPreset::Native,"asymmetric orange fixture");
    Frame reference(geometry), negative(geometry), intervening(geometry), output(geometry), split(geometry);
    const Rectangle region{2,1,6,3};
    auto full = negative.buffer().bounds;
    const float nan = std::numeric_limits<float>::quiet_NaN();

    for (int row = 0; row < geometry.height; ++row) {
        for (int x = 0; x < geometry.width; ++x) {
            reference.put(x,row,inside(x,row,region) ? anchor : RGB{nan,0,-1},1);
            negative.put(x,row,{nan,0,-1},.125f*row);
            intervening.put(x,row,anchor,1);
        }
    }
    // A strict-positive outlier and opposite raster edges test median and top-left selection.
    reference.put(2,1,{2,3,4},1);
    const auto measured = measureBaseRegion(reference.buffer(),geometry,region,settings);
    require(measured == anchor,"film base is not the selected per-channel median");
    const FilmBaseState base{geometry,measured,filmBaseInputKey(settings),region,62.5};
    const auto serialized = encodeFilmBase(base);
    const auto locked = decodeFilmBase(serialized);
    require(encodeFilmBase(locked) == serialized && locked.geometry == geometry && locked.rgb == anchor
            && locked.measured && locked.measurementTime == 62.5, "measurement state changed in storage");
    const auto number = decodeFilmBase(encodeFilmBase({geometry,anchor,base.inputKey,{},0}));
    require(!number.measured && number.inputKey == locked.inputKey && number.rgb == locked.rgb,
            "numeric calibration round trip changed its values");
    rejects([&] { decodeFilmBase(serialized.substr(0,serialized.size()-1)); }, "measurement");
    rejects([&] { encodeFilmBase({geometry,{0,.5f,.25f},base.inputKey,{},0}); }, "strictly positive");
    reference.put(5,2,{0,.5f,.25f},1);
    rejects([&] { measureBaseRegion(reference.buffer(),geometry,region,settings); }, "invalid film-base sample");
    rejects([&] { measureBaseRegion(reference.buffer(),geometry,{1,2,1,3},settings); }, "valid film-base rectangle");
    auto tile = negative.buffer();
    --tile.bounds.y2;
    rejects([&] { measureBaseRegion(tile,geometry,region,settings); }, "complete Source raster");

    for (FilmCurve model : {FilmCurve::StraightLine, FilmCurve::CalibratedToe}) {
        const auto curve = response(model);
        const auto exposure = [&](int x, int row, int c) {
            const double steps[] = {-0.21, 0, .35, 1, 2.8, 3.125, 7};
            const double level = steps[(x-1+c)%7];
            if (model == FilmCurve::StraightLine && level <= 0) return .125;
            return level*(1+.25*(row-2));
        };
        for (int row = picture.top; row < picture.bottom; ++row) {
            for (int x = picture.left; x < picture.right; ++x) {
                RGB rgb;
                for (int c = 0; c < 3; ++c) {
                    const double offset = model == FilmCurve::CalibratedToe ? 1 : 0;
                    rgb[c] = float(anchor[c]*std::pow(offset+exposure(x,row,c),-gammas[c]));
                }
                negative.put(x,row,rgb,.125f*row);
            }
        }
        negative.at(1,2)[3] = -0.0f;
        renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,curve,noAbort);
        renderNegative(negative.buffer(),split.buffer(),{0,0,9,2},number,picture,settings,curve,noAbort);
        renderNegative(negative.buffer(),split.buffer(),{0,2,9,7},number,picture,settings,curve,noAbort);
        require(split.data == output.data, "render windows or measured/numeric base changed output");
        renderNegative(intervening.buffer(),split.buffer(),full,locked,picture,settings,curve,noAbort);
        renderNegative(negative.buffer(),split.buffer(),full,locked,picture,settings,curve,noAbort);
        require(split.data == output.data, "render order or rejected measurement changed the lock");
        Error error;
        for (int row = 0; row < geometry.height; ++row) {
            for (int x = 0; x < geometry.width; ++x) {
                const auto* out = output.at(x,row);
                require(std::memcmp(out+3,negative.at(x,row)+3,sizeof(float)) == 0,"alpha bits changed");
                for (int c = 0; c < 3; ++c) {
                    if (inside(x,row,picture)) error.add(out[c],scales[c]*exposure(x,row,c));
                    else require(out[c] == 0,"holder pixel was not masked");
                }
            }
        }
        if (model == FilmCurve::CalibratedToe) {
            require(output.at(1,2)[0] < 0 && output.at(2,2)[0] == 0 && output.at(7,2)[0] > 1,
                    "toe signed, exact base, or HDR behavior changed");
            error.check("Orange mask, signed toe", 4e-6);
        } else error.check("Orange mask, color straight line", 4e-6);
    }

    auto mono = response(FilmCurve::StraightLine);
    mono.monochrome = ChannelCurve{.5f,1.25f,.125f};
    mono.weights = {1,2,1};
    const RGB ratios{.125f,.5f,1};
    const double expected = 1.25 / std::sqrt(double(ratios[0])*ratios[1]*ratios[1]*ratios[2]);
    for (int row = picture.top; row < picture.bottom; ++row)
        for (int x = picture.left; x < picture.right; ++x)
            negative.put(x,row,{anchor[0]*ratios[0],anchor[1]*ratios[1],anchor[2]*ratios[2]},.625f);
    renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,mono,noAbort);
    Error monoError;
    for (int row = picture.top; row < picture.bottom; ++row)
        for (int x = picture.left; x < picture.right; ++x)
            for (int c = 0; c < 3; ++c) monoError.add(output.at(x,row)[c],expected);
    monoError.check("Monochrome, weighted density at inclusive floor", 1e-6);
    require(!renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,mono,
                            [] { return true; }),"render did not abort");
    auto below = ratios[0]*anchor[0];
    negative.at(1,5)[0] = std::nextafter(below,0.0f);
    rejects([&] { renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,mono,noAbort); },
            "picture pixel (1,5) clipped or invalid negative transmission");
    negative.at(1,5)[0] = nan;
    rejects([&] { renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,mono,noAbort); },
            "picture pixel (1,5)");
    negative.at(1,5)[0] = std::numeric_limits<float>::min();
    mono.monochrome->minimumTransmission = 0;
    mono.monochrome->gamma = .05f;
    rejects([&] { renderNegative(negative.buffer(),output.buffer(),full,locked,picture,settings,mono,noAbort); },
            "range");
    rejects([&] { renderNegative(tile,output.buffer(),{0,0,9,6},locked,picture,settings,mono,noAbort); },
            "matching full buffers");
}

void chained()
{
    const auto raw = scannerInput(ScannerInputPreset::Custom,"coded fixture",
                                  ".5 subtract .125 .25 .5 matrix 2 -1 0 0 1 0 0 0 .5");
    const auto preset = scannerInput(ScannerInputPreset::FilmkornTechnicalV1,"coded fixture");
    const auto technical = ScannerSignalReconstruction(preset).reconstruct({{1,2,4},1},preset.decodedSource);
    require(technical.pixel().rgb == RGB{.23185391f,2*.23185391f,4*.23185391f},
            "technical preset changed reconstruction");
    Frame decodedBase(geometry), decodedSample(geometry), decodedReference(geometry);
    Frame flatBase(geometry), flatSample(geometry), output(geometry);
    auto full = output.buffer().bounds;
    const auto encode = [](RGB scanner) {
        // Independent forward transform: O + A times S divided by scale.
        return RGB{.125f+scanner[0]+scanner[1],.25f+2*scanner[1],.5f+4*scanner[2]};
    };
    for (int row = 0; row < geometry.height; ++row) for (int x = 0; x < geometry.width; ++x) {
        const float illumination = 1 + .03125f*x + .0625f*row;
        RGB base, sample;
        for (int c=0; c<3; ++c) {
            base[c] = illumination*anchor[c];
            sample[c] = base[c]*.5f;
        }
        decodedBase.put(x,row,encode(base),1);
        decodedSample.put(x,row,encode(sample),.375f);
        decodedReference.put(x,row,encode({.25f*illumination,.375f*illumination,.5f*illumination}),1);
    }
    const Rectangle capture{0,0,geometry.width,geometry.height};
    const Rectangle spot{3,4,4,5};
    const auto measured = measureBaseRegion(decodedBase.buffer(),geometry,spot,raw);
    require(measured == RGB{anchor[0]*1.34375f,anchor[1]*1.34375f,anchor[2]*1.34375f},
            "decoded offsets, matrix and scale did not recover the known film base");
    const FilmBaseState lock{geometry,measured,filmBaseInputKey(raw),spot,0};
    const auto curve = response(FilmCurve::StraightLine);
    renderNegative(decodedSample.buffer(),output.buffer(),full,lock,spot,raw,curve,noAbort);
    Error independent, upstream;
    for (int c=0; c<3; ++c) independent.add(output.at(3,4)[c],scales[c]*std::pow(2,1/gammas[c]));
    independent.check("Standalone offset, inverse and signal scale", 1e-6);

    const FlatProfileConfig config{"Coded flat","Coded fixture","Analytic",
                                   geometry,capture,raw};
    const auto map = calibrateFlat(config,decodedReference.buffer());
    const auto profile = parseFlatProfile(makeFlatProfile(config,map));
    for (auto mode : {FlatMode::FullRGB,FlatMode::BrightnessOnly,FlatMode::Bypass}) {
        renderFlat(profile,mode,decodedBase.buffer(),flatBase.buffer(),full,noAbort);
        renderFlat(profile,mode,decodedSample.buffer(),flatSample.buffer(),full,noAbort);
        const auto after = scannerInput(ScannerInputPreset::AfterFlatField,"coded fixture",{},profile.identity,mode);
        const auto correctedBase = measureBaseRegion(flatBase.buffer(),geometry,spot,after);
        const auto* fromUpstream = flatBase.at(3,4);
        require(correctedBase == RGB{fromUpstream[0],fromUpstream[1],fromUpstream[2]},
                "negative reapplied upstream reconstruction while measuring");
        const FilmBaseState snapshot{geometry,correctedBase,filmBaseInputKey(after),spot,0};
        renderNegative(flatSample.buffer(),output.buffer(),full,snapshot,spot,after,curve,noAbort);
        for (int c=0; c<3; ++c) upstream.add(output.at(3,4)[c],scales[c]*std::pow(2,1/gammas[c]));
        require(output.at(3,4)[3] == .375f,"chaining changed alpha");
        for (const auto& changed :
            {raw,scannerInput(ScannerInputPreset::AfterFlatField,"coded fixture",{},std::string(64,'0'),mode),
             scannerInput(ScannerInputPreset::AfterFlatField,"coded fixture",{},profile.identity,
                          mode == FlatMode::Bypass ? FlatMode::FullRGB : FlatMode::Bypass)}) {
            rejects([&] { renderNegative(flatSample.buffer(),output.buffer(),full,snapshot,spot,changed,curve,noAbort); },
                    "input or upstream flat profile and mode changed");
        }
    }
    upstream.check("Chained flat reconstruction, all three modes", 1e-6);
}

void phaseFiveContracts()
{
    require(normalizationFromStops(-3) == .125f && normalizationFromStops(0) == 1.f
            && normalizationFromStops(1) == 2.f, "integer stop mapping changed");
    Error stopsError;
    for (double stops : {-5.75,-.25,.25,3.125})
        stopsError.add(normalizationFromStops(stops),std::pow(2.,stops));
    stopsError.check("Fixed normalization, stop mapping", 4e-7);
    rejects([] { normalizationFromStops(33); }, "within -32");
    rejects([] { normalizationFromStops(std::numeric_limits<double>::quiet_NaN()); }, "within -32");
    const auto id = std::string(64,'a');
    const auto imported = decodeUpstreamFlatBinding(id+" 4056 3040");
    require(imported.identity == id && imported.geometry == Geometry{0,0,4056,3040}, "invalid decoded .cpf binding");
    rejects([&] { decodeUpstreamFlatBinding(id+" 0 3040"); }, "upstream Flat Field binding");
    rejects([&] { decodeUpstreamFlatBinding(id+" 4056 3040 extra"); }, "upstream Flat Field binding");
    rejects([&] { decodeUpstreamFlatBinding("sha 4056 3040"); }, "upstream Flat Field binding");


}

void scaledPreview()
{
    const Geometry capture{0,0,512,256}, raster{0,0,184,92};
    const Rectangle mask{32,32,480,224}, expectedMask{12,12,172,80};
    const auto settings = scannerInput(ScannerInputPreset::Native,"scaled preview fixture");
    const FilmBaseState base{capture,anchor,filmBaseInputKey(settings),{},0};
    NegativeResponse curve;
    curve.model = FilmCurve::CalibratedToe;
    curve.color.fill(ChannelCurve{1,.125f,0});
    Frame input(raster),output(raster);
    for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x) {
        RGB rgb{};
        if (inside(x,y,expectedMask))
            for (int c=0;c<3;++c) rgb[c] = anchor[c]*(x < 92 ? 2 : .0625f);
        input.put(x,y,rgb,.5f);
    }
    renderNegative(input.buffer(),output.buffer(),input.buffer().bounds,base,mask,settings,curve,raster,noAbort);
    Error errors;
    for (int y=0;y<raster.height;++y) for (int x=0;x<raster.width;++x) {
        const double expected = !inside(x,y,expectedMask) ? 0 : x < 92 ? -.0625 : 1.875;
        for (int c=0;c<3;++c) errors.add(output.at(x,y)[c],expected);
        require(output.at(x,y)[3] == .5f,"preview changed alpha");
    }
    errors.check("Scaled signed toe and inward picture bounds",1e-6);
}

} // namespace

int main(int argc, char** argv)
{
    try {
        require(argc == 2, "expected bundle binary");
        bundle(argv[1]);
        native();
        chained();
        phaseFiveContracts();
        scaledPreview();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
