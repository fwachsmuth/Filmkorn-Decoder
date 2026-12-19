// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "calibration_record.hpp"
#include <filesystem>

namespace cineprint {
// Only an explicit operator action can import a previous correction.
// The storage root is injected for portable tests and isolated host trials.
class PreviousCorrection {
public:
    explicit PreviousCorrection(std::filesystem::path directory) : root_(std::move(directory)) {}
    static PreviousCorrection forUser();
    bool available(const CalibrationRecord&) const;
    CalibrationRecord reuse(const CalibrationRecord&,const FilmReread& reread={}) const;
    void remember(const CalibrationRecord&) const;
    void forget(const CalibrationRecord&) const;
    bool available(const DecoderInput&,std::string* diagnostic=nullptr) const;
    std::string storageDiagnostic(std::string_view cause) const;
    std::string read(const DecoderInput&) const;
    void remember(const DecoderInput&,std::string_view cpf) const;
    void forget(const DecoderInput&) const;
    bool whiteAvailable(const DecoderInput&) const;
    ScannerWhite readWhite(const DecoderInput&) const;
    void rememberWhite(const DecoderInput&,const ScannerWhite&) const;
    void forgetWhite(const DecoderInput&) const;
private:
    std::filesystem::path root_;
    std::filesystem::path path(const CalibrationRecord&) const;
    std::filesystem::path path(const DecoderInput&) const;
};
}
