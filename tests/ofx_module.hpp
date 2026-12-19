// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once

#include <ofxCore.h>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

class OfxModule {
public:
    explicit OfxModule(const std::filesystem::path& path) {
#ifdef _WIN32
        handle_=LoadLibraryW(std::filesystem::absolute(path).c_str());
        if (!handle_) throw std::system_error(GetLastError(),std::system_category(),"Load OFX module");
#else
        handle_=dlopen(path.c_str(),RTLD_NOW | RTLD_LOCAL);
        if (!handle_) throw std::runtime_error(dlerror());
#endif
    }
    OfxModule(const OfxModule&)=delete;
    OfxModule& operator=(const OfxModule&)=delete;
    ~OfxModule() {
#ifdef _WIN32
        FreeLibrary(handle_);
#else
        dlclose(handle_);
#endif
    }

    OfxPlugin* plugin() const {
        auto count=entry<int (*)()>("OfxGetNumberOfPlugins");
        auto get=entry<OfxPlugin* (*)(int)>("OfxGetPlugin");
        if (count()!=1) throw std::runtime_error("Expected one effect per bundle");
        auto* result=get(0);
        if (!result || !result->pluginIdentifier || !result->pluginApi ||
            !result->setHost || !result->mainEntry)
            throw std::runtime_error("Incomplete OFX descriptor");
        return result;
    }

private:
#ifdef _WIN32
    HMODULE handle_;
#else
    void* handle_;
#endif
    template<class T> T entry(const char* name) const {
#ifdef _WIN32
        auto symbol=GetProcAddress(handle_,name);
        if (!symbol) throw std::system_error(GetLastError(),std::system_category(),name);
#else
        auto symbol=dlsym(handle_,name);
        if (!symbol) throw std::runtime_error(dlerror());
#endif
        return reinterpret_cast<T>(symbol);
    }
};
