// vfsops: guest-path file operations for a build without a host rootfs (ios-web: packed rootfs +
// in-memory overlay, web/hostio/VFS-SEAMS.md).
//
// Native: not used. kern/vfs.cpp resolves guest paths to host paths and the call sites make host
// calls, exactly as before. A web build defines IOS_USER_VFS_EXTERN: kern/vfs.cpp is not
// compiled and the web glue defines the Vfs methods. Vfs::resolve returns the guest canonical
// path, so a call site not yet converted makes its host call on a guest path inside the
// Emscripten filesystem (never the rootfs; under NODERAWFS that is the real filesystem of the
// node process: run it in the container only). Converted sites (loader) and the BSD path
// syscalls the glue replaces use the functions below.
//
// Conventions: flags and modes in are the guest's (Darwin) values as the guest passed them;
// results are >= 0 or -errno with *host* errno values (like the rest of kern/: the svc boundary
// translates to Darwin once). open returns a hostio handle.
#pragma once
#ifdef IOS_USER_VFS_EXTERN
#include <cstdint>
#include <string>
#include <vector>

namespace kern::vfsops {

struct GStat {            // what put_stat needs (musl's struct stat has no st_flags / st_birthtime)
    uint32_t dev = 0, mode = 0, nlink = 0, uid = 0, gid = 0, rdev = 0, flags = 0, gen = 0, blksize = 4096;
    uint64_t ino = 0, size = 0, blocks = 0;
    int64_t atime = 0, mtime = 0, ctime = 0, btime = 0;   // seconds
};
struct GDirEnt { std::string name; uint8_t type; uint64_t ino; };
struct GStatFs {          // Darwin statfs64 fields
    uint32_t bsize = 4096, iosize = 1 << 20;
    uint64_t blocks = 0, bfree = 0, bavail = 0, files = 0, ffree = 0;
    uint32_t fsid0 = 0, fsid1 = 0, owner = 0, type = 17, flags = 0, fssubtype = 0;
    std::string fstypename, mntonname, mntfromname;
};

int open(const std::string& g, const std::string& cwd, int flags, uint32_t mode, uint32_t umask, std::string* gpath);
int stat(const std::string& g, const std::string& cwd, bool follow, GStat* st, std::string* canon = nullptr);
int fstat(int handle, const std::string& gpath, GStat* st);
int access(const std::string& g, const std::string& cwd, int amode);
int readlink(const std::string& g, const std::string& cwd, std::string* out);
int mkdir(const std::string& g, const std::string& cwd, uint32_t mode);
int rmdir(const std::string& g, const std::string& cwd);
int unlink(const std::string& g, const std::string& cwd);
int rename(const std::string& from, const std::string& to, const std::string& cwd);
int symlink(const std::string& target, const std::string& g, const std::string& cwd);
int link(const std::string& from, const std::string& to, const std::string& cwd);
int truncate(const std::string& g, const std::string& cwd, int64_t len);
int chmod(const std::string& g, const std::string& cwd, uint32_t mode);
int utimes(const std::string& g, const std::string& cwd);
int list_dir(const std::string& gpath, std::vector<GDirEnt>* out);
GStatFs statfs_root();
GStatFs statfs_data();
bool is_data_path(const std::string& canonical_path);
int shm_open(const std::string& name, int flags, uint32_t mode);
int shm_unlink(const std::string& name);
int getxattr(const std::string& g, const std::string& cwd, const std::string& name, std::string* v, int opts);
int setxattr(const std::string& g, const std::string& cwd, const std::string& name, const std::string& v, int opts);
int removexattr(const std::string& g, const std::string& cwd, const std::string& name, int opts);
int listxattr(const std::string& g, const std::string& cwd, std::vector<std::string>* names, int opts);
int read_file(const std::string& g, const std::string& cwd, std::vector<uint8_t>* out);
std::string file_path(int handle);   // canonical guest path behind a handle ("" if none)

}  // namespace kern::vfsops
#endif
