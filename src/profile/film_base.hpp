// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "raster.hpp"
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>

namespace cineprint {

struct FilmBaseState {
    Geometry geometry{};
    RGB rgb{};
    std::string inputKey;
    std::optional<Rectangle> measured;
    double measurementTime = 0;
};

struct UpstreamFlatBinding {
    std::string identity;
    Geometry geometry;
};

inline UpstreamFlatBinding decodeUpstreamFlatBinding(const std::string& text)
{
    UpstreamFlatBinding binding{};
    std::istringstream input(text);
    input.imbue(std::locale::classic());
    if (!(input >> binding.identity >> binding.geometry.width >> binding.geometry.height)
        || !(input >> std::ws).eof()
        || binding.identity.size() != 64
        || binding.identity.find_first_not_of("0123456789abcdef") != std::string::npos
        || !supportedRaster(binding.geometry))
        throw std::invalid_argument("invalid embedded upstream Flat Field binding. Import the profile again");
    return binding;
}

inline float normalizationFromStops(double stops)
{
    if (!std::isfinite(stops) || stops < -32 || stops > 32)
        throw std::invalid_argument("roll normalization must be within -32 to +32 stops");
    return static_cast<float>(std::exp2(stops));
}

inline std::string filmBaseInputKey(const ReconstructionSettings& s)
{
    std::ostringstream key;
    key.imbue(std::locale::classic());
    key << std::setprecision(std::numeric_limits<float>::max_digits10);
    key << std::quoted(s.decodedSource) << ' ' << std::quoted(s.scannerDomain.scannerSetup)
        << ' ' << std::quoted(s.scannerDomain.channelBasis) << ' ' << std::quoted(s.scannerDomain.units)
        << ' ' << std::quoted(s.scannerDomain.gainExposureConvention) << ' '
        << int(s.blackLevel) << ' ' << s.scale;
    for (float v : s.decodedBlack) key << ' ' << v;
    key << ' ' << bool(s.inverse);
    if (s.inverse) {
        for (const auto& row : *s.inverse) for (float v : row) key << ' ' << v;
    }
    return key.str();
}

inline void validateFilmBaseState(const FilmBaseState& state)
{
    if (!supportedRaster(state.geometry) || state.inputKey.empty() || !std::isfinite(state.measurementTime)
        || (state.measured && !withinCapture(*state.measured, state.geometry))) {
        throw std::invalid_argument("invalid embedded film-base geometry or input contract");
    }
    for (float v : state.rgb) {
        if (!std::isfinite(v) || v <= 0)
            throw std::invalid_argument("film-base RGB must be finite and strictly positive");
    }
}

inline std::string encodeFilmBase(const FilmBaseState& state)
{
    validateFilmBaseState(state);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    out << "CINEPRINT_BASE_1 " << state.geometry.width << ' ' << state.geometry.height
        << ' ' << state.rgb[0] << ' ' << state.rgb[1] << ' ' << state.rgb[2]
        << ' ' << bool(state.measured) << ' ' << std::quoted(state.inputKey);
    if (state.measured) {
        const auto r = *state.measured;
        out << ' ' << state.measurementTime << ' ' << r.left << ' ' << r.top << ' ' << r.right << ' ' << r.bottom;
    }
    return out.str();
}

inline FilmBaseState decodeFilmBase(const std::string& text)
{
    if (text.size() > 8192) throw std::invalid_argument("oversized embedded film base");
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    FilmBaseState state;
    std::string version;
    bool measured;
    if (!(in >> version >> state.geometry.width >> state.geometry.height >> state.rgb[0] >> state.rgb[1]
          >> state.rgb[2] >> measured >> std::quoted(state.inputKey)) || version != "CINEPRINT_BASE_1")
        throw std::invalid_argument("unreadable embedded film base");
    if (measured) {
        Rectangle r{};
        if (!(in >> state.measurementTime >> r.left >> r.top >> r.right >> r.bottom))
            throw std::invalid_argument("unreadable film-base measurement");
        state.measured = r;
    }
    if (!(in >> std::ws).eof()) throw std::invalid_argument("unexpected embedded film-base data");
    validateFilmBaseState(state);
    return state;
}

} // namespace cineprint
