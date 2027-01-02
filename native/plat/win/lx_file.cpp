// Files of the POSIX layer, on NTFS through the NT calls.
//
// Paths: "/Users/me/x" is on the drive the program was started on, "/d:/x", "d:/x" and "d:\x" on another. Names are
// case sensitive in directories this layer made. What NTFS lacks is kept the way WSL keeps it: mode and owner in
// $LXMOD/$LXUID/$LXGID attributes, symlinks, FIFOs and sockets as reparse points. Windows itself refuses to open a
// path through a WSL symlink, so a path is tried as it is first and walked by hand only after that error.
// Extended attributes are one alternate stream per file; a bit in $LXMOD says there is one.
#include "plat/win/lx_int.h"

#include <io.h>
#include <winioctl.h>

#include <cerrno>
#include <cstdarg>
#include <deque>

extern "C" {
NTSTATUS NTAPI NtQueryInformationByName(OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, void*, ULONG, int);
NTSTATUS NTAPI NtSetEaFile(HANDLE, IO_STATUS_BLOCK*, void*, ULONG);
NTSTATUS NTAPI NtSetInformationFile(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, FILE_INFORMATION_CLASS);
NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG, LARGE_INTEGER*, ULONG*);
NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, const void*, ULONG, LARGE_INTEGER*, ULONG*);
NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG, FILE_INFORMATION_CLASS,
                                    BOOLEAN, UNICODE_STRING*, BOOLEAN);
NTSTATUS NTAPI NtFlushBuffersFileEx(HANDLE, ULONG, void*, ULONG, IO_STATUS_BLOCK*);
}

namespace lx {
namespace {
constexpr int kReparse = -0x40000000, kNoParent = -0x40000001;   // private results, never leave this file
constexpr NTSTATUS kEndOfFile = (NTSTATUS)0xC0000011, kAccessViolation = (NTSTATUS)0xC0000005,
                   kSharing = (NTSTATUS)0xC0000043, kMapped = (NTSTATUS)0xC0000243, kNoMore = (NTSTATUS)0x80000006,
                   kNoSuchFile = (NTSTATUS)0xC000000F, kBadUserBuffer = (NTSTATUS)0xC00000E8;
constexpr ULONG kTagLink = 0xA000001D, kTagSock = 0x80000023, kTagFifo = 0x80000024, kTagChr = 0x80000025, kTagBlk = 0x80000026;
constexpr uint32_t kHasXattr = 0x80000000;   // in $LXMOD
bool our_tag(ULONG t) { return t == kTagLink || (t >= kTagSock && t <= kTagBlk); }

struct Info {   // FILE_STAT_LX_INFORMATION
    int64_t id, ctime, atime, wtime, chtime, alloc, eof;
    ULONG attr, tag, links, access, lxflags, uid, gid, mode, major, minor;
    bool dir() const { return (attr & FILE_ATTRIBUTE_DIRECTORY) && !our_tag(tag); }
    uint32_t type() const {
        switch ((attr & FILE_ATTRIBUTE_REPARSE_POINT) ? tag : 0) {
        case kTagLink: return S_IFLNK;
        case kTagSock: return S_IFSOCK;
        case kTagFifo: return S_IFIFO;
        case kTagChr: return S_IFCHR;
        case kTagBlk: return S_IFBLK;
        }
        return (attr & FILE_ATTRIBUTE_DIRECTORY) ? S_IFDIR : S_IFREG;
    }
    uint32_t perm() const { return type() == S_IFLNK ? 0777 : (lxflags & 4) ? mode & 07777 : 0755; }
    bool xattrs() const { return (lxflags & 4) && (mode & kHasXattr); }
};
static_assert(sizeof(Info) == 96);

std::atomic<uint32_t> g_umask{022};
Lock g_cwd_mu;
std::wstring g_cwd;    // "\??\C:\dir" without a trailing backslash ("\??\C:" for the root)
wchar_t g_drive = L'C';
struct InitCwd {
    InitCwd() {
        wchar_t w[32768];
        DWORD n = GetCurrentDirectoryW(32768, w);
        if (n < 2 || w[1] != L':') n = (DWORD)wcslen(wcscpy(w, L"C:"));
        while (n > 2 && w[n - 1] == L'\\') n--;
        if (w[0] >= L'a' && w[0] <= L'z') w[0] -= 32;
        g_drive = w[0];
        g_cwd = L"\\??\\" + std::wstring(w, n);
    }
};
InitCwd g_init_cwd __attribute__((init_priority(201)));

// ---- names ------------------------------------------------------------------------------------------------
bool odd(wchar_t c) { return c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'|' || c == L'?' || c == L'*' || c == L'\\'; }
void add_name(std::wstring& to, const char* s, size_t n) {
    const size_t at = to.size();
    bool ascii = true;
    for (size_t i = 0; i < n; i++) if ((unsigned char)s[i] >= 128) { ascii = false; break; }
    if (ascii) to.append(s, s + n); else to += wide(s, n);
    for (size_t i = at; i < to.size(); i++) if (odd(to[i])) to[i] = (wchar_t)(0xF000 + to[i]);
}
std::string name8(const wchar_t* w, size_t n) {
    bool any = false;
    for (size_t i = 0; i < n && !any; i++) any = w[i] >= 0xF000 && w[i] < 0xF080;
    if (!any) return utf8(w, n);
    std::wstring c(w, n);
    for (wchar_t& x : c) if (x >= 0xF000 && x < 0xF080) x = (wchar_t)(x - 0xF000);
    return utf8(c.data(), n);
}
// "\??\C:\a\b" -> "/a/b", or "/d:/a/b" on another drive.
std::string unixy(const std::wstring& nt) {
    std::string r;
    if (nt.size() < 6) return "/";
    if (nt[4] != g_drive) { r = "/"; r += (char)(nt[4] | 32); r += ':'; }
    for (size_t i = 6; i < nt.size();) {
        const size_t e = std::min(nt.find(L'\\', i + 1), nt.size());
        if (e > i + 1) { r += '/'; r += name8(nt.data() + i + 1, e - i - 1); }
        i = e;
    }
    return r.empty() ? "/" : r;
}

enum Special { None, DevNull, DevZero, DevRandom, DevStd, ProcFd };
struct Path {
    std::wstring nt;
    Special special = None;
    int fd = -1;             // ProcFd, DevStd
    bool dots = false;       // has ".." in it
    bool slash = false;      // ended in '/': must be a directory
    ULONG tag = 0;           // after walk(): the last component's, if it is one of ours
};
const std::wstring& temp_dir() {
    static const std::wstring t = [] {
        wchar_t w[MAX_PATH + 2];
        DWORD n = GetTempPathW(MAX_PATH + 1, w);
        while (n && w[n - 1] == L'\\') n--;
        if (w[0] >= L'a' && w[0] <= L'z') w[0] -= 32;
        return L"\\??\\" + std::wstring(w, n);
    }();
    return t;
}
bool is_drive(const char* s) { return ((s[0] | 32) >= 'a' && (s[0] | 32) <= 'z') && s[1] == ':' && (!s[2] || s[2] == '/' || s[2] == '\\'); }
void add_path(Path& p, const char* s, bool backslash) {
    for (;;) {
        while (*s == '/' || (backslash && *s == '\\')) s++;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != '/' && !(backslash && *e == '\\')) e++;
        const size_t n = (size_t)(e - s);
        p.slash = *e != 0;
        if (n == 1 && *s == '.') p.slash = true;
        else {
            p.nt += L'\\';
            if (n == 2 && s[0] == '.' && s[1] == '.') { p.nt += L".."; p.dots = p.slash = true; }
            else add_name(p.nt, s, n);
        }
        s = e;
    }
}
std::wstring handle_path(HANDLE h);   // "\??\C:\..." or empty
struct File;
File* as_file(Obj* o);

int parse(int dir, const char* s, Path& p) {
    if (!s) return -EFAULT;
    if (!*s) return -ENOENT;
    if (strnlen(s, 4097) > 4096) return -ENAMETOOLONG;
    bool back = false;
    if (is_drive(s)) { back = true; p.nt = L"\\??\\"; p.nt += (wchar_t)(s[0] & ~32); p.nt += L':'; s += 2; }
    else if (*s == '/') {
        while (s[1] == '/') s++;
        if (is_drive(s + 1)) { p.nt = L"\\??\\"; p.nt += (wchar_t)(s[1] & ~32); p.nt += L':'; s += 3; }
        else if (!strncmp(s, "/dev/", 5)) {
            const char* d = s + 5;
            if (!strcmp(d, "null")) p.special = DevNull;
            else if (!strcmp(d, "zero")) p.special = DevZero;
            else if (!strcmp(d, "random") || !strcmp(d, "urandom")) p.special = DevRandom;
            else if (!strcmp(d, "stdin")) p.special = DevStd, p.fd = 0;
            else if (!strcmp(d, "stdout")) p.special = DevStd, p.fd = 1;
            else if (!strcmp(d, "stderr")) p.special = DevStd, p.fd = 2;
            else return -ENOENT;
            return 0;
        } else if (!strncmp(s, "/proc/", 6)) {
            if (strncmp(s, "/proc/self/fd/", 14) || s[14] < '0' || s[14] > '9') return -ENOENT;
            char* e;
            p.fd = (int)strtol(s + 14, &e, 10);
            if (*e) return -ENOTDIR;
            p.special = ProcFd;
            return 0;
        } else if (!strncmp(s, "/tmp", 4) && (!s[4] || s[4] == '/')) { p.nt = temp_dir(); s += 4; }
        else { p.nt = L"\\??\\"; p.nt += g_drive; p.nt += L':'; }
    } else if (dir == AT_FDCWD) {
        HoldShared g(g_cwd_mu);
        p.nt = g_cwd;
    } else {
        Ref o = get(dir);
        if (!o) return -EBADF;
        const HANDLE h = file_handle(o.get());
        if (!h) return -ENOTDIR;
        p.nt = handle_path(h);
        if (p.nt.empty()) return -ENOENT;
    }
    add_path(p, s, back);
    return 0;
}

// ---- NT calls ------------------------------------------------------------------------------------------------
struct Name {
    UNICODE_STRING u;
    OBJECT_ATTRIBUTES oa;
    explicit Name(const std::wstring& nt, HANDLE root = nullptr) {
        static const wchar_t kSlash[] = L"\\";
        (void)kSlash;
        u.Buffer = const_cast<wchar_t*>(nt.data());
        u.Length = (USHORT)std::min<size_t>(nt.size() * 2, 65532);
        u.MaximumLength = u.Length;
        InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE, root, nullptr);
    }
};
std::wstring rooted(const std::wstring& nt) { return nt.size() == 6 ? nt + L"\\" : nt; }   // "\??\C:" is the device

int lookup(const std::wstring& nt, Info& i) {
    IO_STATUS_BLOCK io;
    NTSTATUS s;
    if (nt.size() == 6) {
        const std::wstring r = rooted(nt);
        Name n(r);
        s = NtQueryInformationByName(&n.oa, &io, &i, sizeof i, 70);
    } else {
        Name n(nt);
        s = NtQueryInformationByName(&n.oa, &io, &i, sizeof i, 70);
    }
    if (s == kSharing) s = (NTSTATUS)0xC0000034;   // does not happen for attributes; keep callers simple
    return s < 0 ? nt_errno(s) : 0;
}
int lookup(HANDLE h, Info& i) {
    IO_STATUS_BLOCK io;
    const NTSTATUS s = NtQueryInformationFile(h, &io, &i, sizeof i, (FILE_INFORMATION_CLASS)70);
    return s < 0 ? nt_errno(s) : 0;
}
struct Ea {   // one FILE_FULL_EA_INFORMATION for $LXMOD
    ULONG next = 0;
    UCHAR flags = 0, name_len = 6;
    USHORT value_len = 4;
    char data[12] = "$LXMOD";
    explicit Ea(uint32_t v, const char* name = "$LXMOD") { memcpy(data, name, 7); memcpy(data + 7, &v, 4); }
};
int nt_open(const std::wstring& name, HANDLE root, ACCESS_MASK access, ULONG disp, ULONG opts, HANDLE* out, const Ea* ea = nullptr) {
    const std::wstring& full = name;
    std::wstring r;
    if (!root && name.size() == 6) r = rooted(name);
    Name n(r.empty() ? full : r, root);
    IO_STATUS_BLOCK io;
    NTSTATUS s;
    for (int tries = 0;; tries++) {
        s = NtCreateFile(out, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES | FILE_READ_EA, &n.oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp,
                         opts | FILE_SYNCHRONOUS_IO_NONALERT, const_cast<Ea*>(ea), ea ? sizeof *ea : 0);
        if (s != kSharing || tries >= 50) break;
        Sleep(2);   // a scanner has it
    }
    if (s < 0) { *out = nullptr; return nt_errno(s); }
    return 0;
}
struct Handle {
    HANDLE h = nullptr;
    Handle() {}
    explicit Handle(HANDLE x) : h(x) {}
    Handle(const Handle&) = delete;
    ~Handle() { if (h) CloseHandle(h); }
    HANDLE take() { return std::exchange(h, nullptr); }
};
int read_link(HANDLE h, std::string& to) {
    alignas(8) char b[16 << 10];
    DWORD n = 0;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, b, sizeof b, &n, nullptr)) return -EINVAL;
    ULONG tag;
    USHORT len;
    memcpy(&tag, b, 4);
    memcpy(&len, b + 4, 2);
    if (tag != kTagLink || len < 4) return -EINVAL;
    to.assign(b + 12, len - 4u);
    return 0;
}
int read_link(const std::wstring& nt, std::string& to) {
    Handle h;
    const int r = nt_open(nt, nullptr, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, &h.h);
    return r < 0 ? r : read_link(h.h, to);
}
int set_reparse(HANDLE h, ULONG tag, const std::string& body) {
    std::string b(8, 0);
    memcpy(&b[0], &tag, 4);
    const USHORT n = (USHORT)body.size();
    memcpy(&b[4], &n, 2);
    b += body;
    DWORD got;
    return DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, b.data(), (DWORD)b.size(), nullptr, 0, &got, nullptr) ? 0 : win_errno(GetLastError());
}

// Resolves every symlink (the last one only when `follow`) and "..". The last component may be missing.
int walk(Path& p, bool follow) {
    std::deque<std::wstring> todo;
    auto split = [](const std::wstring& nt, std::vector<std::wstring>& out) {
        for (size_t i = 6; i < nt.size();) {
            const size_t e = std::min(nt.find(L'\\', i + 1), nt.size());
            if (e > i + 1) out.push_back(nt.substr(i + 1, e - i - 1));
            i = e;
        }
    };
    std::vector<std::wstring> parts;
    split(p.nt, parts);
    todo.assign(parts.begin(), parts.end());
    std::wstring at = p.nt.substr(0, 6);
    p.tag = 0;
    p.dots = false;
    for (int links = 0; !todo.empty();) {
        const std::wstring c = std::move(todo.front());
        todo.pop_front();
        if (c == L"..") {
            if (at.size() > 6) at.resize(at.rfind(L'\\'));
            continue;
        }
        const size_t back = at.size();
        at += L'\\';
        at += c;
        const bool last = todo.empty();
        Info i;
        const int r = lookup(at, i);
        if (r < 0) {
            if (last && r == -ENOENT) return 0;
            return r == kNoParent ? -ENOENT : r;
        }
        const ULONG tag = (i.attr & FILE_ATTRIBUTE_REPARSE_POINT) && our_tag(i.tag) ? i.tag : 0;
        if (tag == kTagLink && (!last || follow || p.slash)) {
            if (++links > 40) return -ELOOP;
            std::string to;
            const int e = read_link(at, to);
            if (e < 0) return e;
            at.resize(back);
            Path t;
            if (to.empty()) return -ENOENT;
            if (to[0] == '/' || is_drive(to.c_str())) {
                const int q = parse(AT_FDCWD, to.c_str(), t);
                if (q < 0) return q;
                if (t.special) {
                    if (!last) return -ENOTDIR;
                    p = t;
                    return 0;
                }
                at = t.nt.substr(0, 6);
            } else {
                t.nt = L"\\??\\C:";
                add_path(t, to.c_str(), false);
            }
            if (last && t.slash) p.slash = true;
            std::vector<std::wstring> more;
            split(t.nt, more);
            todo.insert(todo.begin(), more.begin(), more.end());
            continue;
        }
        if (!last && !i.dir()) return -ENOTDIR;
        if (last) p.tag = tag;
    }
    p.nt = at;
    return 0;
}
// The object was not found below `nt`'s parent: is a parent missing, or a file?
int missing(std::wstring nt) {
    while (nt.size() > 6) {
        nt.resize(nt.rfind(L'\\'));
        Info i;
        if (lookup(nt, i) == 0) return i.dir() ? -ENOENT : -ENOTDIR;
    }
    return -ENOENT;
}
// Runs f(path), and again with the links resolved when Windows would not go through one.
template <class F> int64_t with(int dir, const char* s, bool follow, F f) {
    Path p;
    int64_t r = parse(dir, s, p);
    if (r < 0) return r;
    if (p.dots && !p.special && (r = walk(p, follow)) < 0) return r;
    for (int i = 0;; i++) {
        r = f(p);
        if (r != kReparse) break;
        if (i) return -ELOOP;
        if ((r = walk(p, follow)) < 0) return r;
    }
    return r == kNoParent ? missing(p.nt) : r;
}
ULONG link_opt(const Path& p, bool follow) { return !follow || p.tag ? FILE_OPEN_REPARSE_POINT : 0; }

// ---- change notification ----------------------------------------------------------------------------------
struct Inotify;
struct Watch { Inotify* in; int wd; uint32_t mask; };
std::atomic<int> g_watches{0};
Lock g_in_mu;
std::multimap<uint64_t, Watch>& watch_map() { static auto* m = new std::multimap<uint64_t, Watch>; return *m; }

struct Inotify : Obj {
    std::deque<std::string> q_;   // g_in_mu
    int next_wd = 1;
    Inotify() : Obj(Kind::Inotify) { flags = O_RDONLY; }
    ~Inotify() override {
        Hold g(g_in_mu);
        for (auto it = watch_map().begin(); it != watch_map().end();)
            if (it->second.in == this) { it = watch_map().erase(it); g_watches--; } else ++it;
    }
    void push(int wd, uint32_t mask, uint32_t cookie, const std::string& name) {   // g_in_mu
        lx_inotify_event e{wd, mask, cookie, name.empty() ? 0u : (uint32_t)((name.size() + 16) & ~(size_t)15)};
        std::string s((const char*)&e, sizeof e);
        if (e.len) { s += name; s.resize(sizeof e + e.len, 0); }
        if (!q_.empty() && q_.back() == s) return;
        if (q_.size() < 16384) q_.push_back(std::move(s));
        else if (q_.size() == 16384) { lx_inotify_event o{-1, IN_Q_OVERFLOW, 0, 0}; q_.push_back(std::string((const char*)&o, sizeof o)); }
    }
    ssize_t readv(const lx_iovec* v, int n) override {
        Hold g(g_in_mu);
        if (q_.empty()) return -EAGAIN;
        const size_t room = iov_len(v, n);
        size_t done = 0;
        while (!q_.empty() && done + q_.front().size() <= room) {
            iov_put(v, n, done, q_.front().data(), q_.front().size());
            done += q_.front().size();
            q_.pop_front();
        }
        return done ? (ssize_t)done : -EINVAL;
    }
    unsigned poll_mask(bool) override { HoldShared g(g_in_mu); return q_.empty() ? 0 : POLLIN; }
    int64_t ioctl(unsigned long req, void* arg) override {
        if (req != FIONREAD) return Obj::ioctl(req, arg);
        HoldShared g(g_in_mu);
        int t = 0;
        for (auto& s : q_) t += (int)s.size();
        *(int*)arg = t;
        return 0;
    }
};
void emit(uint64_t ino, uint32_t mask, const std::string& name = {}, uint32_t cookie = 0) {
    std::vector<Ref> tell;
    {
        Hold g(g_in_mu);
        auto [a, b] = watch_map().equal_range(ino);
        for (auto it = a; it != b; ++it) {
            Watch& w = it->second;
            if (!(w.mask & mask & 0xfff) || !w.in->try_ref()) continue;
            w.in->push(w.wd, mask, cookie, name);
            tell.emplace_back(w.in);
        }
    }
    for (auto& r : tell) r->q().notify(POLLIN);
}
bool watching() { return g_watches.load(std::memory_order_relaxed) > 0; }
void emit_parent(const std::wstring& nt, uint32_t mask, bool dir, uint32_t cookie = 0) {
    const size_t cut = nt.rfind(L'\\');
    Info i;
    if (cut == std::wstring::npos || lookup(nt.substr(0, std::max<size_t>(cut, 6)), i)) return;
    emit((uint64_t)i.id, mask | (dir ? IN_ISDIR : 0), name8(nt.data() + cut + 1, nt.size() - cut - 1), cookie);
}

// ---- open files ----------------------------------------------------------------------------------------------
std::wstring handle_path(HANDLE h) {
    wchar_t w[2048];
    std::wstring big;
    const wchar_t* s = w;
    DWORD n = GetFinalPathNameByHandleW(h, w, 2048, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= 2048) {
        big.resize(n + 1);
        n = GetFinalPathNameByHandleW(h, big.data(), n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        s = big.data();
    }
    if (n < 6 || wcsncmp(s, L"\\\\?\\", 4) || s[5] != L':') return {};
    std::wstring r(s, n);
    if (r.size() > 6 && !wcsncmp(s + 6, L"\\$Extend\\", 9)) return {};   // where deleted files wait for their last close
    r[1] = L'?';
    if (r.size() == 7) r.resize(6);
    return r;
}
int set_size(HANDLE h, int64_t n) {
    IO_STATUS_BLOCK io;
    NTSTATUS s = NtSetInformationFile(h, &io, &n, 8, (FILE_INFORMATION_CLASS)20);
    if (s == kMapped) fprintf(stderr, "lx: cannot shorten a mapped file to %lld bytes: %ls\n", (long long)n, handle_path(h).c_str());
    return s < 0 ? nt_errno(s) : 0;
}
int64_t do_read(HANDLE h, void* b, size_t n, int64_t off) {
    if (!n) return 0;
    LARGE_INTEGER o;
    o.QuadPart = off;
    for (int tries = 0;; tries++) {
        IO_STATUS_BLOCK io{};
        const ULONG len = (ULONG)std::min<size_t>(n, 1u << 30);
        const NTSTATUS s = NtReadFile(h, nullptr, nullptr, nullptr, &io, b, len, &o, nullptr);
        if (s >= 0) return (int64_t)io.Information;
        if (s == kEndOfFile) return 0;
        if ((s == kAccessViolation || s == kBadUserBuffer) && tries < 100 && mem_settled(b, len, true)) continue;
        return nt_errno(s);
    }
}
int64_t do_write(HANDLE h, const void* b, size_t n, int64_t off) {   // off < 0: append
    if (!n) return 0;
    LARGE_INTEGER o;
    if (off < 0) { o.LowPart = 0xffffffff; o.HighPart = -1; } else o.QuadPart = off;
    for (int tries = 0;; tries++) {
        IO_STATUS_BLOCK io{};
        const ULONG len = (ULONG)std::min<size_t>(n, 1u << 30);
        const NTSTATUS s = NtWriteFile(h, nullptr, nullptr, nullptr, &io, b, len, &o, nullptr);
        if (s >= 0) return (int64_t)io.Information;
        if ((s == kAccessViolation || s == kBadUserBuffer) && tries < 100 && mem_settled(b, len, false)) continue;
        return nt_errno(s);
    }
}

struct File : Obj {
    HANDLE h;
    HANDLE dir_lock = nullptr;   // flock() of a directory, which Windows cannot lock: a stream of it is locked instead
    std::wstring nt;   // as opened
    bool dir, memfd = false;
    Lock pos_mu;
    int64_t pos = 0;
    std::atomic<uint64_t> id{0};
    File(HANDLE x, std::wstring n, int fl, bool d) : Obj(Kind::File), h(x), nt(std::move(n)), dir(d) { flags = fl; }
    ~File() override {
        if (watching()) {
            Info i;
            if (lookup(h, i) == 0 && i.links == 0) emit((uint64_t)i.id, IN_DELETE_SELF);
        }
        if (dir_lock) CloseHandle(dir_lock);
        CloseHandle(h);
    }
    uint64_t file_id() {
        uint64_t v = id.load(std::memory_order_relaxed);
        if (v) return v;
        Info i;
        if (lookup(h, i) == 0) id = v = (uint64_t)i.id;
        return v;
    }
    void wrote() { if (watching()) emit(file_id(), IN_MODIFY); }
    ssize_t readv(const lx_iovec* v, int n) override {
        if (dir) return -EISDIR;
        Hold g(pos_mu);
        int64_t t = 0;
        for (int i = 0; i < n; i++) {
            const int64_t r = do_read(h, v[i].iov_base, v[i].iov_len, pos);
            if (r < 0) return t ? t : r;
            pos += r;
            t += r;
            if ((size_t)r < v[i].iov_len) break;
        }
        return t;
    }
    ssize_t writev(const lx_iovec* v, int n) override {
        int64_t t = 0;
        {
            Hold g(pos_mu);
            const bool app = flags & O_APPEND;
            for (int i = 0; i < n; i++) {
                const int64_t r = do_write(h, v[i].iov_base, v[i].iov_len, app ? -1 : pos);
                if (r < 0) { if (!t) return r; break; }
                pos += r;
                t += r;
                if ((size_t)r < v[i].iov_len) break;
            }
            if (app && t) {
                LARGE_INTEGER e;
                if (GetFileSizeEx(h, &e)) pos = e.QuadPart;
            }
        }
        if (t) wrote();
        return t;
    }
    int stat(struct lx_stat* st) override;
    int64_t ioctl(unsigned long req, void* arg) override {
        if (req != FIONREAD) return Obj::ioctl(req, arg);
        LARGE_INTEGER e;
        if (!GetFileSizeEx(h, &e)) return -ENOTTY;
        *(int*)arg = (int)std::min<int64_t>(std::max<int64_t>(e.QuadPart - pos, 0), INT_MAX);
        return 0;
    }
    std::string name() override {
        if (memfd) return "/memfd:x (deleted)";
        const std::wstring now = handle_path(h);
        return now.empty() || now.find(L"\\$Extend\\$Deleted") != now.npos ? unixy(nt) + " (deleted)" : unixy(now);
    }
    bool pollable() override { return false; }
    bool writable() const { return (flags & O_ACCMODE) != O_RDONLY; }
};
File* as_file(Obj* o) { return o && o->kind == Kind::File ? static_cast<File*>(o) : nullptr; }

struct Dev : Obj {   // /dev/null, zero, urandom
    Special what;
    Dev(Special w, int fl) : Obj(Kind::Null), what(w) { flags = fl; }
    ssize_t readv(const lx_iovec* v, int n) override {
        if (what == DevNull) return 0;
        static const char zero[4096] = {};
        ssize_t t = 0;
        for (int i = 0; i < n; i++)
            for (size_t at = 0; at < v[i].iov_len;) {
                char r[4096];
                const size_t k = std::min<size_t>(v[i].iov_len - at, 4096);
                if (what == DevRandom) lx_arc4random_buf(r, k);
                if (!safe_copy((char*)v[i].iov_base + at, what == DevRandom ? r : zero, k)) return t ? t : -EFAULT;
                at += k;
                t += (ssize_t)k;
            }
        return t;
    }
    ssize_t writev(const lx_iovec* v, int n) override { return (ssize_t)iov_len(v, n); }
    int stat(struct lx_stat* st) override {
        Obj::stat(st);
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = 0x100 | (what == DevNull ? 3 : what == DevZero ? 5 : 9);
        return 0;
    }
    std::string name() override { return what == DevNull ? "/dev/null" : what == DevZero ? "/dev/zero" : "/dev/urandom"; }
};

// ---- stat ------------------------------------------------------------------------------------------------------
struct timespec to_ts(int64_t t) {
    t -= 116444736000000000LL;
    int64_t s = t / 10000000, r = t % 10000000;
    if (r < 0) { r += 10000000; s--; }
    struct timespec o;
    o.tv_sec = (time_t)s;
    o.tv_nsec = (long)(r * 100);
    return o;
}
int64_t from_ts(const struct timespec& t) { return (int64_t)t.tv_sec * 10000000 + t.tv_nsec / 100 + 116444736000000000LL; }
int64_t nt_now() {
    FILETIME f;
    GetSystemTimePreciseAsFileTime(&f);
    return (int64_t)f.dwHighDateTime << 32 | f.dwLowDateTime;
}
void fill(struct lx_stat* st, const Info& i, wchar_t drive) {
    memset(st, 0, sizeof *st);
    st->st_dev = 0x800u + drive;
    st->st_ino = (uint64_t)i.id;
    st->st_mode = i.type() | i.perm();
    st->st_nlink = i.links && i.dir() ? 2 : i.links;
    st->st_uid = (i.lxflags & 1) ? i.uid : lx_getuid();
    st->st_gid = (i.lxflags & 2) ? i.gid : lx_getgid();
    st->st_size = i.dir() ? 4096 : i.type() == S_IFREG ? i.eof : 0;
    st->st_blksize = 4096;
    st->st_blocks = (i.alloc + 511) / 512;
    st->st_atim = to_ts(i.atime);
    st->st_mtim = to_ts(i.wtime);
    st->st_ctim = to_ts(i.chtime);
}
wchar_t drive_of(const std::wstring& nt) { return nt.size() > 4 ? nt[4] : g_drive; }
int File::stat(struct lx_stat* st) {
    Info i;
    const int r = lookup(h, i);
    if (r < 0) return r;
    fill(st, i, drive_of(nt));
    if (S_ISREG_LX(st->st_mode) == 0 && (st->st_mode & S_IFMT) == S_IFLNK) {
        std::string to;
        if (read_link(h, to) == 0) st->st_size = (int64_t)to.size();
    }
    if (memfd) st->st_nlink = 0;
    return 0;
}
// By-name information; `fd_info` is used for /proc/self/fd/N.
int info_of(Path& p, bool follow, Info& i) {
    const int r = lookup(p.nt, i);
    if (r < 0) return r;
    if (i.type() == S_IFLNK && (follow || p.slash)) return kReparse;
    if (p.slash && !i.dir()) return -ENOTDIR;
    return 0;
}
int stat_special(const Path& p, struct lx_stat* st) {
    if (p.special == ProcFd || p.special == DevStd) {
        Ref o = get(p.fd);
        return o ? o->stat(st) : -ENOENT;
    }
    return Dev(p.special, 0).stat(st);
}
int64_t do_stat(int dir, const char* s, bool follow, struct lx_stat* st) {
    return with(dir, s, follow, [&](Path& p) -> int64_t {
        if (p.special) return stat_special(p, st);
        Info i;
        const int r = info_of(p, follow, i);
        if (r < 0) return r;
        fill(st, i, drive_of(p.nt));
        if (i.type() == S_IFLNK) {
            std::string to;
            if (read_link(p.nt, to) == 0) st->st_size = (int64_t)to.size();
        }
        return 0;
    });
}

// ---- opening ----------------------------------------------------------------------------------------------------
constexpr ACCESS_MASK kAttr = FILE_READ_ATTRIBUTES | FILE_READ_EA;
constexpr ACCESS_MASK kSetAttr = kAttr | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA;
const std::wstring kSelf;   // an empty name relative to a handle: the same file

int reopen(Obj* o, int fl, bool ce) {
    File* f = as_file(o);
    if (!f) { o->ref(); return install(o, ce); }
    HANDLE h;
    const ACCESS_MASK a = (fl & O_PATH) ? kAttr : (fl & O_ACCMODE) ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    const int r = nt_open(kSelf, f->h, a, FILE_OPEN, f->dir ? 0 : FILE_NON_DIRECTORY_FILE, &h);
    if (r < 0) return r;
    if (fl & O_TRUNC) {
        const int e = set_size(h, 0);
        if (e < 0) { CloseHandle(h); return e; }
        f->wrote();
    }
    return install(new File(h, f->nt, fl & ~(O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY | O_CLOEXEC | O_NOFOLLOW), f->dir), ce);
}
// The HANDLE side of open(), shared with fopen().
struct Opened { HANDLE h = nullptr; std::wstring nt; bool dir = false; Special special = None; int fd = -1; bool fifo = false; uint64_t ino = 0; };
int64_t do_open(int dirfd, const char* s, int fl, uint32_t mode, Opened& o) {
    const bool creat = (fl & O_CREAT) && !(fl & O_PATH), excl = creat && (fl & O_EXCL);
    const bool follow = !excl && !(fl & O_NOFOLLOW), wr = (fl & O_ACCMODE) != O_RDONLY && !(fl & O_PATH);
    return with(dirfd, s, follow, [&](Path& p) -> int64_t {
        if (p.special) { o.special = p.special; o.fd = p.fd; return excl ? -EEXIST : 0; }
        if (!follow && p.tag == kTagLink && !(fl & O_PATH) && !excl) return -ELOOP;
        if (p.tag == kTagFifo && !(fl & O_PATH)) {
            Info i;
            const int r = lookup(p.nt, i);
            if (r < 0) return r;
            o.fifo = true;
            o.ino = (uint64_t)i.id;
            return 0;
        }
        if (p.tag && p.tag != kTagLink && !(fl & O_PATH)) return excl ? -EEXIST : -ENXIO;
        ULONG opt = 0;
        if (excl || (fl & O_PATH ? !follow || p.tag : p.tag != 0)) opt |= FILE_OPEN_REPARSE_POINT;
        if ((fl & O_DIRECTORY) || p.slash) opt |= FILE_DIRECTORY_FILE;
        else if (wr || creat) opt |= FILE_NON_DIRECTORY_FILE;
        if ((fl & (O_SYNC | O_DSYNC)) && wr) opt |= FILE_WRITE_THROUGH;
        const ACCESS_MASK a = (fl & O_PATH) ? kAttr : wr ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
        const Ea ea(S_IFREG | (mode & 07777 & ~g_umask.load()));
        HANDLE h;
        int r;
        bool made = false;
        if (creat && !excl) {   // an existing file is the usual case, and needs no attributes
            r = nt_open(p.nt, nullptr, a, FILE_OPEN, opt, &h);
            if (r == -ENOENT) {
                r = nt_open(p.nt, nullptr, a, FILE_CREATE, opt, &h, &ea);
                made = r == 0;
                if (r == -EEXIST) r = nt_open(p.nt, nullptr, a, FILE_OPEN, opt, &h);
            }
        } else {
            r = nt_open(p.nt, nullptr, a, excl ? FILE_CREATE : FILE_OPEN, opt, &h, excl ? &ea : nullptr);
            made = excl && r == 0;
        }
        if (r < 0) return r;
        Handle own(h);
        if (!made && (fl & O_TRUNC) && !(fl & O_PATH)) {
            if (wr) r = set_size(h, 0);
            else {
                Handle w;
                r = nt_open(kSelf, h, GENERIC_WRITE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, &w.h);
                if (r == 0) r = set_size(w.h, 0);
            }
            if (r < 0) return r;
        }
        if (!(wr || creat)) {
            FILE_STANDARD_INFO si;
            o.dir = (fl & O_DIRECTORY) || p.slash || (GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) && si.Directory);
        }
        if (watching()) {
            if (made) emit_parent(p.nt, IN_CREATE, false);
            else if (fl & O_TRUNC) { Info i; if (lookup(h, i) == 0) emit((uint64_t)i.id, IN_MODIFY); }
        }
        o.h = own.take();
        o.nt = std::move(p.nt);
        return 0;
    });
}
int open_fd(int dirfd, const char* s, int fl, uint32_t mode) {
    Opened o;
    const int64_t r = do_open(dirfd, s, fl, mode, o);
    if (r < 0) return r == -EISDIR && (fl & O_CREAT) && (fl & O_EXCL) ? -EEXIST : (int)r;
    const bool ce = fl & O_CLOEXEC;
    if (o.special == ProcFd) {
        Ref f = get(o.fd);
        return f ? reopen(f.get(), fl, ce) : -ENOENT;
    }
    if (o.special == DevStd) {
        Ref f = get(o.fd);
        return f ? install(std::exchange(f.p, nullptr), ce) : -ENOENT;
    }
    constexpr int kDrop = O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY | O_CLOEXEC | O_NOFOLLOW;
    if (o.special) return install(new Dev(o.special, fl & ~kDrop), ce);
    if (o.fifo) return open_fifo(o.ino, fl);
    return install(new File(o.h, std::move(o.nt), fl & ~kDrop, o.dir), ce);
}

// A handle that may change attributes: of a path, or of an open file (a separate one: Windows stops updating the
// times of a handle they were set through).
int64_t on_path(int dir, const char* s, bool follow, ACCESS_MASK a, auto f) {
    return with(dir, s, follow, [&](Path& p) -> int64_t {
        Handle h;
        int r;
        if (p.special == ProcFd || p.special == DevStd) {
            Ref o = get(p.fd);
            File* x = as_file(o.get());
            if (!x) return o ? -EINVAL : -ENOENT;
            r = nt_open(kSelf, x->h, a, FILE_OPEN, 0, &h.h);
            return r < 0 ? r : f(h.h);
        }
        if (p.special) return -EPERM;
        r = nt_open(p.nt, nullptr, a, FILE_OPEN, link_opt(p, follow) | (p.slash ? FILE_DIRECTORY_FILE : 0), &h.h);
        return r < 0 ? r : f(h.h);
    });
}
int64_t on_fd(int fd, ACCESS_MASK a, auto f) {
    Ref o = get(fd);
    if (!o) return -EBADF;
    File* x = as_file(o.get());
    if (!x) return -EINVAL;
    Handle h;
    const int r = nt_open(kSelf, x->h, a, FILE_OPEN, 0, &h.h);
    return r < 0 ? r : f(h.h);
}

// ---- attributes ---------------------------------------------------------------------------------------------------
Lock g_ea_mu;   // $LXMOD and the xattr streams
int set_ea(HANDLE h, const char* name, uint32_t v) {
    Ea e(v, name);
    IO_STATUS_BLOCK io;
    const NTSTATUS s = NtSetEaFile(h, &io, &e, sizeof e);
    return s < 0 ? nt_errno(s) : 0;
}
int do_chmod(HANDLE h, uint32_t mode) {
    Info i;
    {
        Hold g(g_ea_mu);
        int r = lookup(h, i);
        if (r < 0) return r;
        if (i.type() == S_IFLNK) return -EOPNOTSUPP;
        r = set_ea(h, "$LXMOD", i.type() | (mode & 07777) | (i.xattrs() ? kHasXattr : 0));
        if (r < 0) return r;
    }
    if (watching()) emit((uint64_t)i.id, IN_ATTRIB);
    return 0;
}
int do_chown(HANDLE h, uint32_t uid, uint32_t gid) {
    Info i;
    int r = lookup(h, i);
    if (r == 0 && i.type() == S_IFLNK) return 0;
    if (r == 0 && uid != ~0u) r = set_ea(h, "$LXUID", uid);
    if (r == 0 && gid != ~0u) r = set_ea(h, "$LXGID", gid);
    if (r == 0 && watching()) emit((uint64_t)i.id, IN_ATTRIB);
    return r;
}
int do_times(HANDLE h, const struct timespec* ts) {
    FILE_BASIC_INFO b{};
    const int64_t now = nt_now();
    auto one = [&](const struct timespec& t) -> int64_t { return t.tv_nsec == UTIME_OMIT ? 0 : t.tv_nsec == UTIME_NOW ? now : std::max<int64_t>(from_ts(t), 1); };
    b.LastAccessTime.QuadPart = ts ? one(ts[0]) : now;
    b.LastWriteTime.QuadPart = ts ? one(ts[1]) : now;
    if (!b.LastAccessTime.QuadPart && !b.LastWriteTime.QuadPart) return 0;
    if (!SetFileInformationByHandle(h, FileBasicInfo, &b, sizeof b)) return win_errno(GetLastError());
    if (watching()) { Info i; if (lookup(h, i) == 0) emit((uint64_t)i.id, IN_ATTRIB); }
    return 0;
}

// The stream: "LXA1", bytes that follow, their checksum, then name length, value length, name, value.
using Attrs = std::vector<std::pair<std::string, std::string>>;
const std::wstring kStream = L":lxattr";
uint32_t sum(const char* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)p[i]) * 16777619u;
    return h;
}
int load_attrs(HANDLE base, const std::wstring& name, Attrs& a) {
    Handle h;
    int r = nt_open(name, base, FILE_READ_DATA | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_NON_DIRECTORY_FILE, &h.h);
    if (r == -ENOENT) return 0;
    if (r < 0) return r;
    LARGE_INTEGER z;
    if (!GetFileSizeEx(h.h, &z) || z.QuadPart < 12 || z.QuadPart > (256 << 20)) return 0;
    std::string d((size_t)z.QuadPart, 0);
    const int64_t n = do_read(h.h, d.data(), d.size(), 0);
    uint32_t len, sm;
    if (n < 12 || memcmp(d.data(), "LXA1", 4)) return 0;
    memcpy(&len, &d[4], 4);
    memcpy(&sm, &d[8], 4);
    if (12 + (size_t)len > (size_t)n || sum(&d[12], len) != sm) return 0;   // a write was cut short
    for (size_t at = 12, end = 12 + (size_t)len; at + 8 <= end;) {
        uint32_t nl, vl;
        memcpy(&nl, &d[at], 4);
        memcpy(&vl, &d[at + 4], 4);
        at += 8;
        if (nl > end - at || vl > end - at - nl) break;
        a.emplace_back(d.substr(at, nl), d.substr(at + nl, vl));
        at += nl + vl;
    }
    return 0;
}
int save_attrs(HANDLE base, const Attrs& a, const Info& i) {
    std::string b;
    for (auto& [n, v] : a) {
        const uint32_t nl = (uint32_t)n.size(), vl = (uint32_t)v.size();
        b.append((const char*)&nl, 4);
        b.append((const char*)&vl, 4);
        b += n;
        b += v;
    }
    std::string d = "LXA1";
    const uint32_t len = (uint32_t)b.size(), sm = sum(b.data(), b.size());
    d.append((const char*)&len, 4);
    d.append((const char*)&sm, 4);
    d += b;
    FILE_BASIC_INFO keep{};
    keep.LastWriteTime.QuadPart = keep.LastAccessTime.QuadPart = -1;
    Handle h;
    int r = nt_open(kStream, base, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | DELETE, a.empty() ? FILE_OPEN : FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE, &h.h);
    if (a.empty()) {
        if (r == 0) {
            SetFileInformationByHandle(h.h, FileBasicInfo, &keep, sizeof keep);
            FILE_DISPOSITION_INFO di{TRUE};
            SetFileInformationByHandle(h.h, FileDispositionInfo, &di, sizeof di);
        }
        return i.xattrs() ? set_ea(base, "$LXMOD", i.type() | i.perm()) : 0;
    }
    if (r < 0) return r;
    SetFileInformationByHandle(h.h, FileBasicInfo, &keep, sizeof keep);
    const int64_t w = do_write(h.h, d.data(), d.size(), 0);
    if (w != (int64_t)d.size()) return w < 0 ? (int)w : -ENOSPC;
    set_size(h.h, (int64_t)d.size());
    return i.xattrs() ? 0 : set_ea(base, "$LXMOD", i.type() | i.perm() | kHasXattr);
}
ssize_t give(const std::string& s, void* v, size_t n) {
    if (!n) return (ssize_t)s.size();
    if (n < s.size()) return -ERANGE;
    memcpy(v, s.data(), s.size());
    return (ssize_t)s.size();
}
int64_t xa_read(HANDLE base, const std::wstring& name, const char* key, void* v, size_t n) {   // key null: list
    Attrs a;
    {
        HoldShared g(g_ea_mu);
        const int r = load_attrs(base, name, a);
        if (r < 0) return r;
    }
    std::string all;
    for (auto& [k, x] : a) {
        if (key && k == key) return give(x, v, n);
        if (!key) { all += k; all += '\0'; }
    }
    return key ? -ENODATA : give(all, v, n);
}
int64_t xa_get(const char* path, bool follow, const char* key, void* v, size_t n) {
    return with(AT_FDCWD, path, follow, [&](Path& p) -> int64_t {
        if (p.special == ProcFd) return key ? lx_fgetxattr(p.fd, key, v, n) < 0 ? -errno : 0 : -EOPNOTSUPP;
        if (p.special) return -EOPNOTSUPP;
        Info i;
        const int r = info_of(p, follow, i);
        if (r < 0) return r;
        if (!i.xattrs()) return key ? -ENODATA : 0;
        return xa_read(nullptr, p.nt + kStream, key, v, n);
    });
}
int64_t xa_get(int fd, const char* key, void* v, size_t n) {
    Ref o = get(fd);
    if (!o) return -EBADF;
    File* f = as_file(o.get());
    if (!f) return key ? -EOPNOTSUPP : 0;
    Info i;
    const int r = lookup(f->h, i);
    if (r < 0) return r;
    if (!i.xattrs()) return key ? -ENODATA : 0;
    return xa_read(f->h, kStream, key, v, n);
}
int64_t xa_put(HANDLE h, const char* key, const void* v, size_t n, int fl) {   // v null: remove
    Info i;
    {
        Hold g(g_ea_mu);
        int r = lookup(h, i);
        if (r < 0) return r;
        if (i.type() != S_IFREG && i.type() != S_IFDIR) return v ? -EPERM : -ENODATA;
        Attrs a;
        if (i.xattrs() && (r = load_attrs(h, kStream, a)) < 0) return r;
        auto it = std::find_if(a.begin(), a.end(), [&](auto& x) { return x.first == key; });
        if (!v) {
            if (it == a.end()) return -ENODATA;
            a.erase(it);
        } else if (it != a.end()) {
            if (fl & XATTR_CREATE) return -EEXIST;
            it->second.assign((const char*)v, n);
        } else {
            if (fl & XATTR_REPLACE) return -ENODATA;
            a.emplace_back(key, std::string((const char*)v, n));
        }
        if ((r = save_attrs(h, a, i)) < 0) return r;
    }
    if (watching()) emit((uint64_t)i.id, IN_ATTRIB);
    return 0;
}

// ---- names: make, remove, rename --------------------------------------------------------------------------------
void case_sensitive(HANDLE h) {
    ULONG on = 1;
    IO_STATUS_BLOCK io;
    NtSetInformationFile(h, &io, &on, 4, (FILE_INFORMATION_CLASS)71);   // refused on other file systems: fine
}
int64_t do_mkdir(int dir, const char* s, uint32_t mode) {
    return with(dir, s, false, [&](Path& p) -> int64_t {
        if (p.special || p.nt.size() == 6) return -EEXIST;
        const Ea ea(S_IFDIR | (mode & 07777 & ~g_umask.load()));
        Handle h;
        const int r = nt_open(p.nt, nullptr, GENERIC_READ | GENERIC_WRITE, FILE_CREATE, FILE_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT, &h.h, &ea);
        if (r < 0) return r;
        case_sensitive(h.h);
        if (watching()) emit_parent(p.nt, IN_CREATE, true);
        return 0;
    });
}
int64_t make_node(int dir, const char* s, ULONG tag, const std::string& body, uint32_t mode, uint64_t* ino = nullptr) {
    return with(dir, s, false, [&](Path& p) -> int64_t {
        if (p.special || p.nt.size() == 6) return -EEXIST;
        const Ea ea(mode);
        Handle h;
        int r = nt_open(p.nt, nullptr, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_CREATE, FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT, &h.h, &ea);
        if (r < 0) return r;
        if (tag && (r = set_reparse(h.h, tag, body)) < 0) {
            FILE_DISPOSITION_INFO di{TRUE};
            SetFileInformationByHandle(h.h, FileDispositionInfo, &di, sizeof di);
            return r;
        }
        Info i;
        if (ino && lookup(h.h, i) == 0) *ino = (uint64_t)i.id;
        if (watching()) emit_parent(p.nt, IN_CREATE, false);
        return 0;
    });
}
int64_t do_unlink(int dir, const char* s, bool rmdir) {
    return with(dir, s, false, [&](Path& p) -> int64_t {
        if (p.special) return -EPERM;
        if (p.nt.size() == 6) return -EBUSY;
        if (!rmdir && p.slash) return -ENOTDIR;
        Handle h;
        int r = nt_open(p.nt, nullptr, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN,
                        FILE_OPEN_REPARSE_POINT | (rmdir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE), &h.h);
        if (r < 0) return r;
        Info i{};
        const bool w = watching();
        if (w) lookup(h.h, i);
        ULONG fl = 1 | 2 | 0x10;   // delete, POSIX semantics, ignore read-only
        IO_STATUS_BLOCK io;
        const NTSTATUS st = NtSetInformationFile(h.h, &io, &fl, 4, (FILE_INFORMATION_CLASS)64);
        if (st < 0) return nt_errno(st);
        if (w) {
            emit((uint64_t)i.id, IN_ATTRIB);
            emit_parent(p.nt, IN_DELETE, rmdir);
        }
        return 0;
    });
}
int nt_rename(HANDLE h, const std::wstring& to, bool replace, bool link) {
    std::string b(24 + to.size() * 2, 0);
    const ULONG fl = link ? 0 : 2 | 0x40 | (replace ? 1 : 0);   // POSIX semantics, ignore read-only
    const ULONG n = (ULONG)(to.size() * 2);
    memcpy(&b[0], &fl, 4);
    memcpy(&b[16], &n, 4);
    memcpy(&b[20], to.data(), n);
    NTSTATUS s;
    for (int tries = 0;; tries++) {
        IO_STATUS_BLOCK io;
        s = NtSetInformationFile(h, &io, b.data(), (ULONG)b.size(), (FILE_INFORMATION_CLASS)(link ? 11 : 65));
        if (s != kSharing && !(s == (NTSTATUS)0xC0000022 && !link && tries < 5)) break;
        if (tries >= 20) break;
        Sleep(2);
    }
    return s < 0 ? nt_errno(s) : 0;
}
std::atomic<uint32_t> g_cookie{1};
int64_t do_rename(int fd, const char* from, int td, const char* to, unsigned flags) {
    if ((flags & RENAME_NOREPLACE) && (flags & RENAME_EXCHANGE)) return -EINVAL;
    return with(fd, from, false, [&](Path& a) -> int64_t {
        if (a.special || a.nt.size() == 6) return -EBUSY;
        Handle h;
        int r = nt_open(a.nt, nullptr, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, &h.h);
        if (r < 0) return r;
        Info i;
        if ((r = lookup(h.h, i)) < 0) return r;
        if (a.slash && !i.dir()) return -ENOTDIR;
        int64_t inner = with(td, to, false, [&](Path& b) -> int64_t {
            if (b.special || b.nt.size() == 6) return -EBUSY;
            Info j;
            r = lookup(b.nt, j);
            if (r < 0 && r != -ENOENT) return r;
            const bool there = r == 0;
            if (b.slash && !i.dir()) return -ENOTDIR;
            if ((flags & RENAME_NOREPLACE) && there) return -EEXIST;
            if (flags & RENAME_EXCHANGE) {
                if (!there) return -ENOENT;
                if (i.id == j.id) return 0;
                Handle k;
                if ((r = nt_open(b.nt, nullptr, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, &k.h)) < 0) return r;
                const std::wstring tmp = b.nt + L".x" + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(g_cookie++);
                if ((r = nt_rename(k.h, tmp, false, false)) < 0) return r;
                if ((r = nt_rename(h.h, b.nt, false, false)) < 0) { nt_rename(k.h, b.nt, false, false); return r; }
                if ((r = nt_rename(k.h, a.nt, false, false)) < 0) {
                    nt_rename(h.h, a.nt, false, false);
                    nt_rename(k.h, b.nt, false, false);
                    return r;
                }
            } else {
                if (there) {
                    if (i.id == j.id && i.type() != S_IFDIR && a.nt != b.nt && i.links > 1) return 0;   // two links to one file
                    if (i.dir() && !j.dir()) return -ENOTDIR;
                    if (!i.dir() && j.dir()) return -EISDIR;
                }
                if (i.dir() && b.nt.size() > a.nt.size() && b.nt.compare(0, a.nt.size(), a.nt) == 0 && b.nt[a.nt.size()] == L'\\') return -EINVAL;
                if (there && j.dir() && i.id != j.id && (r = (int)do_unlink(AT_FDCWD, unixy(b.nt).c_str(), true)) < 0) return r;
                if ((r = nt_rename(h.h, b.nt, true, false)) < 0) {
                    if (r == -EACCES) fprintf(stderr, "lx: rename refused: %ls -> %ls\n", a.nt.c_str(), b.nt.c_str());
                    return r;
                }
            }
            if (watching()) {
                const uint32_t c = g_cookie++;
                if (there && !(flags & RENAME_EXCHANGE)) emit((uint64_t)j.id, IN_ATTRIB);
                emit_parent(a.nt, IN_MOVED_FROM, i.dir(), c);
                emit_parent(b.nt, IN_MOVED_TO, i.dir(), c);
                emit((uint64_t)i.id, IN_MOVE_SELF);
                if (flags & RENAME_EXCHANGE) emit((uint64_t)j.id, IN_MOVE_SELF);
            }
            return 0;
        });
        return inner;
    });
}
int64_t do_link(int fd, const char* from, int td, const char* to, int flags) {
    return on_path(fd, from, flags & AT_SYMLINK_FOLLOW, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, [&](HANDLE h) -> int64_t {
        Info i;
        int r = lookup(h, i);
        if (r < 0) return r;
        if (i.dir()) return -EPERM;
        return with(td, to, false, [&](Path& b) -> int64_t {
            if (b.special || b.nt.size() == 6) return -EEXIST;
            const int e = nt_rename(h, b.nt, false, true);
            if (e == 0 && watching()) {
                emit((uint64_t)i.id, IN_ATTRIB);
                emit_parent(b.nt, IN_CREATE, false);
            }
            return e;
        });
    });
}
int64_t do_truncate(HANDLE h, int64_t n) {
    if (n < 0) return -EINVAL;
    LARGE_INTEGER z{};
    GetFileSizeEx(h, &z);
    if (n - z.QuadPart > (16 << 20)) {   // disk images: no space for what is never written
        DWORD got;
        DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &got, nullptr);
    }
    const int r = set_size(h, n);
    if (r == 0 && watching()) { Info i; if (lookup(h, i) == 0) emit((uint64_t)i.id, IN_MODIFY); }
    return r;
}
int64_t volume(const std::wstring& nt, struct lx_statvfs* st) {
    ULARGE_INTEGER avail, total, all_free;
    const wchar_t root[] = {drive_of(nt), L':', L'\\', 0};
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &all_free)) return win_errno(GetLastError());
    memset(st, 0, sizeof *st);
    st->f_bsize = st->f_frsize = 4096;
    st->f_blocks = total.QuadPart / 4096;
    st->f_bfree = all_free.QuadPart / 4096;
    st->f_bavail = avail.QuadPart / 4096;
    st->f_files = 1u << 28;
    st->f_ffree = st->f_favail = 1u << 27;
    st->f_fsid = 0x800u + drive_of(nt);
    st->f_namemax = 255;
    return 0;
}
void to_statfs(const struct lx_statvfs& v, struct lx_statfs* st) {
    memset(st, 0, sizeof *st);
    st->f_type = 0x5346544e;
    st->f_bsize = st->f_frsize = 4096;
    st->f_blocks = v.f_blocks;
    st->f_bfree = v.f_bfree;
    st->f_bavail = v.f_bavail;
    st->f_files = v.f_files;
    st->f_ffree = v.f_ffree;
    st->f_fsid.val[0] = (int)v.f_fsid;
    st->f_namelen = 255;
}
}  // namespace

// ---- for the rest of the layer ------------------------------------------------------------------------------------
std::string utf8(const wchar_t* w, size_t n) {
    if (!n) return {};
    std::string s((size_t)WideCharToMultiByte(CP_UTF8, 0, w, (int)n, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w, (int)n, s.data(), (int)s.size(), nullptr, nullptr);
    return s;
}
std::wstring wide(const char* s, size_t n) {
    if (!n) return {};
    std::wstring w((size_t)MultiByteToWideChar(CP_UTF8, 0, s, (int)n, nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s, (int)n, w.data(), (int)w.size());
    return w;
}
int win_errno(DWORD e) {
    switch (e) {
    case 0: return 0;
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME:
    case ERROR_INVALID_DRIVE: case ERROR_BAD_NETPATH: case ERROR_DELETE_PENDING: case ERROR_MOD_NOT_FOUND: return -ENOENT;
    case ERROR_ACCESS_DENIED: case ERROR_WRITE_PROTECT: case ERROR_PRIVILEGE_NOT_HELD: return -EACCES;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return -EEXIST;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: case ERROR_COMMITMENT_LIMIT: case ERROR_NO_SYSTEM_RESOURCES: return -ENOMEM;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return -ENOSPC;
    case ERROR_DIR_NOT_EMPTY: return -ENOTEMPTY;
    case ERROR_DIRECTORY: return -ENOTDIR;
    case ERROR_SHARING_VIOLATION: case ERROR_BUSY: return -EBUSY;
    case ERROR_LOCK_VIOLATION: case ERROR_IO_PENDING: return -EAGAIN;
    case ERROR_USER_MAPPED_FILE: return -EBUSY;
    case ERROR_NOT_SAME_DEVICE: return -EXDEV;
    case ERROR_TOO_MANY_LINKS: return -EMLINK;
    case ERROR_FILENAME_EXCED_RANGE: return -ENAMETOOLONG;
    case ERROR_NOACCESS: case ERROR_INVALID_ADDRESS: return -EFAULT;
    case ERROR_INVALID_HANDLE: return -EBADF;
    case ERROR_NOT_SUPPORTED: case ERROR_INVALID_FUNCTION: return -EOPNOTSUPP;
    case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: return -EPIPE;
    case ERROR_BAD_EXE_FORMAT: return -ENOEXEC;
    case ERROR_INVALID_PARAMETER: case ERROR_NEGATIVE_SEEK: return -EINVAL;
    case ERROR_CANT_ACCESS_FILE: return kReparse;
    }
    return -EIO;
}
int nt_errno(NTSTATUS s) {
    switch ((ULONG)s) {
    case 0xC0000279: return kReparse;
    case 0xC000003A: return kNoParent;
    case 0xC0000034: case 0xC0000033: case 0xC000003B: case 0xC0000056: case 0xC000000F: case 0xC000000E: return -ENOENT;
    case 0xC00000BA: return -EISDIR;
    case 0xC0000103: return -ENOTDIR;
    case 0xC0000035: return -EEXIST;
    case 0xC0000101: return -ENOTEMPTY;
    case 0xC0000243: return -EBUSY;
    case 0xC0000121: return -EACCES;   // STATUS_CANNOT_DELETE
    case 0xC0000005: case 0xC00000E8: return -EFAULT;
    case 0xC00000BB: case 0xC0000010: return -EOPNOTSUPP;
    case 0xC00000D4: return -EXDEV;
    case 0xC0000106: return -ENAMETOOLONG;
    }
    static const auto conv = (ULONG(NTAPI*)(NTSTATUS))(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError");
    return win_errno(conv(s));
}
std::string posix_path(const std::wstring& win) {
    std::wstring w(win.size() + 32768, 0);
    w.resize(GetFullPathNameW(win.c_str(), (DWORD)w.size(), w.data(), nullptr));
    while (w.size() > 3 && w.back() == L'\\') w.pop_back();
    if (w.size() == 3) w.pop_back();
    if (!w.empty()) w[0] = towupper(w[0]);
    return unixy(L"\\??\\" + w);
}
std::wstring native(const char* path) {
    std::wstring out;
    with(AT_FDCWD, path, true, [&](Path& p) -> int64_t {
        if (p.special) { out = L"NUL"; return 0; }
        Info i;
        const int r = info_of(p, true, i);
        if (r == kReparse) return r;
        out = p.nt.substr(4);
        if (out.size() == 2) out += L'\\';
        return 0;
    });
    return out;
}
HANDLE file_handle(Obj* o) { File* f = as_file(o); return f ? f->h : nullptr; }
int64_t file_pread(Obj* o, void* b, size_t n, int64_t off) {
    File* f = as_file(o);
    if (!f) {
        if (o->kind != Kind::Null) return -ESPIPE;
        const lx_iovec v{b, n};
        return o->readv(&v, 1);
    }
    return f->dir ? -EISDIR : do_read(f->h, b, n, off);
}
int64_t file_pwrite(Obj* o, const void* b, size_t n, int64_t off) {
    File* f = as_file(o);
    if (!f) return o->kind == Kind::Null ? (int64_t)n : -ESPIPE;
    const int64_t r = do_write(f->h, b, n, (f->flags & O_APPEND) ? -1 : off);
    if (r > 0) f->wrote();
    return r;
}
int make_socket_node(const char* path, uint32_t mode, uint64_t* ino) {
    return (int)make_node(AT_FDCWD, path, kTagSock, {}, S_IFSOCK | (mode & 07777 & ~g_umask.load()), ino);
}
int node_id(const char* path, uint32_t* mode, uint64_t* ino) {
    struct lx_stat st;
    const int r = (int)do_stat(AT_FDCWD, path, true, &st);
    if (r < 0) return r;
    *mode = st.st_mode;
    *ino = st.st_ino;
    return 0;
}
}  // namespace lx
using namespace lx;

struct lx_DIR {
    int fd;
    bool restart = true, end = false;
    size_t at = 0;
    lx_dirent ent;
    alignas(8) char buf[32 << 10];
};

extern "C" {
// ---- descriptors ----
int lx_openat(int dir, const char* path, int fl, ...) {
    va_list ap;
    va_start(ap, fl);
    const uint32_t mode = (fl & O_CREAT) ? va_arg(ap, unsigned) : 0;
    va_end(ap);
    return ret(open_fd(dir, path, fl, mode));
}
int lx_open(const char* path, int fl, ...) {
    va_list ap;
    va_start(ap, fl);
    const uint32_t mode = (fl & O_CREAT) ? va_arg(ap, unsigned) : 0;
    va_end(ap);
    return ret(open_fd(AT_FDCWD, path, fl, mode));
}
int lx_creat(const char* path, uint32_t mode) { return ret(open_fd(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode)); }
lx_off_t lx_lseek(int fd, lx_off_t off, int whence) {
    Ref o = get(fd);
    if (!o) return ret((lx_off_t)-EBADF);
    File* f = as_file(o.get());
    if (!f) return o->kind == Kind::Null ? 0 : ret((lx_off_t)-ESPIPE);
    Hold g(f->pos_mu);
    LARGE_INTEGER z{};
    if (whence != SEEK_SET && whence != SEEK_CUR) GetFileSizeEx(f->h, &z);
    int64_t to;
    switch (whence) {
    case SEEK_SET: to = off; break;
    case SEEK_CUR: to = f->pos + off; break;
    case SEEK_END: to = z.QuadPart + off; break;
    case SEEK_DATA: if (off < 0 || off >= z.QuadPart) return ret((lx_off_t)-ENXIO); to = off; break;
    case SEEK_HOLE: if (off < 0 || off >= z.QuadPart) return ret((lx_off_t)-ENXIO); to = z.QuadPart; break;
    default: return ret((lx_off_t)-EINVAL);
    }
    if (to < 0) return ret((lx_off_t)-EINVAL);
    return f->pos = to;
}
int lx_fsync(int fd) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    File* f = as_file(o.get());
    if (!f) return o->kind == Kind::Null ? 0 : ret(-EINVAL);
    if (!f->writable()) return 0;
    // As Darwin's fsync: to the drive, without making the drive empty its cache.
    IO_STATUS_BLOCK io;
    const NTSTATUS s = NtFlushBuffersFileEx(f->h, 2, nullptr, 0, &io);
    return s < 0 ? ret(nt_errno(s)) : 0;
}
int lx_fdatasync(int fd) { return lx_fsync(fd); }
void lx_sync(void) {}
int lx_ftruncate(int fd, lx_off_t n) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    File* f = as_file(o.get());
    if (!f || !f->writable() || f->dir) return ret(-EINVAL);
    return (int)ret(do_truncate(f->h, n));
}
int lx_truncate(const char* path, lx_off_t n) {
    struct lx_stat st;
    const int64_t r = do_stat(AT_FDCWD, path, true, &st);
    if (r < 0) return (int)ret(r);
    if ((st.st_mode & S_IFMT) == S_IFDIR) return ret(-EISDIR);
    return (int)ret(on_path(AT_FDCWD, path, true, GENERIC_WRITE | FILE_READ_ATTRIBUTES, [&](HANDLE h) -> int64_t { return do_truncate(h, n); }));
}
int lx_fallocate(int fd, int mode, lx_off_t off, lx_off_t len) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    File* f = as_file(o.get());
    if (!f || !f->writable()) return ret(-EBADF);
    if (off < 0 || len <= 0) return ret(-EINVAL);
    LARGE_INTEGER z{};
    GetFileSizeEx(f->h, &z);
    if (mode == 3 || mode == 0x10 || mode == 0x11) {   // punch a hole, or zero a range
        FILE_ZERO_DATA_INFORMATION d;
        d.FileOffset.QuadPart = off;
        d.BeyondFinalZero.QuadPart = std::min<int64_t>(off + len, std::max<int64_t>(z.QuadPart, off));
        DWORD got;
        if (mode == 3) DeviceIoControl(f->h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &got, nullptr);
        if (!DeviceIoControl(f->h, FSCTL_SET_ZERO_DATA, &d, sizeof d, nullptr, 0, &got, nullptr)) return ret(win_errno(GetLastError()));
        if (mode != 0x10 || off + len <= z.QuadPart) return 0;
    } else if (mode == 1) {
        return 0;
    } else if (mode) {
        return ret(-EOPNOTSUPP);
    }
    return off + len > z.QuadPart ? ret(set_size(f->h, off + len)) : 0;
}
int lx_posix_fallocate(int fd, lx_off_t off, lx_off_t len) {
    const int e = errno, r = lx_fallocate(fd, 0, off, len) ? errno : 0;
    errno = e;
    return r;
}
int lx_posix_fadvise(int, lx_off_t, lx_off_t, int) { return 0; }
ssize_t lx_copy_file_range(int in, lx_off_t* ioff, int out, lx_off_t* ooff, size_t n, unsigned) {
    std::unique_ptr<char[]> b(new char[1 << 20]);
    ssize_t t = 0;
    while (n) {
        const size_t k = std::min<size_t>(n, 1 << 20);
        const ssize_t r = ioff ? lx_pread(in, b.get(), k, *ioff) : lx_read(in, b.get(), k);
        if (r <= 0) return t ? t : r;
        ssize_t done = 0;
        while (done < r) {
            const ssize_t w = ooff ? lx_pwrite(out, b.get() + done, (size_t)(r - done), *ooff) : lx_write(out, b.get() + done, (size_t)(r - done));
            if (w <= 0) {
                if (!ioff) lx_lseek(in, done - r, SEEK_CUR);
                return t + done ? t + done : w;
            }
            done += w;
            if (ooff) *ooff += w;
            if (ioff) *ioff += w;
        }
        t += r;
        n -= (size_t)r;
    }
    return t;
}
ssize_t lx_sendfile(int out, int in, lx_off_t* off, size_t n) { return lx_copy_file_range(in, off, out, nullptr, n, 0); }
int lx_memfd_create(const char*, unsigned fl) {
    static std::atomic<uint32_t> serial{0};
    const std::wstring nt = temp_dir() + L"\\purplish-mem-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(serial++);
    HANDLE h;
    const int r = nt_open(nt, nullptr, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_CREATE, FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &h);
    if (r < 0) return ret(r == kNoParent ? -ENOENT : r);
    File* f = new File(h, nt, O_RDWR, false);
    f->memfd = true;
    return ret(install(f, fl & 1));
}
int lx_flock(int fd, int op) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    File* f = as_file(o.get());
    if (!f) return 0;
    OVERLAPPED v{};
    v.OffsetHigh = 0x40000000;
    const int what = op & ~LOCK_NB;
    if (what != LOCK_SH && what != LOCK_EX && what != LOCK_UN) return ret(-EINVAL);
    HANDLE h = f->h;
    if (f->dir) {
        Hold g(f->pos_mu);
        if (!f->dir_lock) {
            const int r = nt_open(f->nt + L":lxlock", nullptr, GENERIC_READ, FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE, &f->dir_lock);
            if (r < 0) return f->dir_lock = nullptr, ret(r == kNoParent ? -ENOENT : r);
        }
        h = f->dir_lock;
    }
    UnlockFileEx(h, 0, 1, 0, &v);
    if (what == LOCK_UN) return 0;
    for (;;) {
        OVERLAPPED w{};
        w.OffsetHigh = 0x40000000;
        if (LockFileEx(h, LOCKFILE_FAIL_IMMEDIATELY | (what == LOCK_EX ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, 1, 0, &w)) return 0;
        const DWORD e = GetLastError();
        if (e != ERROR_LOCK_VIOLATION && e != ERROR_IO_PENDING) return ret(win_errno(e));
        if (op & LOCK_NB) return ret(-EAGAIN);
        if (me().take_intr()) return ret(-EINTR);
        Sleep(2);
    }
}

// ---- stat ----
int lx_stat(const char* path, struct lx_stat* st) { return (int)ret(do_stat(AT_FDCWD, path, true, st)); }
int lx_lstat(const char* path, struct lx_stat* st) { return (int)ret(do_stat(AT_FDCWD, path, false, st)); }
int lx_fstat(int fd, struct lx_stat* st) {
    Ref o = get(fd);
    return ret(o ? o->stat(st) : -EBADF);
}
int lx_fstatat(int dir, const char* path, struct lx_stat* st, int fl) {
    if ((fl & AT_EMPTY_PATH) && path && !*path) return lx_fstat(dir, st);
    return (int)ret(do_stat(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), st));
}
int lx_statx(int dir, const char* path, int fl, unsigned, struct lx_statx* x) {
    Info i;
    int64_t r;
    if ((fl & AT_EMPTY_PATH) && path && !*path) {
        Ref o = get(dir);
        if (!o) return ret(-EBADF);
        File* f = as_file(o.get());
        r = f ? lookup(f->h, i) : -EINVAL;
    } else {
        r = with(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), [&](Path& p) -> int64_t {
            return p.special ? -EINVAL : info_of(p, !(fl & AT_SYMLINK_NOFOLLOW), i);
        });
    }
    memset(x, 0, sizeof *x);
    if (r == -EINVAL) return 0;   // no birth time
    if (r < 0) return (int)ret(r);
    auto put = [](struct lx_statx_timestamp& t, int64_t v) { const struct timespec s = to_ts(v); t.tv_sec = s.tv_sec; t.tv_nsec = (uint32_t)s.tv_nsec; };
    put(x->stx_btime, i.ctime);
    put(x->stx_atime, i.atime);
    put(x->stx_mtime, i.wtime);
    put(x->stx_ctime, i.chtime);
    x->stx_mask = STATX_BTIME;
    x->stx_blksize = 4096;
    return 0;
}
int lx_fstatvfs(int fd, struct lx_statvfs* st) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    File* f = as_file(o.get());
    return (int)ret(volume(f ? f->nt : std::wstring(), st));
}
int lx_statvfs(const char* path, struct lx_statvfs* st) {
    return (int)ret(with(AT_FDCWD, path, true, [&](Path& p) -> int64_t {
        Info i;
        if (!p.special) { const int r = info_of(p, true, i); if (r < 0) return r; }
        return volume(p.nt, st);
    }));
}
int lx_statfs(const char* path, struct lx_statfs* st) {
    struct lx_statvfs v;
    if (lx_statvfs(path, &v)) return -1;
    to_statfs(v, st);
    return 0;
}
int lx_fstatfs(int fd, struct lx_statfs* st) {
    struct lx_statvfs v;
    if (lx_fstatvfs(fd, &v)) return -1;
    to_statfs(v, st);
    return 0;
}
int lx_faccessat(int dir, const char* path, int mode, int fl) {
    struct lx_stat st;
    const int64_t r = do_stat(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), &st);
    if (r < 0) return (int)ret(r);
    return ((st.st_mode >> 6) & (uint32_t)mode & 7) == ((uint32_t)mode & 7) ? 0 : ret(-EACCES);
}
int lx_access(const char* path, int mode) { return lx_faccessat(AT_FDCWD, path, mode, 0); }

// ---- attributes ----
int lx_fchmodat(int dir, const char* path, uint32_t mode, int fl) {
    return (int)ret(on_path(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), kSetAttr, [&](HANDLE h) -> int64_t { return do_chmod(h, mode); }));
}
int lx_chmod(const char* path, uint32_t mode) { return lx_fchmodat(AT_FDCWD, path, mode, 0); }
int lx_fchmod(int fd, uint32_t mode) { return (int)ret(on_fd(fd, kSetAttr, [&](HANDLE h) -> int64_t { return do_chmod(h, mode); })); }
int lx_fchownat(int dir, const char* path, uint32_t u, uint32_t g, int fl) {
    return (int)ret(on_path(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), kSetAttr, [&](HANDLE h) -> int64_t { return do_chown(h, u, g); }));
}
int lx_chown(const char* path, uint32_t u, uint32_t g) { return lx_fchownat(AT_FDCWD, path, u, g, 0); }
int lx_lchown(const char* path, uint32_t u, uint32_t g) { return lx_fchownat(AT_FDCWD, path, u, g, AT_SYMLINK_NOFOLLOW); }
int lx_fchown(int fd, uint32_t u, uint32_t g) { return (int)ret(on_fd(fd, kSetAttr, [&](HANDLE h) -> int64_t { return do_chown(h, u, g); })); }
int lx_utimensat(int dir, const char* path, const struct timespec ts[2], int fl) {
    if (!path) return lx_futimens(dir, ts);
    return (int)ret(on_path(dir, path, !(fl & AT_SYMLINK_NOFOLLOW), kSetAttr, [&](HANDLE h) -> int64_t { return do_times(h, ts); }));
}
int lx_futimens(int fd, const struct timespec ts[2]) { return (int)ret(on_fd(fd, kSetAttr, [&](HANDLE h) -> int64_t { return do_times(h, ts); })); }
static const struct timespec* from_tv(const struct timeval* tv, struct timespec ts[2]) {
    if (!tv) return nullptr;
    for (int i = 0; i < 2; i++) { ts[i].tv_sec = tv[i].tv_sec; ts[i].tv_nsec = (long)tv[i].tv_usec * 1000; }
    return ts;
}
int lx_utimes(const char* path, const struct timeval tv[2]) { struct timespec ts[2]; return lx_utimensat(AT_FDCWD, path, from_tv(tv, ts), 0); }
int lx_lutimes(const char* path, const struct timeval tv[2]) { struct timespec ts[2]; return lx_utimensat(AT_FDCWD, path, from_tv(tv, ts), AT_SYMLINK_NOFOLLOW); }
int lx_futimes(int fd, const struct timeval tv[2]) { struct timespec ts[2]; return lx_futimens(fd, from_tv(tv, ts)); }
int lx_utime(const char* path, const struct lx_utimbuf* t) {
    struct timespec ts[2] = {};
    if (t) { ts[0].tv_sec = t->actime; ts[1].tv_sec = t->modtime; }
    return lx_utimensat(AT_FDCWD, path, t ? ts : nullptr, 0);
}
uint32_t lx_umask(uint32_t m) { return g_umask.exchange(m & 0777); }

ssize_t lx_getxattr(const char* p, const char* k, void* v, size_t n) { return (ssize_t)ret(xa_get(p, true, k, v, n)); }
ssize_t lx_lgetxattr(const char* p, const char* k, void* v, size_t n) { return (ssize_t)ret(xa_get(p, false, k, v, n)); }
ssize_t lx_fgetxattr(int fd, const char* k, void* v, size_t n) { return (ssize_t)ret(xa_get(fd, k, v, n)); }
ssize_t lx_listxattr(const char* p, char* l, size_t n) { return (ssize_t)ret(xa_get(p, true, nullptr, l, n)); }
ssize_t lx_llistxattr(const char* p, char* l, size_t n) { return (ssize_t)ret(xa_get(p, false, nullptr, l, n)); }
ssize_t lx_flistxattr(int fd, char* l, size_t n) { return (ssize_t)ret(xa_get(fd, nullptr, l, n)); }
static int xa_set_path(const char* p, bool follow, const char* k, const void* v, size_t n, int fl) {
    return (int)ret(on_path(AT_FDCWD, p, follow, kSetAttr, [&](HANDLE h) -> int64_t { return xa_put(h, k, v, n, fl); }));
}
int lx_setxattr(const char* p, const char* k, const void* v, size_t n, int fl) { return xa_set_path(p, true, k, v ? v : "", n, fl); }
int lx_lsetxattr(const char* p, const char* k, const void* v, size_t n, int fl) { return xa_set_path(p, false, k, v ? v : "", n, fl); }
int lx_fsetxattr(int fd, const char* k, const void* v, size_t n, int fl) {
    return (int)ret(on_fd(fd, kSetAttr, [&](HANDLE h) -> int64_t { return xa_put(h, k, v ? v : "", n, fl); }));
}
int lx_removexattr(const char* p, const char* k) { return xa_set_path(p, true, k, nullptr, 0, 0); }
int lx_lremovexattr(const char* p, const char* k) { return xa_set_path(p, false, k, nullptr, 0, 0); }
int lx_fremovexattr(int fd, const char* k) { return (int)ret(on_fd(fd, kSetAttr, [&](HANDLE h) -> int64_t { return xa_put(h, k, nullptr, 0, 0); })); }

// ---- names ----
int lx_mkdirat(int dir, const char* path, uint32_t mode) { return (int)ret(do_mkdir(dir, path, mode)); }
int lx_mkdir(const char* path, uint32_t mode) { return (int)ret(do_mkdir(AT_FDCWD, path, mode)); }
int lx_mkfifo(const char* path, uint32_t mode) {
    return (int)ret(make_node(AT_FDCWD, path, kTagFifo, {}, S_IFIFO | (mode & 07777 & ~g_umask.load())));
}
int lx_mknod(const char* path, uint32_t mode, uint64_t) {
    if ((mode & S_IFMT) == S_IFIFO) return lx_mkfifo(path, mode);
    if ((mode & S_IFMT) != S_IFREG && (mode & S_IFMT) != 0) return ret(-EPERM);
    return (int)ret(make_node(AT_FDCWD, path, 0, {}, S_IFREG | (mode & 07777 & ~g_umask.load())));
}
int lx_rmdir(const char* path) { return (int)ret(do_unlink(AT_FDCWD, path, true)); }
int lx_unlink(const char* path) { return (int)ret(do_unlink(AT_FDCWD, path, false)); }
int lx_unlinkat(int dir, const char* path, int fl) { return (int)ret(do_unlink(dir, path, fl & AT_REMOVEDIR)); }
int lx_linkat(int fd, const char* from, int td, const char* to, int fl) { return (int)ret(do_link(fd, from, td, to, fl)); }
int lx_link(const char* from, const char* to) { return (int)ret(do_link(AT_FDCWD, from, AT_FDCWD, to, 0)); }
int lx_symlinkat(const char* target, int dir, const char* path) {
    if (!target || !*target) return ret(-ENOENT);
    std::string body(4, 0);
    body[0] = 2;   // version
    body += target;
    return (int)ret(make_node(dir, path, kTagLink, body, S_IFLNK | 0777));
}
int lx_symlink(const char* target, const char* path) { return lx_symlinkat(target, AT_FDCWD, path); }
ssize_t lx_readlinkat(int dir, const char* path, char* out, size_t n) {
    std::string to;
    if (path && !strcmp(path, "/proc/self/exe")) {
        wchar_t w[1024];
        const DWORD len = GetModuleFileNameW(nullptr, w, 1024);
        to = posix_path(std::wstring(w, len));
        n = std::min(n, to.size());
        memcpy(out, to.data(), n);
        return (ssize_t)n;
    }
    const int64_t r = with(dir, path, false, [&](Path& p) -> int64_t {
        if (p.special == ProcFd) {
            Ref o = get(p.fd);
            if (!o) return -ENOENT;
            to = o->name();
            return 0;
        }
        if (p.special) return -EINVAL;
        Info i;
        const int e = lookup(p.nt, i);
        if (e < 0) return e;
        return i.type() == S_IFLNK ? read_link(p.nt, to) : -EINVAL;
    });
    if (r < 0) return (ssize_t)ret(r);
    n = std::min(n, to.size());
    memcpy(out, to.data(), n);
    return (ssize_t)n;
}
ssize_t lx_readlink(const char* path, char* out, size_t n) { return lx_readlinkat(AT_FDCWD, path, out, n); }
int lx_renameat2(int fd, const char* from, int td, const char* to, unsigned fl) { return (int)ret(do_rename(fd, from, td, to, fl)); }
int lx_renameat(int fd, const char* from, int td, const char* to) { return (int)ret(do_rename(fd, from, td, to, 0)); }
char* lx_realpath(const char* path, char* out) {
    std::string r;
    const int64_t e = with(AT_FDCWD, path, true, [&](Path& p) -> int64_t {
        if (p.special) { r = path; return 0; }
        const int w = walk(p, true);   // links anywhere in it
        if (w < 0) return w;
        if (p.special) { r = "/dev/null"; return 0; }
        Info i;
        const int l = lookup(p.nt, i);
        if (l < 0) return l;
        if (p.slash && !i.dir()) return -ENOTDIR;
        r = unixy(p.nt);
        return 0;
    });
    if (e < 0) { ret(e); return nullptr; }
    if (!out) return _strdup(r.c_str());
    if (r.size() >= 4096) { errno = ENAMETOOLONG; return nullptr; }
    return strcpy(out, r.c_str());
}
char* lx_getcwd(char* out, size_t n) {
    std::string s;
    { HoldShared g(g_cwd_mu); s = unixy(g_cwd); }
    if (!out) return _strdup(s.c_str());
    if (s.size() >= n) { errno = ERANGE; return nullptr; }
    return strcpy(out, s.c_str());
}
int lx_chdir(const char* path) {
    return (int)ret(with(AT_FDCWD, path, true, [&](Path& p) -> int64_t {
        if (p.special) return -ENOTDIR;
        Info i;
        const int r = info_of(p, true, i);
        if (r < 0) return r;
        if (!i.dir()) return -ENOTDIR;
        Hold g(g_cwd_mu);
        g_cwd = p.nt;
        return 0;
    }));
}
int lx_native_path(const char* path, char* out, size_t n) {
    const std::wstring w = native(path);
    if (w.empty()) return -1;
    const std::string s = utf8(w.data(), w.size());
    if (s.size() >= n) { errno = ENAMETOOLONG; return -1; }
    strcpy(out, s.c_str());
    return 0;
}
static bool fill_template(char* t, size_t suffix = 0) {
    const size_t n = strlen(t);
    if (n < 6 + suffix || strncmp(t + n - 6 - suffix, "XXXXXX", 6)) { errno = EINVAL; return false; }
    return true;
}
static void randomize(char* x) {
    static const char kSet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int i = 0; i < 6; i++) x[i] = kSet[lx_arc4random_uniform(62)];
}
int lx_mkostemp(char* t, int fl) {
    if (!fill_template(t)) return -1;
    for (int i = 0; i < 100; i++) {
        randomize(t + strlen(t) - 6);
        const int fd = open_fd(AT_FDCWD, t, O_RDWR | O_CREAT | O_EXCL | fl, 0600);
        if (fd != -EEXIST) return ret(fd);
    }
    return ret(-EEXIST);
}
int lx_mkstemp(char* t) { return lx_mkostemp(t, 0); }
char* lx_mkdtemp(char* t) {
    if (!fill_template(t)) return nullptr;
    for (int i = 0; i < 100; i++) {
        randomize(t + strlen(t) - 6);
        const int64_t r = do_mkdir(AT_FDCWD, t, 0700);
        if (r == 0) return t;
        if (r != -EEXIST) { ret(r); return nullptr; }
    }
    errno = EEXIST;
    return nullptr;
}

// ---- directories ----
struct lx_DIR* lx_fdopendir(int fd) {
    Ref o = get(fd);
    File* f = as_file(o.get());
    if (!o) { errno = EBADF; return nullptr; }
    if (!f || !f->dir) { errno = ENOTDIR; return nullptr; }
    lx_DIR* d = new lx_DIR;
    d->fd = fd;
    return d;
}
struct lx_DIR* lx_opendir(const char* path) {
    const int fd = open_fd(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) { ret(fd); return nullptr; }
    return lx_fdopendir(fd);
}
struct lx_dirent* lx_readdir(struct lx_DIR* d) {
    struct Entry {   // FILE_ID_EXTD_DIR_INFORMATION
        ULONG next, index;
        int64_t ctime, atime, wtime, chtime, eof, alloc;
        ULONG attr, name_len, ea, tag;
        uint64_t id[2];
        wchar_t name[1];
    };
    if (d->end) return nullptr;
    if (d->restart || d->at == SIZE_MAX) {
        Ref o = get(d->fd);
        File* f = as_file(o.get());
        if (!f) { errno = EBADF; return nullptr; }
        IO_STATUS_BLOCK io;
        const NTSTATUS s = NtQueryDirectoryFile(f->h, nullptr, nullptr, nullptr, &io, d->buf, sizeof d->buf,
                                                (FILE_INFORMATION_CLASS)60, FALSE, nullptr, d->restart);
        d->restart = false;
        d->at = 0;
        if (s < 0) {
            d->end = true;
            if (s != kNoMore && s != kNoSuchFile) ret(nt_errno(s));
            return nullptr;
        }
    }
    const Entry* e = (const Entry*)(d->buf + d->at);
    d->at = e->next ? d->at + e->next : SIZE_MAX;
    lx_dirent& o = d->ent;
    o.d_ino = e->id[0];
    o.d_reclen = sizeof o;
    o.d_off = 0;
    Info i{};
    i.attr = e->attr;
    i.tag = e->tag;
    o.d_type = (uint8_t)(i.type() >> 12);
    const std::string n = name8(e->name, e->name_len / 2);
    memcpy(o.d_name, n.c_str(), std::min(n.size() + 1, sizeof o.d_name));
    o.d_name[sizeof o.d_name - 1] = 0;
    return &o;
}
void lx_rewinddir(struct lx_DIR* d) { d->restart = true; d->end = false; }
int lx_dirfd(struct lx_DIR* d) { return d->fd; }
int lx_closedir(struct lx_DIR* d) {
    const int r = lx_close(d->fd);
    delete d;
    return r;
}

// ---- inotify ----
int lx_inotify_init1(int fl) {
    Obj* o = new Inotify;
    if (fl & O_NONBLOCK) o->flags |= O_NONBLOCK;
    return ret(install(o, fl & O_CLOEXEC));
}
int lx_inotify_add_watch(int fd, const char* path, uint32_t mask) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    if (o->kind != Kind::Inotify) return ret(-EINVAL);
    Inotify* in = static_cast<Inotify*>(o.get());
    struct lx_stat st;
    const int64_t r = do_stat(AT_FDCWD, path, !(mask & IN_DONT_FOLLOW), &st);
    if (r < 0) return (int)ret(r);
    if ((mask & IN_ONLYDIR) && (st.st_mode & S_IFMT) != S_IFDIR) return ret(-ENOTDIR);
    Hold g(g_in_mu);
    auto [a, b] = watch_map().equal_range(st.st_ino);
    for (auto it = a; it != b; ++it)
        if (it->second.in == in) {
            it->second.mask = (mask & IN_MASK_ADD) ? it->second.mask | mask : mask;
            return it->second.wd;
        }
    const int wd = in->next_wd++;
    watch_map().emplace(st.st_ino, Watch{in, wd, mask});
    g_watches++;
    return wd;
}
int lx_inotify_rm_watch(int fd, int wd) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    if (o->kind != Kind::Inotify) return ret(-EINVAL);
    Inotify* in = static_cast<Inotify*>(o.get());
    {
        Hold g(g_in_mu);
        auto it = watch_map().begin();
        while (it != watch_map().end() && !(it->second.in == in && it->second.wd == wd)) ++it;
        if (it == watch_map().end()) return ret(-EINVAL);
        watch_map().erase(it);
        g_watches--;
        in->push(wd, IN_IGNORED, 0, {});
    }
    in->q().notify(POLLIN);
    return 0;
}

// ---- stdio ----
// These replace the C runtime's for the whole program, so std::fstream and FILE* code see the same paths.
static FILE* wrap(HANDLE h, const char* mode) {
    std::string m;
    for (const char* c = mode; *c; c++) if (*c == 'r' || *c == 'w' || *c == 'a' || *c == '+') m += *c;
    m += 'b';
    // _O_BINARY | _O_NOINHERIT, _O_APPEND: fcntl.h here has the Linux numbers.
    const int fd = _open_osfhandle((intptr_t)h, 0x8080 | (m[0] == 'a' ? 8 : 0));
    if (fd < 0) { CloseHandle(h); errno = EMFILE; return nullptr; }
    FILE* f = _fdopen(fd, m.c_str());
    if (!f) _close(fd);
    return f;
}
FILE* fopen(const char* path, const char* mode) {
    if (!mode) { errno = EINVAL; return nullptr; }
    const bool plus = strchr(mode, '+');
    int fl = mode[0] == 'r' ? (plus ? O_RDWR : O_RDONLY) : (plus ? O_RDWR : O_WRONLY) | O_CREAT;
    if (mode[0] == 'w') fl |= O_TRUNC;
    if (strchr(mode, 'x')) fl |= O_EXCL;
    Opened o;
    const int64_t r = do_open(AT_FDCWD, path, fl, 0666, o);
    if (r < 0) { ret(r); return nullptr; }
    HANDLE h = o.h;
    if (o.special == DevNull) h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    else if (o.special == ProcFd || o.special == DevStd) {
        Ref f = get(o.fd);
        const HANDLE from = o.special == DevStd ? GetStdHandle(o.fd == 0 ? STD_INPUT_HANDLE : o.fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE)
                                                : f ? file_handle(f.get()) : nullptr;
        if (!from || !DuplicateHandle(GetCurrentProcess(), from, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) h = nullptr;
    }
    if (o.dir && h) { CloseHandle(h); errno = EISDIR; return nullptr; }
    if (!h || h == INVALID_HANDLE_VALUE) { errno = ENXIO; return nullptr; }
    return wrap(h, mode);
}
FILE* fopen64(const char* path, const char* mode) { return fopen(path, mode); }
FILE* fdopen(int fd, const char* mode) {
    HANDLE h = nullptr;
    {
        Ref o = get(fd);
        File* f = as_file(o.get());
        if (!o) { errno = EBADF; return nullptr; }
        if (!f || !DuplicateHandle(GetCurrentProcess(), f->h, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) { errno = EINVAL; return nullptr; }
        LARGE_INTEGER p;
        p.QuadPart = f->pos;
        SetFilePointerEx(h, p, nullptr, FILE_BEGIN);
    }
    FILE* r = wrap(h, mode);
    if (r) lx_close(fd);
    return r;
}
int remove(const char* path) {
    int64_t r = do_unlink(AT_FDCWD, path, false);
    if (r == -EISDIR) r = do_unlink(AT_FDCWD, path, true);
    return (int)ret(r);
}
int rename(const char* from, const char* to) { return (int)ret(do_rename(AT_FDCWD, from, AT_FDCWD, to, 0)); }
}
