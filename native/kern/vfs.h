// Guest path -> host path: writable overlay dir first, then the read-only rootfs.
// Symlinks are resolved component by component inside the guest root (overlay over rootfs),
// so an absolute link target never escapes to the host filesystem and /var/x and
// /private/var/x land on the same overlay file.
#pragma once
#include <sys/stat.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kern {

// Host <-> guest file names that differ (iPhone sandbox; vfs.cpp). Identity on other hosts.
std::string vfs_host_name(const std::string& path);
std::string vfs_guest_name(const std::string& path_or_leaf);


// Sizes of the fake disk0s1 (rootfs: the profile's volume size, e.g. 8C148 = 108037 blocks of
// 8 KB) and disk0s2.
unsigned long long root_disk_bytes();
constexpr unsigned long long kDataDiskBytes = 14ull << 30;

class Vfs {
public:
    std::string root;      // mounted rootfs (read-only)
    std::string overlay;   // writable dir (optional)
    mutable unsigned root_dev = 0, data_dev = 0;   // host st_dev of the rootfs mount and the overlay (lazy)

    // Lexical normalisation against `cwd` (no symlinks).
    std::string normalize(const std::string& guest, const std::string& cwd = "/") const;
    // Guest path with every symlink resolved (the last one only if follow_last).
    // chroot: absolute guest paths of the calling host thread are taken under `root` (set per syscall by Kernel::bsd).
    // The canonical paths this returns are real guest paths (they include the prefix), and vfs.resolve() takes
    // canonical paths again, so a path already under the prefix is left alone (a chrooted process cannot name
    // "<root>/<root>/..." directly).
    static void set_thread_root(const std::string& root);
    std::string canonical(const std::string& guest, const std::string& cwd = "/", bool follow_last = true) const;
    // Host path for reading (overlay wins if the file exists there).
    std::string resolve(const std::string& guest, const std::string& cwd = "/", bool follow_last = true,
                        std::string* canon = nullptr) const;
    // Host path for creating/writing (always in the overlay). A parent that exists only in the rootfs is
    // copied up as a directory; a missing or non-directory parent yields a path that fails with
    // ENOENT / ENOTDIR when the caller uses it. A whiteout on the exact path is lifted (re-creation).
    std::string resolve_write(const std::string& guest, const std::string& cwd = "/", bool follow_last = true) const;
    // Host path -> guest path (F_GETPATH), "" if outside root/overlay.
    std::string to_guest(const std::string& host) const;
    // Fake disk nodes /dev/disk0s1 (root) and /dev/disk0s2 (data), plus their /dev/rdisk* raw
    // twins: small host files in the overlay's /dev holding an HFS+ volume header (written at
    // startup, kern/seed.cpp), shown to the guest as block / char devices so the boot-time
    // `fsck -q` finds clean volumes. Returns the partition (1, 2) | 0x10 for raw, or 0.
    static int disk_dev(const std::string& canonical_path);
    // iPhone OS 1.x: /dev/cu.bluetooth, the CSR chip's UART, as a host pty whose far end is drained and never
    // answers (no chip). BlueTool's script commands then time out and it exits; with no device node at all it
    // crashes in `csr -s` and BTServer reruns it forever. Call once at startup; true if the node is set up.
    static bool start_bt_uart();
    static bool is_bt_uart(const std::string& canonical_path);
    // The host fd for an open of the UART's host path (a dup of the socketpair end), or -2 for any other path.
    static int open_bt_uart(const std::string& host_path);
    // st_dev the guest sees: one id per fake mount (the data partition = /private/var, the
    // rootfs = everything else), whichever host volume (overlay or rootfs image) holds the file.
    // XNU code compares st_dev of a dir and its entries (launchctl's empty_dir) to find mounts.
    unsigned guest_dev(const std::string& canonical_path) const;

    // Whiteouts: rootfs paths the guest deleted (the read-only layer must stay hidden), and "opaque"
    // overlay dirs that replaced a rootfs dir of the same name (its contents must not show through).
    // Paths are canonical guest paths. Persisted as a log in <overlay>/.ios-user-wh (hidden from the
    // guest); nothing is loaded or checked until the guest deletes a rootfs path.
    bool is_whiteout(const std::string& canon) const;     // canon or one of its ancestors is deleted
    bool is_opaque(const std::string& canon) const;       // canon itself is an opaque overlay dir
    bool lower_visible(const std::string& canon) const;   // no opaque ancestor hides the rootfs under canon
    bool lower_exists(const std::string& canon, struct stat* st = nullptr) const;   // visible, not deleted (lstat)
    void add_whiteout(const std::string& canon) const;
    void remove_whiteout(const std::string& canon) const;
    void add_opaque(const std::string& canon) const;
    void remove_opaque(const std::string& canon) const;
    void reset_whiteouts() const;   // the overlay was replaced on disk: reload the index on next use

    // Set-user-ID files the host would not mark (an app container may refuse S_ISUID): host inodes,
    // persisted in <overlay>/.ios-user-suid, so the mark survives dpkg's rename of foo.dpkg-new to foo.
    // note_mode: the guest asked for `mode` on host file `h` (chmod / fchmod / bootstrap extraction).
    void note_mode(const std::string& h, int fd, uint32_t mode) const;
    bool is_setuid(const std::string& h) const;   // host S_ISUID, or recorded above
    // Whether the guest's owner and mode of host path `h` may be in the attribute of kern/gattr.h: overlay files, and off
    // Apple the files of a rootfs whose folder is marked because its package added owner bits (the mark is read once).
    bool keeps_attr(const std::string& h) const;
    bool any_attr() const;   // false: no path keeps one
    // The guest's mode of `h`, whose host mode is `host`: what a copy into the overlay must carry.
    mode_t guest_mode(const std::string& h, mode_t host) const;

#ifndef __APPLE__
    // Hard links without the host's link(), which Android refuses; IOSUSER_HARDLINKS=1 uses link() where it
    // works. The file stays under one name; the other names are marked empty files that resolve() and resolve_write() follow, so
    // both names reach one file. The names of each such file are listed in <overlay>/.ios-user-links.
    // Arguments are canonical guest paths in the overlay.
    int make_link(const std::string& from, const std::string& to) const;   // 0 or a host errno
    // unlink() and rename() of a file or symlink in the overlay, with the other names of a linked file and
    // the attribute sidecar kept right. `*_host` is what resolve() / resolve_write() gave; 0 or a host errno.
    int unlink_file(const std::string& canon, const std::string& host) const;
    int rename_file(const std::string& from, const std::string& to, std::string from_host, std::string to_host) const;
    // Names of the file at host path h: what st_nlink must say. 0 when the host already says it.
    unsigned link_count(const std::string& h) const;
    unsigned link_count(int fd) const;   // the file an open descriptor names
    std::string link_target(const std::string& h) const;   // where the content of host path h is (h if not a link)
#endif

private:
#ifndef __APPLE__
    mutable std::atomic<int> widened{-1};   // the rootfs folder's mark: -1 not read yet
    bool rootfs_widened() const;
#endif
    void wh_ensure() const { if (!wh_loaded.load(std::memory_order_acquire)) wh_load(); }
    void wh_load() const;
    void wh_log(char op, char kind, const std::string& p) const;
    mutable std::mutex wh_mu;
    mutable std::atomic<bool> wh_loaded{false}, wh_any{false};
    mutable std::unordered_set<std::string> wh, opq;
    // canonical(): rootfs symlink lookups by host path (read-only rootfs, so only with an overlay). Value: "\x01"
    // not a symlink (or missing), else the link target ("" = readlink failed).
    mutable std::shared_mutex rlink_mu;
    mutable std::unordered_map<std::string, std::string> rlink;
    bool root_link(const std::string& host, std::string& target) const;
    mutable std::mutex suid_mu;
    mutable bool suid_loaded = false;
    mutable int64_t suid_mtime = 0;
    mutable std::unordered_set<uint64_t> suid;
#ifndef __APPLE__
    using LinkGroup = std::shared_ptr<std::vector<std::string>>;   // the names of one file
    mutable std::mutex ln_mu;
    mutable std::atomic<bool> ln_any{false};
    mutable std::unordered_map<std::string, LinkGroup> ln;
    void ln_load() const;
    void ln_parse(const std::string& index) const;
    std::string ln_dump() const;
    void ln_save() const;
    void ln_add(const LinkGroup& g, const std::string& name) const;
    void ln_drop(const std::string& name) const;
    std::string ln_content(const std::vector<std::string>& g) const;
    std::string ln_name_path(const std::string& canon, const std::string& host) const;
    void forget_suid(const std::string& h) const;
    bool ln_release_locked(const std::string& canon) const;
#endif
};

}  // namespace kern
