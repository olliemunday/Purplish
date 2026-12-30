// plat/plist_file.h replace_file against what fopen(path, "wb") did before it: mode and attributes kept,
// symlinks followed, hard links kept together, read-only and non-files refused, nothing left behind.
#include <dirent.h>
#include <cerrno>

#include <cstdlib>

#include "plat/plist_file.h"

static int bad = 0, done = 0;
static void check(bool ok, const char* what) {
    done++;
    if (!ok) bad++, printf("FAIL: %s\n", what);
}
static std::string text(const std::string& p) {
    std::string s;
    return plat::read_whole(p, &s) ? "<unreadable>" : s;
}
static bool put(const std::string& p, const char* s, int mode = -1) { return plat::replace_file(p, s, strlen(s), mode); }

int main() {
    const char* t = getenv("TMPDIR");
    std::string name = std::string(t && *t ? t : "/tmp") + "/plist_file_test.XXXXXX";
    char* tmpl = &name[0];
    if (!mkdtemp(tmpl)) return 2;
    const std::string d = tmpl, f = d + "/f", l = d + "/l", h = d + "/h", ro = d + "/ro", sub = d + "/sub";
    struct stat a, b;
    check(put(f, "one") && text(f) == "one", "a new file");
    check(put(f, "two", 0600) && !stat(f.c_str(), &a) && (a.st_mode & 07777) == 0600, "mode set");
    const bool attr = !plat::xattr_set({f.c_str()}, "com.purplish.attr", "0123456789abcdef", 16);
    check(put(f, "three") && !stat(f.c_str(), &a) && (a.st_mode & 07777) == 0600 && text(f) == "three", "mode kept");
    if (attr) {
        char v[32] = {};
        check(plat::xattr_get({f.c_str()}, "com.purplish.attr", v, sizeof v) == 16 && !memcmp(v, "0123456789abcdef", 16), "attribute kept");
    } else
        printf("skipped: no extended attributes here\n");
    check(!symlink("f", l.c_str()) && put(l, "four") && text(f) == "four" && !lstat(l.c_str(), &a) && S_ISLNK(a.st_mode),
          "a symlink is followed and stays one");
    if (link(f.c_str(), h.c_str()) && (errno == EACCES || errno == EPERM))
        printf("skipped: this host refuses hard links (Android does)\n");
    else
        check(put(f, "five") && text(h) == "five" && !stat(f.c_str(), &a) && !stat(h.c_str(), &b) && a.st_ino == b.st_ino,
              "hard links stay one file");
    check(put(ro, "kept") && !chmod(ro.c_str(), 0400), "a read-only file");
    if (getuid()) check(!put(ro, "no") && text(ro) == "kept", "read-only refused");
    check(!mkdir(sub.c_str(), 0755) && !put(sub, "no"), "a directory refused");
    check(!put(d + "/none/f", "no"), "missing directory");
    std::string s;
    check(plat::read_whole(d + "/nothing", &s) == ENOENT && plat::read_whole(f + "/under", &s) == ENOENT, "missing is ENOENT");
    check(plat::read_whole(sub, &s) != 0 && plat::read_whole(sub, &s) != ENOENT, "a directory is not missing");
    int left = 0;
    if (DIR* dir = opendir(d.c_str())) {
        while (dirent* e = readdir(dir))
            if (strstr(e->d_name, ".tmp")) left++;
        closedir(dir);
    }
    check(!left, "no temporary files left");
    for (const std::string& p : {f, l, h, ro}) unlink(p.c_str());
    rmdir(sub.c_str());
    rmdir(d.c_str());
    printf("plist_file_test: %d checks, %d failed\n", done, bad);
    return bad ? 1 : 0;
}
