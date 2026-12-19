// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "previous_correction.hpp"
#include <cstdlib>
#include "private_cache_file.hpp"

namespace cineprint {
namespace fs=std::filesystem;
namespace {
void requireCompatible(const DecoderInput& input,std::string_view cpf)
{
    const auto config=parseFlatProfile(cpf).config;
    if (!(input.capture==config.geometry) ||
        filmBaseInputKey(input.reconstruction)!=filmBaseInputKey(config.reconstruction))
        throw std::invalid_argument("Previous correction has a different scanner setup.");
}
}

PreviousCorrection PreviousCorrection::forUser()
{
#ifdef _WIN32
    return PreviousCorrection(cache_file::userDirectory());
#else
    if (const auto* overridePath=std::getenv("FILMKORN_CORRECTION_DIRECTORY")) {
        fs::path directory(overridePath);
        return PreviousCorrection(directory.is_absolute() ? directory : fs::path{});
    }
    fs::path directory;
#if defined(__APPLE__)
    if (const auto* p=std::getenv("HOME")) directory=fs::path(p)/"Library/Application Support";
#else
    if (const auto* p=std::getenv("XDG_DATA_HOME")) directory=p;
    if (!directory.is_absolute())
        if (const auto* p=std::getenv("HOME")) directory=fs::path(p)/".local/share";
#endif
    return PreviousCorrection(directory.is_absolute() ? directory/"Filmkorn Decoder"/"Scanner corrections" : fs::path{});
#endif
}

fs::path PreviousCorrection::path(const CalibrationRecord& record) const
{
    if (root_.empty()) throw std::runtime_error("User correction storage is unavailable.");
    return root_/(record.dependency(ReferenceRole::Gate)+".fkc");
}

bool PreviousCorrection::available(const CalibrationRecord& record) const
{
    try { return cache_file::available(path(record)); }
    catch (const std::exception&) { return false; }
}

CalibrationRecord PreviousCorrection::reuse(const CalibrationRecord& record,const FilmReread& reread) const
{
    return record.withCorrection(cache_file::read(path(record)),reread);
}

static CalibrationRecord customLookup(const CalibrationRecord& record)
{
    auto lookup=CalibrationRecord::select(record.signal);
    lookup.frame.mode=record.frame.mode;
    return lookup;
}

void PreviousCorrection::remember(const CalibrationRecord& record) const
{
    auto bytes=record.correction();
    cache_file::replace(path(record),bytes);
    // Keep each measured aspect. An unframed Custom setup can explicitly
    // request the most recent correction saved under its setup name.
    if (record.signal.kind==ScannerKind::Custom)
        cache_file::replace(path(customLookup(record)),bytes);
}

void PreviousCorrection::forget(const CalibrationRecord& record) const
{
    auto target=path(record);
    if (record.frame.source==FrameSource::Unresolved) target=path(reuse(customLookup(record)));
    if (record.signal.kind==ScannerKind::Custom) {
        const auto lookup=customLookup(record);
        if (available(lookup) && path(reuse(lookup))==target) cache_file::forget(path(lookup));
    }
    cache_file::forget(target);
}

fs::path PreviousCorrection::path(const DecoderInput& input) const
{
    if (root_.empty()) throw std::runtime_error("User correction storage is unavailable.");
    const auto key=std::to_string(int(input.acquisition))+" "+std::to_string(input.capture.width)+" "+
        std::to_string(input.capture.height)+" "+filmBaseInputKey(input.reconstruction);
    return root_/(contentDigest(key)+".cpf");
}

bool PreviousCorrection::whiteAvailable(const DecoderInput& input) const
{
    try { return cache_file::available(path(input).replace_extension(".wb")); }
    catch (const std::exception&) { return false; }
}

ScannerWhite PreviousCorrection::readWhite(const DecoderInput& input) const
{
    return ScannerWhite::deserialize(cache_file::read(path(input).replace_extension(".wb")));
}

void PreviousCorrection::rememberWhite(const DecoderInput& input,const ScannerWhite& white) const
{
    const auto target=path(input).replace_extension(".wb");
    if (white.scannerKey!=target.stem().string()) throw std::invalid_argument("Different white reference setup.");
    cache_file::replace(target,white.serialize());
}

void PreviousCorrection::forgetWhite(const DecoderInput& input) const
{
    cache_file::forget(path(input).replace_extension(".wb"));
}

std::string PreviousCorrection::storageDiagnostic(std::string_view cause) const
{
    const std::string location=root_.empty() ? "(no absolute per-user directory)" : root_.u8string();
    return "Previous correction storage: "+location+". "+std::string(cause)+
        " Project-local correction remains usable. To remember a new capture, start Resolve with "
        "FILMKORN_CORRECTION_DIRECTORY set to a fresh private directory and capture an empty gate.";
}

bool PreviousCorrection::available(const DecoderInput& input,std::string* diagnostic) const
{
    if (diagnostic) diagnostic->clear();
    try { return cache_file::available(path(input)); }
    catch (const std::system_error& e) {
        if (diagnostic && e.code()!=std::errc::no_such_file_or_directory) *diagnostic=storageDiagnostic(e.what());
    } catch (const std::exception& e) {
        if (diagnostic) *diagnostic=storageDiagnostic(e.what());
    }
    return false;
}

std::string PreviousCorrection::read(const DecoderInput& input) const
{
    auto cpf=cache_file::read(path(input));
    requireCompatible(input,cpf);
    return cpf;
}

void PreviousCorrection::remember(const DecoderInput& input,std::string_view cpf) const
{
    requireCompatible(input,cpf);
    cache_file::replace(path(input),cpf);
}

void PreviousCorrection::forget(const DecoderInput& input) const
{
    cache_file::forget(path(input));
}
}
