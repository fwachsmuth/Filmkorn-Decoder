// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "cineprint.hpp"
#include <locale>
#include <sstream>
#include <stdexcept>

namespace cineprint {

enum class ScannerInputPreset { Native, FilmkornTechnicalV1, Custom, AfterFlatField };

inline constexpr const char* scannerInputLabels[]{"Native linear scanner RGB", "Filmkorn Technical RGB v1",
                                                  "Custom verified linear decode", "After Filmkorn Flat Field"};

inline std::string scannerSetupName(ScannerInputPreset preset, const std::string& label)
{
    const int index = int(preset);
    if (index < 0 || index >= 4) throw std::invalid_argument("unknown scanner preset");
    if (label.size() > 400 || label.find_first_of("\r\n") != std::string::npos)
        throw std::invalid_argument("enter a scanner label on one line, up to 400 characters");
    if (!label.empty()) return label;
    if (preset == ScannerInputPreset::Custom) throw std::invalid_argument("name the custom scanner setup");
    // The original default is part of the persisted film-base input key.
    if (preset == ScannerInputPreset::AfterFlatField) return "After CinePrint Flat Field";
    return scannerInputLabels[index];
}

inline const char* flatModeName(FlatMode mode)
{
    switch (mode) {
    case FlatMode::FullRGB: return "Full RGB";
    case FlatMode::BrightnessOnly: return "Brightness only";
    case FlatMode::Bypass: return "Spatial bypass";
    }
    throw std::invalid_argument("unknown upstream flat mode");
}

inline ReconstructionSettings scannerInput(ScannerInputPreset preset, const std::string& setup,
                                           const std::string& custom = {}, const std::string& flatId = {},
                                           FlatMode flatMode = FlatMode::Bypass)
{
    ReconstructionSettings s;
    s.scannerDomain = {setup, "scanner RGB", "normalized scanner signal", setup};
    s.blackLevel = BlackLevel::RemovedUpstream;
    switch (preset) {
    case ScannerInputPreset::Native:
        s.decodedSource = "Verified native linear scanner RGB";
        break;
    case ScannerInputPreset::FilmkornTechnicalV1:
        s.decodedSource = "Filmkorn Technical RGB v1 / Resolve linear Rec.709 / As Shot / +1 EV";
        s.scale = 0.23185391f;
        break;
    case ScannerInputPreset::Custom: {
        s.decodedSource = "Custom verified linear decode / " + setup;
        std::string black, inverse;
        std::istringstream in(custom);
        in.imbue(std::locale::classic());
        if (!(in >> s.scale >> black >> s.decodedBlack[0] >> s.decodedBlack[1] >> s.decodedBlack[2] >> inverse))
            throw std::invalid_argument("custom reconstruction requires scale, black policy, RGB offsets and inverse");
        if (black == "subtract") s.blackLevel = BlackLevel::SubtractDecodedOffset;
        else if (black != "upstream") throw std::invalid_argument("black policy must be upstream or subtract");
        if (inverse == "matrix") {
            s.inverse.emplace();
            for (auto& row : *s.inverse) for (float& v : row) {
                if (!(in >> v)) throw std::invalid_argument("expected nine row-major inverse coefficients");
            }
        } else if (inverse != "identity") {
            throw std::invalid_argument("inverse must be identity or matrix");
        }
        if (!(in >> std::ws).eof()) throw std::invalid_argument("unexpected custom reconstruction tokens");
        break;
    }
    case ScannerInputPreset::AfterFlatField:
        if (flatId.size() != 64 || flatId.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw std::invalid_argument("enter the upstream Flat Field profile SHA-256");
        s.decodedSource = "Reconstructed by Flat Field / " + flatId + " / " + flatModeName(flatMode);
        s.scannerDomain.gainExposureConvention += " / " + s.decodedSource;
        break;
    default:
        throw std::invalid_argument("unknown scanner reconstruction preset");
    }
    return s;
}

} // namespace cineprint
