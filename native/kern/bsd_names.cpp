// BSD calls on names, links, modes and owners (kern/bsd_names.h): mkdir, rmdir, unlink, rename, symlink, link,
// mknod, mkfifo, chmod and chown. Moved out of kern/bsd_file.cpp unchanged.
#include <dirent.h>
#include <fcntl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "kern/bsd_names.h"
#include "kern/gattr.h"
#include "kern/pty.h"
#include "plat/xattr.h"

namespace kern {
// --- path operations on the overlay ---
// Copy a rootfs-only regular file (canonical guest path) into the overlay, as open() for writing does.
// Returns the overlay host path, or "" when there is nothing to copy (not a regular file, too big, no
// overlay). `max_bytes` keeps attribute-only operations from copying huge files.
std::string copy_up(Kernel& k, const std::string& canon, uint64_t max_bytes) {
    if (k.vfs.overlay.empty()) return "";
    std::string r = k.vfs.root + canon;
    struct stat sr;
    if (stat(r.c_str(), &sr) != 0 || !S_ISREG(sr.st_mode) || (uint64_t)sr.st_size > max_bytes) return "";
    sr.st_mode = k.vfs.guest_mode(r, sr.st_mode);   // the copy carries the guest's mode, not a widened one
    std::string o = k.vfs.resolve_write(canon);
    int in = open(r.c_str(), O_RDONLY), out = open(o.c_str(), O_WRONLY | O_CREAT | O_EXCL, host_mode(sr.st_mode, false) & 0777);
    bool ok = in >= 0 && out >= 0;
    if (ok) {   // the rootfs mode may lack the owner bits the host copy needs: keep the guest's in the xattr
        GAttr ga{0, 0, (uint32_t)(sr.st_mode & 07777)};
        attr_store(o, out, ga, false, false);
    }
    char buf[65536];
    ssize_t n;
    while (ok && (n = hostio::read(in, buf, sizeof buf)) > 0)
        if (hostio::write(out, buf, n) != n) ok = false;
    if (in >= 0) hostio::close(in);
    if (out >= 0) hostio::close(out);
    if (!ok) { unlink(o.c_str()); return ""; }
    return o;
}

// True when every rootfs entry of the directory (canonical guest path) has been deleted by the guest.
static bool lower_all_whited(Kernel& k, const std::string& dir) {
    DIR* d = opendir((k.vfs.root + dir).c_str());
    if (!d) return true;
    bool all = true;
    while (dirent* e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!k.vfs.is_whiteout((dir == "/" ? "" : dir) + "/" + e->d_name)) { all = false; break; }
    }
    closedir(d);
    return all;
}
// The data partition's /var/run: launchctl empties it at boot and the iOS 3 image ships
// /private/var/run/.scratch; deleting those rootfs entries is accepted without a whiteout (no-op).
static bool var_run_path(const std::string& canon) { return canon.rfind("/private/var/run/", 0) == 0; }

#ifndef __APPLE__
// The paths the guest passed reach the host without their trailing slash and "." (vfs.canonical), so
// what xnu's namei says about them is checked here. A trailing slash wants a directory (ENOTDIR); on a
// missing name it is ENOENT unless a directory is being created or renamed there.
static int slash_error(Kernel& k, uint32_t path, bool makes_dir) {
    const std::string p = k.str(path);
    if (p.size() < 2 || p.back() != '/') return 0;
    struct stat st;
    if (lstat(k.vfs.resolve(p, k.cwd(), true).c_str(), &st) == 0) return S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
    return errno == ENOENT && makes_dir ? 0 : errno;
}
static std::string last_component(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p.substr(p.rfind('/') + 1);
}
#endif

Ret sys_mkdir(Kernel& k, const uint32_t* a) {
    struct stat st;
    if (lstat(k.hpath(a[0], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
#ifndef __APPLE__
    if (int e = slash_error(k, a[0], true)) return Ret::fail(e);
#endif
    std::string h = k.hpath_w(a[0], false);
#ifndef __APPLE__
    plat::xattr_sidecar_removed(h.c_str());
#endif
    // Guest root ignores permission bits, the host user does not: dpkg mkdir()s with mode 0 and fills the dir before chmod.
    int r = mkdir(h.c_str(), (mode_t)((a[1] & ~k.task().umask & 07777) | 0700));
    int e = errno;
    if (r == 0) attr_created(k, h, -1, a[1] & ~k.task().umask, true);
    if (k.trace) fprintf(stderr, "[vfs] %d mkdir %s -> %d%s\n", k.task().pid, k.gpath(a[0]).c_str(), r, r < 0 ? strerror(e) : "");
    return r < 0 ? Ret::fail(e) : Ret::ok(0);
}
Ret sys_rmdir(Kernel& k, const uint32_t* a) {
#ifndef __APPLE__
    if (last_component(k.str(a[0])) == ".") return Ret::fail(EINVAL);
#endif
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.cwd(), false, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (!S_ISDIR(st.st_mode)) return Ret::fail(ENOTDIR);
#ifndef __APPLE__
    if (g == "/") return Ret::fail(EBUSY);
#endif
    bool ov = in_overlay(k, h);
    if (!ov && !in_root(k, h)) return Ret::fail(EROFS);
    if (k.vfs.overlay.empty()) return Ret::fail(EROFS);
    // A rootfs dir of the same name shows through unless the overlay dir is opaque; it must be empty
    // (every entry deleted) for the directory to go.
    struct stat ls;
    bool lower = k.vfs.lower_exists(g, &ls) && S_ISDIR(ls.st_mode);
    if (lower && !k.vfs.is_opaque(g) && !lower_all_whited(k, g)) return Ret::fail(ENOTEMPTY);
#ifdef __APPLE__
    if (ov && rmdir(h.c_str()) < 0) return Ret::fail(errno);
#else
    if (ov && rmdir(h.c_str()) < 0) return Ret::fail(errno == EEXIST ? ENOTEMPTY : errno);
    if (ov) plat::xattr_sidecar_removed(h.c_str());
#endif
    if (lower) k.vfs.add_whiteout(g);
    k.vfs.remove_opaque(g);
    return Ret::ok(0);
}
Ret sys_unlink(Kernel& k, const uint32_t* a) {
#ifndef __APPLE__
    if (int e = slash_error(k, a[0], false)) return Ret::fail(e);
#endif
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.cwd(), false, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (S_ISDIR(st.st_mode)) return Ret::fail(EPERM);
    bool ov = in_overlay(k, h);
    if (!ov) {
        if (!in_root(k, h) || k.vfs.overlay.empty()) return Ret::fail(EROFS);
        if (var_run_path(g)) return Ret::ok(0);
        k.vfs.add_whiteout(g);   // rootfs-only file: hide it
        if (k.trace) fprintf(stderr, "[vfs] %d unlink %s -> whiteout\n", k.task().pid, g.c_str());
        return Ret::ok(0);
    }
#ifdef __APPLE__
    int r = unlink(h.c_str());
#else
    int r = 0;
    if (int e = k.vfs.unlink_file(g, h)) { errno = e; r = -1; }
#endif
    if (k.trace) fprintf(stderr, "[vfs] %d unlink %s -> %d\n", k.task().pid, h.c_str(), r);
    if (r < 0) return Ret::fail(errno);
    // The overlay file may have shadowed a rootfs one: keep that from coming back.
    if (!var_run_path(g) && k.vfs.lower_exists(g)) k.vfs.add_whiteout(g);
    return Ret::ok(0);
}
Ret sys_rename(Kernel& k, const uint32_t* a) {
    if (k.str(a[0]).empty() || k.str(a[1]).empty()) return Ret::fail(ENOENT);   // xnu namei: empty path
#ifndef __APPLE__
    for (int i = 0; i < 2; i++) {
        const std::string c = last_component(k.str(a[i]));
        if (c == "." || c == "..") return Ret::fail(EINVAL);
    }
    {
        struct stat st;
        const bool dir = lstat(k.hpath(a[0], false).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        if (int e = slash_error(k, a[0], false)) return Ret::fail(e);
        if (int e = slash_error(k, a[1], dir)) return Ret::fail(e);
    }
#endif
    std::string gf, hf = k.vfs.resolve(k.str(a[0]), k.cwd(), false, &gf);
    std::string gt, ht0 = k.vfs.resolve(k.str(a[1]), k.cwd(), false, &gt);
    struct stat sf, tst;
    if (lstat(hf.c_str(), &sf) < 0) return Ret::fail(errno);
    if (gf == gt) return Ret::ok(0);
    if (gt.rfind(gf + "/", 0) == 0) return Ret::fail(EINVAL);
    bool from_ov = in_overlay(k, hf);
    if (!from_ov && (!in_root(k, hf) || k.vfs.overlay.empty())) return Ret::fail(EROFS);
    bool tex = lstat(ht0.c_str(), &tst) == 0;
    if (tex) {
        bool fd_ = S_ISDIR(sf.st_mode), td = S_ISDIR(tst.st_mode);
#ifndef __APPLE__
        // Two names of one file: nothing happens (hfs_vnop_rename), and no whiteout for the old name.
        if (sf.st_dev == tst.st_dev && sf.st_ino == tst.st_ino) return Ret::ok(0);
#endif
        if (fd_ && !td) return Ret::fail(ENOTDIR);
        if (!fd_ && td) return Ret::fail(EISDIR);
        struct stat lt;
        if (td && k.vfs.lower_exists(gt, &lt) && S_ISDIR(lt.st_mode) && !k.vfs.is_opaque(gt) && !lower_all_whited(k, gt)) return Ret::fail(ENOTEMPTY);
    }
    struct stat lf;
    bool lower = k.vfs.lower_exists(gf, &lf);   // a rootfs object at the source path (shadowed or not)
    if (S_ISDIR(sf.st_mode) && lower && S_ISDIR(lf.st_mode) && !k.vfs.is_opaque(gf) && !lower_all_whited(k, gf))
        return Ret::fail(EXDEV);   // moving a dir that merges with rootfs contents would lose them: callers copy instead
    if (!from_ov) {   // rootfs-only source: copy it up, then move the copy
        if (S_ISLNK(sf.st_mode)) {
            char buf[1024];
            ssize_t n = readlink(hf.c_str(), buf, sizeof buf - 1);
            if (n < 0) return Ret::fail(errno);
            buf[n] = 0;
            std::string o = k.vfs.resolve_write(gf, "/", false);
            if (symlink(buf, o.c_str()) < 0) return Ret::fail(errno);
            hf = o;
        } else if (S_ISREG(sf.st_mode)) {
            hf = copy_up(k, gf);
            if (hf.empty()) return Ret::fail(EIO);
        } else return Ret::fail(EXDEV);
    }
    std::string ht = k.vfs.resolve_write(k.str(a[1]), k.cwd(), false);
#ifdef __APPLE__
    if (rename(hf.c_str(), ht.c_str()) < 0) {
        int e = errno;
#else
    if (int e = k.vfs.rename_file(gf, gt, hf, ht)) {
#endif
        if (!from_ov) unlink(hf.c_str());   // undo the copy-up
        return Ret::fail(e);
    }
    if (lower && !var_run_path(gf)) k.vfs.add_whiteout(gf);   // the rootfs object at the old name stays hidden
    if (k.vfs.is_opaque(gf)) { k.vfs.remove_opaque(gf); k.vfs.add_opaque(gt); }
    else if (S_ISDIR(sf.st_mode)) {   // a dir moved over a rootfs dir of the target name replaces it
        struct stat lt;
        if (k.vfs.lower_exists(gt, &lt) && S_ISDIR(lt.st_mode)) k.vfs.add_opaque(gt);
    }
    return Ret::ok(0);
}
Ret sys_symlink(Kernel& k, const uint32_t* a) {
    std::string target = k.str(a[0]);
    struct stat st;
    if (lstat(k.hpath(a[1], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
#ifndef __APPLE__
    if (int e = slash_error(k, a[1], false)) return Ret::fail(e);
#endif
    std::string h = k.hpath_w(a[1], false);
#ifndef __APPLE__
    plat::xattr_sidecar_removed(h.c_str());
#endif
    if (symlink(target.c_str(), h.c_str()) < 0) return Ret::fail(errno);
    attr_created(k, h, -1, 0755, false);
    return Ret::ok(0);
}
Ret sys_link(Kernel& k, const uint32_t* a) {
#ifndef __APPLE__
    if (int e = slash_error(k, a[0], false)) return Ret::fail(e);
    if (int e = slash_error(k, a[1], false)) return Ret::fail(e);
#endif
    std::string gf, from = k.vfs.resolve(k.str(a[0]), k.cwd(), true, &gf);
    struct stat st;
    if (stat(from.c_str(), &st) < 0) return Ret::fail(errno);
    if (lstat(k.hpath(a[1], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
#ifndef __APPLE__
    if (stat(from.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return Ret::fail(EPERM);
#endif
    if (!in_overlay(k, from) && in_root(k, from) && !k.vfs.overlay.empty()) {   // rootfs-only source: link the copy
        stat(from.c_str(), &st);
        if (!S_ISREG(st.st_mode)) return Ret::fail(EPERM);
        from = copy_up(k, gf);
        if (from.empty()) return Ret::fail(EIO);
    }
    std::string to = k.hpath_w(a[1], false);
#ifdef __APPLE__
    return link(from.c_str(), to.c_str()) < 0 ? Ret::fail(errno) : Ret::ok(0);
#else
    if (!in_overlay(k, from) || !in_overlay(k, to))   // no writable layer: the host says what is wrong
        return link(from.c_str(), to.c_str()) < 0 ? Ret::fail(errno) : Ret::ok(0);
    plat::xattr_sidecar_removed(to.c_str());
    int e = k.vfs.make_link(gf, k.vfs.canonical(k.str(a[1]), k.cwd(), false));
    return e ? Ret::fail(e) : Ret::ok(0);
#endif
}
static Ret do_mkfifo(Kernel& k, uint32_t path, uint32_t mode) {
    struct stat st;
    if (lstat(k.hpath(path, false).c_str(), &st) == 0) return Ret::fail(EEXIST);
#ifndef __APPLE__
    if (int e = slash_error(k, path, false)) return Ret::fail(e);
#endif
    std::string h = k.hpath_w(path, false);
#ifndef __APPLE__
    plat::xattr_sidecar_removed(h.c_str());
#endif
    uint32_t m = mode & 07777 & ~k.task().umask;
    if (mkfifo(h.c_str(), host_mode(m, false)) < 0) return Ret::fail(errno);
    attr_created(k, h, -1, m, false);
    return Ret::ok(0);
}
// mknod(path, mode, dev) as xnu: FIFOs are mkfifo; anything else needs root, EEXIST first, then only
// device nodes are valid (EINVAL otherwise, regular files included). Device nodes cannot be made on
// the host (EPERM).
Ret sys_mknod(Kernel& k, const uint32_t* a) {
    mode_t type = (mode_t)a[1] & S_IFMT;
    if (type == S_IFIFO) return do_mkfifo(k, a[0], a[1]);
    struct stat st;
    if (lstat(k.hpath(a[0], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    if (type == S_IFCHR || type == S_IFBLK) return Ret::fail(EPERM);
    return Ret::fail(EINVAL);
}

Ret sys_mkfifo(Kernel& k, const uint32_t* a) { return do_mkfifo(k, a[0], a[1]); }
// Mode and owner of overlay files live in the GAttr xattr; changes to rootfs files are accepted and dropped
// (chown copies small regular files up, as utimes does).
Ret sys_chmod(Kernel& k, const uint32_t* a) {
    if (pty::set_attr_hook(k, k.str(a[0]), (int)(a[1] & 07777), 0xffffffffu, 0xffffffffu)) return Ret::ok(0);
#ifndef __APPLE__
    if (int e = slash_error(k, a[0], false)) return Ret::fail(e);
#endif
    std::string h = k.hpath(a[0]);
    if (access(h.c_str(), F_OK) < 0) return Ret::fail(ENOENT);
    if (in_overlay(k, h)) { attr_change(h, -1, a[1] & 07777, -1, -1); k.vfs.note_mode(h, -1, a[1]); }
    return Ret::ok(0);
}
Ret sys_fchmod(Kernel& k, const uint32_t* a) {
    if (auto f = k.task().fds.get((int)a[0]); f && pty::fset_attr_hook(*f, (int)(a[1] & 07777), 0xffffffffu, 0xffffffffu)) return Ret::ok(0);
    int fd = k.hfd(a[0]);
    if (fd < 0) return Ret::fail(EBADF);
    if (!fd_in_overlay(k, fd)) return Ret::ok(0);   // rootfs file: accepted, as chmod does
    attr_change("", fd, a[1] & 07777, -1, -1);
    k.vfs.note_mode("", fd, a[1]);
    return Ret::ok(0);
}
// chown follows guest links (vfs.resolve); lchown must not: a host access() would follow the link itself,
// and a dangling or guest-absolute target gave ENOENT (dpkg lchown()s every unpacked symlink, e.g.
// coreutils' /usr/bin/chown.dpkg-new). The owner is stored in the GAttr xattr of overlay files; a small
// rootfs file is copied up first. uid/gid of -1 keep the value.
static Ret chown_path(Kernel& k, uint32_t path, bool follow, uint32_t uid, uint32_t gid) {
    if (pty::set_attr_hook(k, k.str(path), -1, uid, gid)) return Ret::ok(0);
#ifndef __APPLE__
    if (int e = slash_error(k, path, false)) return Ret::fail(e);
#endif
    std::string g, h = k.vfs.resolve(k.str(path), k.cwd(), follow, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (!in_overlay(k, h) && S_ISREG(st.st_mode) && !k.vfs.overlay.empty() && h.rfind(k.vfs.root, 0) == 0) h = copy_up(k, g, kAttrCopyUpMax);
    if (!h.empty() && in_overlay(k, h)) attr_change(h, -1, -1, (int32_t)uid, (int32_t)gid, follow);
    return Ret::ok(0);
}
Ret sys_chown(Kernel& k, const uint32_t* a) { return chown_path(k, a[0], true, a[1], a[2]); }
Ret sys_lchown(Kernel& k, const uint32_t* a) { return chown_path(k, a[0], false, a[1], a[2]); }
Ret sys_fchown(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f || f->fd < 0) return Ret::fail(EBADF);
    if (pty::fset_attr_hook(*f, -1, a[1], a[2])) return Ret::ok(0);
    if (fd_in_overlay(k, f->fd)) attr_change("", f->fd, -1, (int32_t)a[1], (int32_t)a[2]);
    return Ret::ok(0);
}
}  // namespace kern
