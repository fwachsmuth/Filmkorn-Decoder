// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#define NOMINMAX
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include "private_cache_file.hpp"
#include "flat_profile.hpp"
#include <mutex>
#include <random>
#include <system_error>
#include <vector>

namespace cineprint::cache_file {
namespace fs=std::filesystem;
namespace {
// Concurrent MoveFileExW replacements of one map can fail with access denied.
// Serialize local cache operations across instances. Rendering never enters here.
std::mutex cacheMutex;

[[noreturn]] void error(const char* operation,DWORD code=GetLastError()) {
    throw std::system_error(static_cast<int>(code),std::system_category(),operation);
}
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h=INVALID_HANDLE_VALUE) : value(h) {}
    Handle(const Handle&)=delete;
    Handle(Handle&& h) noexcept : value(h.value) { h.value=INVALID_HANDLE_VALUE; }
    ~Handle() { if (value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Local {
    void* ptr=nullptr;
    ~Local() { LocalFree(ptr); }
};
struct User {
    std::vector<BYTE> tokenInfo;
    Local descriptor;
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES),nullptr,FALSE};
    PSID sid() const { return reinterpret_cast<const TOKEN_USER*>(tokenInfo.data())->User.Sid; }
    User() {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) error("Read current user token");
        Handle owned(token);
        DWORD size=0;
        GetTokenInformation(token,TokenUser,nullptr,0,&size);
        tokenInfo.resize(size);
        if (!GetTokenInformation(token,TokenUser,tokenInfo.data(),size,&size)) error("Read current user SID");
        LPWSTR str=nullptr;
        if (!ConvertSidToStringSidW(sid(),&str)) error("Format current user SID");
        Local sidText{str};
        const auto sddl=std::wstring(L"O:")+str+L"D:P(A;;FA;;;"+str+L")(A;;FA;;;SY)(A;;FA;;;BA)";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),SDDL_REVISION_1,
                &descriptor.ptr,nullptr)) error("Create private scanner correction ACL");
        security.lpSecurityDescriptor=descriptor.ptr;
    }
};
void validate(HANDLE h,const User& user,bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h,&info)) error("Inspect scanner correction handle");
    if (GetFileType(h)!=FILE_TYPE_DISK || (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=directory || (!directory && info.nNumberOfLinks!=1))
        throw std::runtime_error("Unsupported scanner correction object.");
    PSID owner=nullptr;
    PACL acl=nullptr;
    Local sd;
    DWORD result=GetSecurityInfo(h,SE_FILE_OBJECT,OWNER_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION,
                                 &owner,nullptr,&acl,nullptr,&sd.ptr);
    if (result!=ERROR_SUCCESS) error("Inspect scanner correction ACL",result);
    if (!owner || !EqualSid(owner,user.sid()) || !acl)
        throw std::runtime_error("Scanner correction storage is not user-owned and private.");
    for (DWORD i=0;i<acl->AceCount;++i) {
        void* entry=nullptr;
        if (!GetAce(acl,i,&entry)) error("Read scanner correction permissions");
        const auto* ace=static_cast<ACCESS_ALLOWED_ACE*>(entry);
        if (ace->Header.AceType==ACCESS_DENIED_ACE_TYPE) continue;
        if (ace->Header.AceType!=ACCESS_ALLOWED_ACE_TYPE)
            throw std::runtime_error("Unsupported scanner correction ACL.");
        auto sid=const_cast<DWORD*>(&ace->SidStart);
        if (!EqualSid(sid,user.sid()) && !IsWellKnownSid(sid,WinLocalSystemSid) &&
            !IsWellKnownSid(sid,WinBuiltinAdministratorsSid))
            throw std::runtime_error("Scanner correction storage grants access to other accounts.");
    }
}
Handle root(const fs::path& path,User& user,bool create) {
    const auto parent=path.parent_path();
    if (!parent.is_absolute() || parent!=parent.lexically_normal())
        throw std::runtime_error("Invalid scanner correction directory.");
    fs::path prefix=parent.root_path();
    for (const auto& part:parent.relative_path()) {
        prefix/=part;
        auto attrs=GetFileAttributesW(prefix.c_str());
        if (attrs==INVALID_FILE_ATTRIBUTES && GetLastError()==ERROR_FILE_NOT_FOUND && create) {
            if (!CreateDirectoryW(prefix.c_str(),&user.security) && GetLastError()!=ERROR_ALREADY_EXISTS)
                error("Create private scanner correction directory");
            attrs=GetFileAttributesW(prefix.c_str());
        }
        if (attrs==INVALID_FILE_ATTRIBUTES) error("Inspect scanner correction directory");
        if (!(attrs&FILE_ATTRIBUTE_DIRECTORY) || (attrs&FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Unsafe scanner correction directory.");
    }
    Handle dir(CreateFileW(parent.c_str(),FILE_READ_ATTRIBUTES|READ_CONTROL,FILE_SHARE_READ|FILE_SHARE_WRITE,
                           nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr));
    if (dir.value==INVALID_HANDLE_VALUE) error("Open private scanner correction directory");
    validate(dir.value,user,true);
    return dir;
}
Handle openCandidate(const fs::path& path,const User& user) {
    Handle f(CreateFileW(path.c_str(),GENERIC_READ|READ_CONTROL,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                         nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr));
    if (f.value==INVALID_HANDLE_VALUE) {
        if (GetLastError()==ERROR_FILE_NOT_FOUND) return f;
        error("Open scanner correction");
    }
    validate(f.value,user,false);
    return f;
}
}
fs::path userDirectory() {
    // The host and the plug-in can have separate C runtime environments.
    // Read the process environment directly and preserve Unicode paths.
    std::wstring buffer(32768,L'\0');
    DWORD length=GetEnvironmentVariableW(L"FILMKORN_CORRECTION_DIRECTORY",buffer.data(),
                                         static_cast<DWORD>(buffer.size()));
    const bool useDefault=!length && GetLastError()==ERROR_ENVVAR_NOT_FOUND;
    if (useDefault)
        length=GetEnvironmentVariableW(L"LOCALAPPDATA",buffer.data(),static_cast<DWORD>(buffer.size()));
    if (!length || length>=buffer.size()) return {};
    buffer.resize(length);
    fs::path path(buffer);
    if (!path.is_absolute()) return {};
    return useDefault ? path/"Filmkorn Decoder"/"Scanner corrections" : path;
}
bool available(const fs::path& path) {
    std::lock_guard<std::mutex> lock(cacheMutex);
    User user;
    auto dir=root(path,user,false);
    return openCandidate(path,user).value!=INVALID_HANDLE_VALUE;
}
std::string read(const fs::path& path) {
    std::lock_guard<std::mutex> lock(cacheMutex);
    User user;
    auto dir=root(path,user,false);
    auto f=openCandidate(path,user);
    LARGE_INTEGER size{};
    if (f.value==INVALID_HANDLE_VALUE || !GetFileSizeEx(f.value,&size)) throw std::runtime_error("Cannot read scanner correction.");
    if (size.QuadPart<0 || static_cast<uint64_t>(size.QuadPart)>maxFlatProfileBytes)
        throw std::invalid_argument("oversized flat profile");
    std::string bytes(static_cast<size_t>(size.QuadPart),'\0');
    DWORD count;
    if (!ReadFile(f.value,bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr) || count!=bytes.size())
        throw std::runtime_error("Incomplete scanner correction.");
    char extra;
    if (!ReadFile(f.value,&extra,1,&count,nullptr) || count) throw std::runtime_error("Changed scanner correction.");
    return bytes;
}
void replace(const fs::path& path,std::string_view bytes) {
    std::lock_guard<std::mutex> lock(cacheMutex);
    User user;
    auto dir=root(path,user,true);
    openCandidate(path,user);
    std::random_device random;
    for (int attempt=0;attempt<16;++attempt) {
        const auto temp=path.parent_path()/("pending-"+std::to_string(random())+"-"+std::to_string(random()));
        Handle f(CreateFileW(temp.c_str(),GENERIC_WRITE,0,&user.security,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
        if (f.value==INVALID_HANDLE_VALUE && GetLastError()==ERROR_FILE_EXISTS) continue;
        if (f.value==INVALID_HANDLE_VALUE) error("Create private scanner correction");
        DWORD n=0;
        const char* operation="WriteFile for scanner correction";
        DWORD code=ERROR_SUCCESS;
        if (!WriteFile(f.value,bytes.data(),static_cast<DWORD>(bytes.size()),&n,nullptr)) code=GetLastError();
        else if (n!=bytes.size()) code=ERROR_WRITE_FAULT;
        if (!CloseHandle(f.value) && code==ERROR_SUCCESS) {
            code=GetLastError();
            operation="CloseHandle for scanner correction";
        }
        f.value=INVALID_HANDLE_VALUE;
        if (code==ERROR_SUCCESS) {
            if (MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING)) return;
            code=GetLastError();
            operation="MoveFileExW for scanner correction";
        }
        DeleteFileW(temp.c_str());
        error(operation,code);
    }
    throw std::runtime_error("Could not reserve private scanner correction.");
}
void forget(const fs::path& path) {
    std::lock_guard<std::mutex> lock(cacheMutex);
    User user;
    auto dir=root(path,user,false);
    if (openCandidate(path,user).value!=INVALID_HANDLE_VALUE && !DeleteFileW(path.c_str()) &&
        GetLastError()!=ERROR_FILE_NOT_FOUND) error("Forget scanner correction");
}
}
