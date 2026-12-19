// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "film_base.hpp"
#include "scanner_input.hpp"
#include <iostream>

using namespace cineprint;

void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

int main()
try {
    const auto id = std::string(64,'a');
    const RGB anchor{.75f,.5f,.25f};
    // A literal Phase 4 project payload must still match its original preset
    // keys. Renaming a UI option or making a label optional must not rebind it.
    const auto old = decodeFilmBase(
        R"(CINEPRINT_BASE_1 512 256 0.75 0.5 0.25 1 "\"Verified native linear scanner RGB\" \"Synthetic Phase 4\" \"scanner RGB\" \"normalized scanner signal\" \"Synthetic Phase 4\" 1 1 0 0 0 0" 157 64 64 192 128)");
    const auto settings = scannerInput(ScannerInputPreset::Native,scannerSetupName(ScannerInputPreset::Native,"Synthetic Phase 4"));
    require(old.inputKey == filmBaseInputKey(settings) && old.rgb == anchor,"legacy project identity drifted");
    require(!scannerSetupName(ScannerInputPreset::FilmkornTechnicalV1,{}).empty(),"unnamed fixed preset cannot be used");

    // Payload captured from the Phase 5 build using the default upstream preset.
    const std::string phaseFive =
        R"(CINEPRINT_BASE_1 512 256 0.75 0.5 0.25 1 "\"Reconstructed by Flat Field / aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa / Full RGB\" \"After CinePrint Flat Field\" \"scanner RGB\" \"normalized scanner signal\" \"After CinePrint Flat Field / Reconstructed by Flat Field / aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa / Full RGB\" 1 1 0 0 0 0" 157 64 64 192 128)";
    const auto legacyUpstream = decodeFilmBase(phaseFive);
    const auto preset = ScannerInputPreset::AfterFlatField;
    const auto upstream = scannerInput(preset,scannerSetupName(preset,{}),{},id,FlatMode::FullRGB);
    require(std::string_view(scannerInputLabels[int(preset)]) == "After Filmkorn Flat Field"
            && legacyUpstream.inputKey == filmBaseInputKey(upstream)
            && encodeFilmBase(legacyUpstream) == phaseFive, "upstream preset rebrand changed the saved calibration");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
