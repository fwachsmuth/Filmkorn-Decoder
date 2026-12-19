// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "private_cache_file.hpp"
#include "flat_profile.hpp"
#include <cerrno>
#include <fcntl.h>
#include <random>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>

namespace cineprint::cache_file {
namespace fs=std::filesystem;
namespace {
[[noreturn]] void error(const char* operation) {
    throw std::system_error(errno,std::generic_category(),operation);
}
struct File {
    int fd;
    explicit File(int n) : fd(n) {}
    File(const File&)=delete;
    File(File&& f) noexcept : fd(f.fd) { f.fd=-1; }
    ~File() { if (fd>=0) ::close(fd); }
};
void validate(const struct stat& st,bool directory) {
    if (!(directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) ||
        st.st_uid!=geteuid() || (st.st_mode&0077) || (!directory && st.st_nlink!=1))
        throw std::runtime_error("Scanner correction storage is not private.");
}
File root(const fs::path& target,bool create) {
    auto parent=target.parent_path();
    if (!parent.is_absolute() || parent!=parent.lexically_normal())
        throw std::runtime_error("Invalid scanner correction directory.");
#ifdef __APPLE__
    // macOS supplies /var and /tmp as system-owned aliases to /private.
    auto first=*parent.relative_path().begin();
    if (first=="var" || first=="tmp") parent=fs::path("/private")/parent.relative_path();
#endif
    constexpr int flags=O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC;
    File dir(open("/",flags));
    for (const auto& basename:parent.relative_path()) {
        int f=openat(dir.fd,basename.c_str(),flags);
        if (f<0 && errno==ENOENT && create) {
            if (mkdirat(dir.fd,basename.c_str(),0700)<0 && errno!=EEXIST) error("Create correction directory");
            f=openat(dir.fd,basename.c_str(),flags);
        }
        if (f<0) error("Open correction directory");
        close(dir.fd); dir.fd=f;
        struct stat st{};
        if (fstat(dir.fd,&st)<0) error("Inspect correction directory");
        if ((st.st_uid!=0 && st.st_uid!=geteuid()) ||
            ((st.st_mode&0022) && !(st.st_mode&S_ISVTX)))
            throw std::runtime_error("Untrusted scanner correction directory.");
    }
    struct stat st{};
    if (fstat(dir.fd,&st)<0) error("Inspect scanner correction root");
    validate(st,true);
    return dir;
}
bool existing(int parent,const fs::path& name) {
    struct stat st{};
    if (fstatat(parent,name.c_str(),&st,AT_SYMLINK_NOFOLLOW)==0) {
        if (!st.st_nlink) return false;
        validate(st,false);
        return true;
    }
    if (errno==ENOENT) return false;
    error("Inspect scanner correction");
}
}
bool available(const fs::path& path) {
    return existing(root(path,false).fd,path.filename());
}
std::string read(const fs::path& path) {
    auto dir=root(path,false);
    if (!existing(dir.fd,path.filename())) throw std::system_error(ENOENT,std::generic_category(),"Scanner correction unavailable");
    File file(openat(dir.fd,path.filename().c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    if (file.fd<0) error("Open scanner correction");
    return readOpenedCandidate(file.fd);
}
std::string readOpenedCandidate(int fd) {
    struct stat st{};
    if (fstat(fd,&st)<0) error("Inspect open scanner correction");
    if (!st.st_nlink) throw std::system_error(ENOENT,std::generic_category(),"Scanner correction no longer available");
    validate(st,false);
    if (st.st_size<0 || static_cast<uintmax_t>(st.st_size)>maxFlatProfileBytes)
        throw std::invalid_argument("oversized flat profile");
    std::string bytes(static_cast<std::size_t>(st.st_size),'\0');
    std::size_t pos=0;
    while (pos<bytes.size()) {
        const auto n=::read(fd,bytes.data()+pos,bytes.size()-pos);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) throw std::runtime_error("Incomplete scanner correction.");
        pos+=std::size_t(n);
    }
    char extra;
    if (::read(fd,&extra,1)!=0) throw std::runtime_error("Changed scanner correction.");
    return bytes;
}
void replace(const fs::path& path,std::string_view data) {
    auto dir=root(path,true);
    const auto name=path.filename();
    existing(dir.fd,name);
    std::random_device random;
    for (int attempt=0;attempt<16;++attempt) {
        const auto tmp="pending-"+std::to_string(random())+"-"+std::to_string(random());
        File file(openat(dir.fd,tmp.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600));
        if (file.fd<0 && errno==EEXIST) continue;
        if (file.fd<0) error("Create private scanner correction");
        try {
            std::size_t pos=0;
            while (pos<data.size()) {
                const auto n=write(file.fd,data.data()+pos,data.size()-pos);
                if (n<0 && errno==EINTR) continue;
                if (n<=0) error("Write scanner correction");
                pos+=std::size_t(n);
            }
            const int fd=file.fd;
            file.fd=-1;
            if (close(fd)<0) error("Close scanner correction");
            if (renameat(dir.fd,tmp.c_str(),dir.fd,name.c_str())<0) error("Publish scanner correction");
        } catch (...) { unlinkat(dir.fd,tmp.c_str(),0); throw; }
        return;
    }
    throw std::runtime_error("Could not reserve private scanner correction.");
}
void forget(const fs::path& path) {
    auto dir=root(path,false);
    const auto name=path.filename();
    if (existing(dir.fd,name) && unlinkat(dir.fd,name.c_str(),0)<0 && errno!=ENOENT)
        error("Forget scanner correction");
}
}
