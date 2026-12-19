// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#else
#include <unistd.h>
#endif

namespace action_cache {
namespace fs=std::filesystem;
inline fs::path current;

inline void selectDirectory(const fs::path& path) {
#ifdef _WIN32
    if (!SetEnvironmentVariableW(L"FILMKORN_CORRECTION_DIRECTORY",path.c_str()))
#else
    if (setenv("FILMKORN_CORRECTION_DIRECTORY",path.c_str(),1)!=0)
#endif
        throw std::runtime_error("Cannot isolate the test cache");
    current=path;
}

class Scratch {
public:
    Scratch()=default;
    Scratch(const Scratch&)=delete;
    Scratch& operator=(const Scratch&)=delete;
    void create() {
        auto parent=fs::temp_directory_path();
#ifdef _WIN32
        std::random_device random;
        for (int attempt=0;attempt<16;++attempt) {
            const auto candidate=parent/("filmkorn-action-"+std::to_string(random()));
            if (!fs::create_directory(candidate)) continue;
            root_=candidate;
            // Let the same code as a first capture create the private leaf.
            selectDirectory(root_/fs::u8path(u8"Korrektur für 東京"));
            return;
        }
        throw std::runtime_error("Cannot reserve a temporary directory for the action test");
#else
        auto scratch=(parent/"filmkorn-action-XXXXXX").string();
        if (!mkdtemp(scratch.data())) throw std::runtime_error("Cannot create the test cache");
        root_=scratch;
        selectDirectory(root_);
#endif
    }
    ~Scratch() {
        std::error_code ec;
        if (!root_.empty()) fs::remove_all(root_,ec);
    }
private:
    fs::path root_;
};

#ifdef _WIN32
inline std::vector<BYTE> permissions(const fs::path& path) {
    DWORD size=0;
    GetFileSecurityW(path.c_str(),DACL_SECURITY_INFORMATION,nullptr,0,&size);
    std::vector<BYTE> data(size);
    if (!GetFileSecurityW(path.c_str(),DACL_SECURITY_INFORMATION,data.data(),size,&size))
        throw std::runtime_error("Cannot inspect the test directory permissions");
    return data;
}
inline void makeShared(const fs::path& path) {
    PSECURITY_DESCRIPTOR descriptor=nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;FA;;;OW)(A;;FR;;;WD)",SDDL_REVISION_1,&descriptor,nullptr))
        throw std::runtime_error("Cannot prepare the test directory permissions");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES),descriptor,FALSE};
    const bool created=CreateDirectoryW(path.c_str(),&security)!=0;
    LocalFree(descriptor);
    if (!created) throw std::runtime_error("Cannot create the shared test directory");
}
#else
inline fs::perms permissions(const fs::path& path) { return fs::status(path).permissions(); }
inline void makeShared(const fs::path& path) {
    fs::create_directory(path);
    fs::permissions(path,fs::perms::all);
}
#endif
}
