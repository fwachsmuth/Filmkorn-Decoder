// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include "cineprint.hpp"
#include <filesystem>
#include <iosfwd>

namespace cineprint {

inline constexpr std::size_t maxFlatProfileBytes = 512 * 512 * 16 + 8192;

struct FlatProfileConfig {
    std::string name;
    std::string acquisition;
    std::string clippingEvidence;
    Geometry geometry{};
    Rectangle region{};
    ReconstructionSettings reconstruction;
};

struct FlatProfile {
    FlatProfileConfig config;
    std::string identity;
    ScannerSignalReconstruction reconstruction;
    FlatField flat;
};

std::string contentDigest(std::string_view bytes);
FlatProfileConfig readFlatConfig(std::istream& in);
std::string makeFlatProfile(const FlatProfileConfig& config, const FlatField& flat);
FlatProfile parseFlatProfile(std::string_view bytes, std::string_view expected = {});
std::string readFlatProfileFile(const std::filesystem::path& path);
FlatProfile loadFlatProfile(const std::filesystem::path& path, std::string_view expected = {});
void saveNewFlatProfile(const std::filesystem::path& path, std::string_view bytes);
std::string encodeFlatState(std::string_view bytes);
std::string decodeHexState(std::string_view text, std::size_t limit);
std::string decodeFlatState(std::string_view text);
void describeFlatProfile(std::ostream& out, const FlatProfile& profile);

} // namespace cineprint
