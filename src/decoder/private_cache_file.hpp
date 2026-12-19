// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace cineprint::cache_file {
// These operations are only for optional per-user reuse. CPF import/export
// uses the explicitly selected project file, with its own path contract.
#ifdef _WIN32
std::filesystem::path userDirectory();
#else
// The caller owns the open descriptor. Validate the handle before reading.
std::string readOpenedCandidate(int fd);
#endif
bool available(const std::filesystem::path&);
std::string read(const std::filesystem::path&);
void replace(const std::filesystem::path&,std::string_view);
void forget(const std::filesystem::path&);
}
