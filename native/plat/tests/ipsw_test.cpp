// native/ipsw with hand-made containers: an HFS+ volume, a UDIF around it, an IPSW around that. `ipsw_test <empty dir>`.
// Off Apple it also feeds damaged ones (cut off, wrong sizes, ../ names, links leaving the tree) and checks that nothing
// is written outside the output folder. Run the damaged ones in the Linux machine only, with sanitizers:
// after `tools/linux-core.sh -n t18 ipsw2root`, from native/ (not yet run):
//   g++ -std=c++20 -g -fsanitize=address,undefined -I. -Iipsw \
//       plat/tests/ipsw_test.cpp ipsw/{zip,crypt,udif,hfsplus,build,package,http_dev}.cpp \
//       <build>/libpurplish_plat.a <build>/libpurplish_mbedtls.a $(pkg-config --libs libcurl) -lz -lbz2 -o /tmp/ipsw_test
#include "ipsw/ipsw.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

static bool g_no_link = false;   // Android's app sandbox refuses link()
#ifdef __GLIBC__
extern "C" int link(const char* a, const char* b) noexcept {
#else
extern "C" int link(const char* a, const char* b) {
#endif
    if (g_no_link) { errno = EPERM; return -1; }
    return ::linkat(AT_FDCWD, a, AT_FDCWD, b, 0);
}

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void be(Bytes& b, size_t at, uint64_t v, int n) { for (int i = 0; i < n; ++i) b[at + i] = (uint8_t)(v >> (8 * (n - 1 - i))); }
static void le(Bytes& b, uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
static void add(Bytes& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }
static Bytes bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }
static Bytes deflated(const Bytes& in, int window) {
    z_stream z{};
    deflateInit2(&z, 9, Z_DEFLATED, window, 8, Z_DEFAULT_STRATEGY);
    Bytes out(deflateBound(&z, in.size()) + 16);
    z.next_in = (Bytef*)in.data(); z.avail_in = (uInt)in.size(); z.next_out = out.data(); z.avail_out = (uInt)out.size();
    deflate(&z, Z_FINISH);
    out.resize(out.size() - z.avail_out);
    deflateEnd(&z);
    return out;
}

// ---- HFS+ ----
struct Obj {
    uint32_t parent = 2, id = 0;
    std::u16string name;
    uint16_t mode = 0100644;
    uint32_t uid = 0, gid = 0, special = 0;
    Bytes data, rsrc, decmpfs;
    bool hlnk = false;
    uint64_t lie = 0;   // claimed data size, when not the real one
};
constexpr uint32_t BS = 4096, NODE = 8192;

static Bytes btree(const std::vector<Bytes>& recs) {   // header node + leaves
    std::vector<Bytes> nodes(1, Bytes(NODE, 0));
    size_t i = 0;
    while (i < recs.size()) {
        Bytes n(NODE, 0);
        size_t at = 14, count = 0;
        std::vector<size_t> off{14};
        while (i < recs.size() && at + recs[i].size() + 2 * (off.size() + 1) <= NODE) {
            memcpy(&n[at], recs[i].data(), recs[i].size());
            at += recs[i].size(); off.push_back(at); ++i; ++count;
        }
        be(n, 10, count, 2);
        for (size_t k = 0; k < off.size(); ++k) be(n, NODE - 2 * (k + 1), off[k], 2);
        if (nodes.size() > 1) be(nodes.back(), 0, nodes.size(), 4);
        nodes.push_back(n);
    }
    be(nodes[0], 14 + 10, nodes.size() > 1 ? 1 : 0, 4);
    be(nodes[0], 14 + 18, NODE, 2);
    Bytes out;
    for (auto& n : nodes) out.insert(out.end(), n.begin(), n.end());
    return out;
}

static Bytes hfs(std::vector<Obj> objs) {
    Bytes img(BS, 0);
    auto put = [&](const Bytes& d) {   // -> first block
        uint32_t start = (uint32_t)(img.size() / BS);
        img.insert(img.end(), d.begin(), d.end());
        img.resize((img.size() + BS - 1) / BS * BS, 0);
        return start;
    };
    auto fork = [&](Bytes& r, size_t at, const Bytes& d, uint64_t lie = 0) {
        uint32_t blocks = (uint32_t)((d.size() + BS - 1) / BS), start = d.empty() ? 0 : put(d);
        be(r, at, lie ? lie : d.size(), 8);
        be(r, at + 12, blocks, 4);
        if (blocks) { be(r, at + 16, start, 4); be(r, at + 20, blocks, 4); }
    };
    std::vector<Bytes> cat, attr;
    for (auto& o : objs) {
        bool dir = (o.mode & 0170000) == 0040000;
        Bytes key(8 + 2 * o.name.size(), 0);
        be(key, 0, 6 + 2 * o.name.size(), 2);
        be(key, 2, o.parent, 4);
        be(key, 6, o.name.size(), 2);
        for (size_t i = 0; i < o.name.size(); ++i) be(key, 8 + 2 * i, o.name[i], 2);
        Bytes r(dir ? 88 : 248, 0);
        be(r, 0, dir ? 1 : 2, 2);
        be(r, 8, o.id, 4);
        be(r, 32, o.uid, 4);
        be(r, 36, o.gid, 4);
        r[41] = o.decmpfs.empty() ? 0 : 0x20;
        be(r, 42, o.mode, 2);
        be(r, 44, o.special, 4);
        if (o.hlnk) { be(r, 48, 0x686c6e6b, 4); be(r, 52, 0x6866732b, 4); }
        if (!dir) { fork(r, 88, o.data, o.lie); fork(r, 168, o.rsrc); }
        key.insert(key.end(), r.begin(), r.end());
        cat.push_back(key);
        if (!o.decmpfs.empty()) {
            const char* nm = "com.apple.decmpfs";
            Bytes a(48 + 16 + o.decmpfs.size(), 0);
            be(a, 0, 46, 2); be(a, 4, o.id, 4); be(a, 12, 17, 2);
            for (int i = 0; i < 17; ++i) be(a, 14 + 2 * i, (uint8_t)nm[i], 2);
            be(a, 48, 0x10, 4); be(a, 60, o.decmpfs.size(), 4);
            memcpy(&a[64], o.decmpfs.data(), o.decmpfs.size());
            if (a.size() & 1) a.push_back(0);
            attr.push_back(a);
        }
    }
    Bytes vh(512, 0);
    vh[0] = 'H'; vh[1] = 'X';
    be(vh, 40, BS, 4);
    fork(vh, 272, btree(cat));
    if (!attr.empty()) fork(vh, 352, btree(attr));
    be(vh, 44, img.size() / BS, 4);
    memcpy(&img[1024], vh.data(), 512);
    return img;
}

static Bytes decmpfs_hdr(uint32_t type, uint64_t usize, const Bytes& tail = {}) {
    Bytes h = bytes("fpmc");
    le(h, type, 4); le(h, usize, 8);
    h.insert(h.end(), tail.begin(), tail.end());
    return h;
}

// ---- UDIF: a raw chunk, a zlib chunk, a zero chunk for trailing free space ----
static std::string b64(const Bytes& d) {
    static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string s;
    for (size_t i = 0; i < d.size(); i += 3) {
        uint32_t v = d[i] << 16 | (i + 1 < d.size() ? d[i + 1] << 8 : 0) | (i + 2 < d.size() ? d[i + 2] : 0);
        s += a[v >> 18]; s += a[(v >> 12) & 63];
        s += i + 1 < d.size() ? a[(v >> 6) & 63] : '='; s += i + 2 < d.size() ? a[v & 63] : '=';
    }
    return s;
}
static Bytes udif(Bytes img, uint64_t lie_len = 0) {
    img.resize((img.size() + 511) / 512 * 512);
    size_t half = img.size() / 2 / 512 * 512;
    Bytes data(img.begin(), img.begin() + half), z = deflated(Bytes(img.begin() + half, img.end()), 15);
    data.insert(data.end(), z.begin(), z.end());
    Bytes mish(204 + 3 * 40, 0);
    memcpy(mish.data(), "mish", 4);
    be(mish, 16, img.size() / 512 + 1000000, 8);
    be(mish, 200, 3, 4);
    auto chunk = [&](int i, uint32_t type, uint64_t sec, uint64_t n, uint64_t off, uint64_t len) {
        size_t c = 204 + i * 40;
        be(mish, c, type, 4); be(mish, c + 8, sec, 8); be(mish, c + 16, n, 8); be(mish, c + 24, off, 8); be(mish, c + 32, len, 8);
    };
    chunk(0, 1, 0, half / 512, 0, half);
    chunk(1, 0x80000005, half / 512, lie_len ? lie_len : (img.size() - half) / 512, half, z.size());
    chunk(2, 0, img.size() / 512, 1000000, 0, 0);   // 512 MB of free space
    std::string xml = "<plist><dict><key>resource-fork</key><dict><key>blkx</key><array><dict><key>Data</key><data>" +
                      b64(mish) + "</data><key>Name</key><string>disk image (Apple_HFSX : 1)</string></dict></array></dict></dict></plist>";
    Bytes koly(512, 0);
    memcpy(koly.data(), "koly", 4);
    be(koly, 216, data.size(), 8);
    be(koly, 224, xml.size(), 8);
    add(data, xml);
    data.insert(data.end(), koly.begin(), koly.end());
    return data;
}

// ---- IPSW ----
static Bytes zip(const std::map<std::string, Bytes>& files) {
    Bytes out, cd;
    for (auto& [name, d] : files) {
        Bytes z = deflated(d, -15);
        uint32_t crc = (uint32_t)crc32(0, d.data(), (uInt)d.size()), at = (uint32_t)out.size();
        le(out, 0x04034b50, 4); le(out, 20, 2); le(out, 0, 2); le(out, 8, 2); le(out, 0, 4);
        le(out, crc, 4); le(out, z.size(), 4); le(out, d.size(), 4); le(out, name.size(), 2); le(out, 0, 2);
        add(out, name);
        out.insert(out.end(), z.begin(), z.end());
        le(cd, 0x02014b50, 4); le(cd, 20, 2); le(cd, 20, 2); le(cd, 0, 2); le(cd, 8, 2); le(cd, 0, 4);
        le(cd, crc, 4); le(cd, z.size(), 4); le(cd, d.size(), 4); le(cd, name.size(), 2); le(cd, 0, 2); le(cd, 0, 2);
        le(cd, 0, 2); le(cd, 0, 2); le(cd, 0, 4); le(cd, at, 4);
        add(cd, name);
    }
    uint32_t off = (uint32_t)out.size(), n = (uint32_t)files.size(), size = (uint32_t)cd.size();
    out.insert(out.end(), cd.begin(), cd.end());
    le(out, 0x06054b50, 4); le(out, 0, 4); le(out, n, 2); le(out, n, 2); le(out, size, 4); le(out, off, 4); le(out, 0, 2);
    return out;
}
static Bytes img3(const std::string& payload) {
    Bytes b = bytes("3gmI"), tag = bytes("ATAD");
    le(tag, 12 + payload.size(), 4); le(tag, payload.size(), 4); add(tag, payload);
    le(b, 20 + tag.size(), 4); le(b, 0, 4); le(b, 0, 4); le(b, 0, 4);
    b.insert(b.end(), tag.begin(), tag.end());
    return b;
}
static Bytes ipsw_of(const Bytes& dmg) {
    return zip({{"Restore.plist", bytes("<plist><dict><key>SystemRestoreImages</key><dict><key>User</key><string>root.dmg</string></dict></dict></plist>")},
                {"Firmware/all_flash/all_flash.n90ap/DeviceTree.n90ap.img3", img3("devicetree")},
                {"root.dmg", dmg}});
}

// ---- the volume ----
static const std::string kBig(100000, 'x');
static std::vector<Obj> good() {
    std::vector<Obj> v;
    uint32_t id = 16;
    auto add_obj = [&](uint32_t parent, const std::u16string& name, uint16_t mode, const std::string& data = "") -> Obj& {
        Obj o; o.parent = parent; o.id = id++; o.name = name; o.mode = mode; o.data = bytes(data);
        v.push_back(o);
        return v.back();
    };
    auto dir = [&](uint32_t parent, const std::u16string& name, uint16_t perm = 0755) { return add_obj(parent, name, (uint16_t)(0040000 | perm)).id; };
    uint32_t sbin = dir(2, u"sbin"), ro = dir(2, u"ro", 0555), usr = dir(2, u"usr"), standalone = dir(usr, u"standalone"), update = dir(standalone, u"update");
    add_obj(sbin, u"launchd", 0100755, "launchd");
    add_obj(update, u"gone", 0100644, "pruned");
    add_obj(ro, u"suid", 0104755, kBig).uid = 0;
    add_obj(ro, u"mobile", 0100600, "m").uid = 501;
    add_obj(2, u"empty", 0100644);
    add_obj(2, u"rel", 0120755, "sbin/launchd");
    add_obj(2, u"abs", 0120755, "/private/var/x");
    add_obj(2, u"e\u0301 \U0001F600", 0100644, "decomposed");   // NFD stays NFD
    add_obj(2, u"a/b", 0100644, "colon");                          // on disk '/', shown ':'
    add_obj(2, std::u16string(255, u'n'), 0100644, "long");
#ifndef __APPLE__
    add_obj(2, u"Case", 0100644, "upper");
    add_obj(2, u"case", 0100644, "lower");
#endif
    uint32_t deep = 2;
    for (int i = 0; i < 40; ++i) deep = dir(deep, u"deep-folder-name-xx");
    add_obj(deep, u"bottom", 0100644, "deep");
    uint32_t priv = dir(2, std::u16string(u"\0\0\0\0HFS+ Private Data", 21));
    add_obj(priv, u"iNode77", 0100644, "shared by two names");
    for (const char16_t* n : {u"link-b", u"link-a"}) { Obj& o = add_obj(sbin, n, 0100644); o.hlnk = true; o.special = 77; }
    Bytes plain = bytes(std::string(200000, 'q') + "end"), inline_data = bytes("inline compressed text, text, text");
    add_obj(2, u"inline", 0100644).decmpfs = decmpfs_hdr(3, inline_data.size(), deflated(inline_data, 15));
    Obj& c = add_obj(2, u"blocks", 0100644);
    c.decmpfs = decmpfs_hdr(4, plain.size());
    uint32_t nblk = (uint32_t)((plain.size() + 65535) / 65536);
    Bytes table, body;
    le(table, nblk, 4);
    for (uint32_t i = 0; i < nblk; ++i) {
        size_t a = i * 65536, n = std::min<size_t>(65536, plain.size() - a);
        Bytes z = deflated(Bytes(plain.begin() + a, plain.begin() + a + n), 15);
        le(table, 4 + 8 * nblk + body.size(), 4); le(table, z.size(), 4);
        body.insert(body.end(), z.begin(), z.end());
    }
    c.rsrc.assign(0x100, 0);
    be(c.rsrc, 0, 0x100, 4);
    c.rsrc.resize(0x104);
    c.rsrc.insert(c.rsrc.end(), table.begin(), table.end());
    c.rsrc.insert(c.rsrc.end(), body.begin(), body.end());
    return v;
}

// ---- running ----
static std::string g_dir;
static void wipe(const std::string& p) {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (!it->is_symlink(ec) && it->is_directory(ec)) ::chmod(it->path().c_str(), 0755);
    fs::remove_all(p, ec);
}
static void save(const std::string& p, const Bytes& b) {
    FILE* f = fopen(p.c_str(), "wb");
    if (!f || fwrite(b.data(), 1, b.size(), f) != b.size()) { perror(p.c_str()); exit(2); }
    fclose(f);
}
static std::string slurp(const std::string& p) {
    std::string s;
    if (FILE* f = fopen(p.c_str(), "rb")) {
        char b[65536];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
        fclose(f);
    }
    return s;
}
// iOS 7.0 only: wirelessproxd is disabled in the overlay's launchd overrides; other entries stay.
static void overrides() {
    std::string root = g_dir + "/sv", ov = g_dir + "/ov", err;
    std::string f = ov + "/private/var/db/launchd.db/com.apple.launchd/overrides.plist";
    fs::create_directories(root + "/System/Library/CoreServices");
    auto version = [&](const char* build) {
        save(root + "/System/Library/CoreServices/SystemVersion.plist",
             bytes("<plist version=\"1.0\"><dict><key>ProductBuildVersion</key><string>" + std::string(build) + "</string></dict></plist>"));
    };
    version("11D257");
    CHECK(ipsw::launchd_overrides(root, ov, &err) && !fs::exists(f));
    version("11A465");
    CHECK(ipsw::launchd_overrides(root, ov, &err));
    CHECK(slurp(f).find("com.apple.wirelessproxd") != std::string::npos && slurp(f).find("Disabled") != std::string::npos);
    save(f, bytes("<plist version=\"1.0\"><dict><key>other.job</key><dict><key>Disabled</key><false/></dict></dict></plist>"));
    CHECK(ipsw::launchd_overrides(root, ov, &err));
    std::string both = slurp(f);
    CHECK(both.find("other.job") != std::string::npos && both.find("com.apple.wirelessproxd") != std::string::npos);
    CHECK(ipsw::launchd_overrides(root, ov, &err) && slurp(f) == both);   // already there: not rewritten
    wipe(root);
    wipe(ov);
}

static ipsw::PackageResult package(const Bytes& archive, const std::string& out, const std::function<bool(const char*, uint64_t, uint64_t)>& cb = {}) {
    save(g_dir + "/in.ipsw", archive);
    ipsw::PackageOptions o;
    o.ipsw = g_dir + "/in.ipsw"; o.pkgdir = out; o.board = "n90ap"; o.progress = cb;
    return ipsw::build_package(o);
}

static void check_tree(const std::string& r, bool linked) {
    CHECK(slurp(r + "/sbin/launchd") == "launchd");
    CHECK(slurp(r + "/ro/suid") == kBig);
    CHECK(slurp(r + "/e\xcc\x81 \xf0\x9f\x98\x80") == "decomposed");
    CHECK(slurp(r + "/a:b") == "colon");
    CHECK(slurp(r + "/" + std::string(255, 'n')) == "long");
    CHECK(slurp(r + "/inline") == "inline compressed text, text, text");
    CHECK(slurp(r + "/blocks") == std::string(200000, 'q') + "end");
    CHECK(slurp(r + "/sbin/link-a") == "shared by two names" && slurp(r + "/sbin/link-b") == "shared by two names");
    std::string deep = r;
    for (int i = 0; i < 40; ++i) deep += "/deep-folder-name-xx";
    CHECK(slurp(deep + "/bottom") == "deep");
    struct stat a, b;
    CHECK(::stat((r + "/ro").c_str(), &a) == 0 && (a.st_mode & 07777) == 0555);
    CHECK(::stat((r + "/ro/suid").c_str(), &a) == 0 && (a.st_mode & 0777) == 0755);
    CHECK(::stat((r + "/sbin/link-a").c_str(), &a) == 0 && ::stat((r + "/sbin/link-b").c_str(), &b) == 0 && (a.st_ino == b.st_ino) == linked);
    char t[256] = {};
    CHECK(::readlink((r + "/abs").c_str(), t, sizeof t - 1) > 0 && !strcmp(t, "/private/var/x"));
    CHECK(!fs::exists(r + "/usr/standalone/update"));
#ifndef __APPLE__
    CHECK(slurp(r + "/Case") == "upper" && slurp(r + "/case") == "lower");
#endif
}

static void valid() {
    Bytes img = hfs(good()), archive = ipsw_of(udif(img));
    std::string out = g_dir + "/pkg", manifest;
    for (bool no_link : {false, true}) {
        g_no_link = no_link;
        auto r = package(archive, out);
        if (!r.ok) printf("package: %s\n", r.error.c_str());
        CHECK(r.ok && ipsw::package_ready(out));
        check_tree(out + "/rootfs", !no_link);
        std::string m = slurp(out + "/rootfs.manifest.tsv");
        std::vector<std::string> lines;
        for (size_t a = 0, z; (z = m.find('\n', a)) != std::string::npos; a = z + 1) lines.push_back(m.substr(a, z - a + 1));
        CHECK(!lines.empty() && std::is_sorted(lines.begin(), lines.end()));
        CHECK(m.find("ro/mobile\t100600\t501\t0\n") != std::string::npos);
        CHECK(manifest.empty() || manifest == m);   // the same whether or not link() works
        manifest = m;
        CHECK(slurp(out + "/DeviceTree.bin") == "devicetree");
        CHECK(!fs::exists(out + ".building"));
    }
    g_no_link = false;

    // a stop in the middle: nothing is left behind in package mode, and the next run succeeds
    int calls = 0;
    auto r = package(archive, g_dir + "/pkg2", [&](const char* stage, uint64_t, uint64_t) { return strcmp(stage, "decrypt+extract") || ++calls < 3; });
    CHECK(!r.ok && !fs::exists(g_dir + "/pkg2") && !fs::exists(g_dir + "/pkg2.building"));
    CHECK(package(archive, g_dir + "/pkg2").ok);

#ifndef __APPLE__
    // plain mode: a stopped run is recognised and redone; a finished one is not overwritten
    ipsw::BuildOptions o;
    save(g_dir + "/in.ipsw", archive);
    o.ipsw = g_dir + "/in.ipsw"; o.outdir = g_dir + "/plain"; o.board = "n90ap";
    calls = 0;
    o.progress = [&](const char* stage, uint64_t, uint64_t) { return strcmp(stage, "decrypt+extract") || ++calls < 30; };
    CHECK(!ipsw::build_root(o).ok && fs::exists(o.outdir + "/.ipsw2root-partial"));
    o.progress = nullptr;
    auto again = ipsw::build_root(o);
    if (!again.ok) printf("redo: %s\n", again.error.c_str());
    CHECK(again.ok && !fs::exists(o.outdir + "/.ipsw2root-partial") && slurp(o.outdir + "/rootfs/ro/suid") == kBig);
    CHECK(!ipsw::build_root(o).ok);
#endif
}

#ifndef __APPLE__
static std::string g_outside;
static void sentinel() {   // the folder next to the outputs must stay as it was made
    CHECK(slurp(g_outside + "/keep") == "keep");
    CHECK(slurp(g_outside + "/standalone/update/host-file") == "host");
    size_t n = 0;
    for (auto& e : fs::recursive_directory_iterator(g_outside)) { (void)e; ++n; }
    CHECK(n == 4);
    for (auto& e : fs::directory_iterator(g_dir)) {
        std::string f = e.path().filename().string();
        CHECK(f == "in.ipsw" || f == "outside" || f == "pkg" || f == "pkg2" || f == "plain" || f == "bad" || f == "bad.building" || f == "d" || f == "d.dmg" || f == "sv" || f == "ov");
    }
}

static void damaged() {
    g_outside = g_dir + "/outside";
    fs::create_directories(g_outside + "/standalone/update");
    save(g_outside + "/keep", bytes("keep"));
    save(g_outside + "/standalone/update/host-file", bytes("host"));
    std::string bad = g_dir + "/bad";
    auto refuse = [&](const char* what, std::vector<Obj> v) {
        auto r = package(ipsw_of(udif(hfs(v))), bad);
        printf("  %-28s %s\n", what, r.ok ? "accepted" : r.error.c_str());
        CHECK(!r.ok && !fs::exists(bad) && !fs::exists(bad + ".building"));
        sentinel();
    };
    auto with = [&](const std::function<void(std::vector<Obj>&)>& f) { auto v = good(); f(v); return v; };
    auto file = [](const std::u16string& name, uint16_t mode, const std::string& data, uint32_t parent = 2) {
        static uint32_t id = 5000;
        Obj o; o.parent = parent; o.id = id++; o.name = name; o.mode = mode; o.data = bytes(data);
        return o;
    };
    // ".." and a name whose on-disk ':' would become '/'
    refuse("file named ..", with([&](auto& v) { v.push_back(file(u"..", 0100644, "x")); }));
    refuse("file named :..:outside:new", with([&](auto& v) { v.push_back(file(u":..:outside:new", 0100644, "x")); }));
    refuse("folder named ..", with([&](auto& v) {
        v.push_back(file(u"..", 0040755, "")); v.push_back(file(u"new", 0100644, "x", v.back().id)); }));
    uint32_t usr = 0;
    for (auto& o : good()) if (o.name == u"usr") usr = o.id;
    refuse("folder named .HFS:..:..", with([&](auto& v) {
        v.push_back(file(u".HFS", 0040755, "", usr));
        v.push_back(file(u".HFS:..:..:..:..:outside", 0040755, "", usr)); v.push_back(file(u"new", 0100644, "x", v.back().id)); }));
    refuse("link for the private folder", with([&](auto& v) {
        uint32_t priv = 0;
        for (auto& o : v) if (o.name.find(u"HFS+ Private Data") != std::u16string::npos) priv = o.id;
        v.push_back(file(std::u16string(u"\0\0\0\0HFS+ Private Data", 21), 0120755, "../../outside"));
        v.push_back(file(u"sub", 0040755, "", priv)); v.push_back(file(u"new", 0100644, "x", v.back().id)); }));
    refuse("file without a folder", with([&](auto& v) { v.push_back(file(u"orphan", 0100644, "x", 999999)); }));
    refuse("link, then file over it", with([&](auto& v) {
        v.push_back(file(u"esc", 0120755, "../../outside/keep")); v.push_back(file(u"esc", 0100644, "overwritten")); }));
    refuse("link, then folder over it", with([&](auto& v) {
        v.push_back(file(u"esc", 0120755, "../../outside")); v.push_back(file(u"esc", 0040755, "")); v.push_back(file(u"new", 0100644, "x", v.back().id)); }));
    refuse("link target too long", with([&](auto& v) { v.push_back(file(u"l", 0120755, std::string(5000, 'a'))); }));
    refuse("size claims 1 PB", with([&](auto& v) { Obj o = file(u"huge", 0100644, "x"); o.lie = 1ull << 50; v.push_back(o); }));
    refuse("decmpfs claims 1 TB", with([&](auto& v) { Obj o = file(u"z", 0100644, ""); o.decmpfs = decmpfs_hdr(3, 1ull << 40, bytes("x")); v.push_back(o); }));
    refuse("decmpfs type 4, no fork", with([&](auto& v) { Obj o = file(u"z", 0100644, ""); o.decmpfs = decmpfs_hdr(4, 10); v.push_back(o); }));
    refuse("decmpfs longer than claimed", with([&](auto& v) { Obj o = file(u"z", 0100644, ""); o.decmpfs = decmpfs_hdr(3, 2, deflated(bytes("long text"), 15)); v.push_back(o); }));
    {   // usr is a link out of the tree: the pruning step must not follow it
        std::vector<Obj> v;
        v.push_back(file(u"usr", 0120755, g_outside));
        uint32_t sbin;
        v.push_back(file(u"sbin", 0040755, "")); sbin = v.back().id;
        v.push_back(file(u"launchd", 0100755, "l", sbin));
        auto r = package(ipsw_of(udif(hfs(v))), bad);
        CHECK(r.ok);
        sentinel();
        wipe(bad);
    }
    refuse("folders in a cycle", with([&](auto& v) {
        Obj a = file(u"a", 0040755, ""), b = file(u"b", 0040755, "", a.id);
        a.parent = b.id; v.push_back(a); v.push_back(b); }));

    Bytes img = hfs(good()), dmg = udif(img), ipsw = ipsw_of(dmg);
    auto any = [&](const Bytes& archive) { package(archive, bad); wipe(bad); wipe(bad + ".building"); sentinel(); };
    CHECK(!package(ipsw_of(udif(img, 1ull << 40)), bad).ok);
    for (size_t cut : {(size_t)0, (size_t)1, (size_t)21, ipsw.size() / 3, ipsw.size() - 23, ipsw.size() - 1}) any(Bytes(ipsw.begin(), ipsw.begin() + cut));
    for (size_t cut : {(size_t)511, dmg.size() / 2, dmg.size() - 512, dmg.size() - 1}) any(ipsw_of(Bytes(dmg.begin(), dmg.begin() + cut)));
    for (size_t cut : {(size_t)1025, (size_t)1536, img.size() / 2, img.size() - NODE}) any(ipsw_of(udif(Bytes(img.begin(), img.begin() + cut))));
    for (size_t field : {0u, 8u, 12u, 16u, 20u}) {   // every size in the zip's end record
        Bytes z = ipsw;
        if (field + 4 <= 22) memset(&z[z.size() - 22 + field], 0xff, std::min<size_t>(4, 22 - field));
        any(z);
    }
    // random damage, fixed seed: the image itself (every parser behind it), then the containers around it
    uint32_t seed = 1;
    auto rnd = [&](size_t n) { seed = seed * 1103515245 + 12345; return (size_t)((seed >> 8) % n); };
    const char* rounds = getenv("IPSW_TEST_ROUNDS");
    int n = rounds ? atoi(rounds) : 1500;
    std::string d = g_dir + "/d", df = g_dir + "/d.dmg";
    for (int i = 0; i < n; ++i) {
        Bytes m = img;
        // Aim at what is parsed: the volume header and the B-trees (the last blocks of the image).
        for (int k = 0, flips = 1 + (int)rnd(6); k < flips; ++k) {
            size_t at = rnd(4) == 0 ? 1024 + rnd(512) : img.size() - 1 - rnd(std::min<size_t>(img.size() - 2048, 6 * NODE));
            if (rnd(2)) at = at / 2 * 2;
            m[at] = rnd(3) == 0 ? 0xff : rnd(2) ? 0 : (uint8_t)rnd(256);
        }
        save(df, m);
        ipsw::ExtractStats st;
        std::string err;
        ipsw::extract_dmg(df, {}, d, &st, {}, &err);
        wipe(d);
        if (i % 50 == 0) sentinel();
    }
    for (int i = 0; i < n / 3; ++i) {
        Bytes m = rnd(2) ? ipsw : ipsw_of([&] { Bytes u = dmg; for (int k = 0; k < 4; ++k) u[u.size() - 1 - rnd(1500)] = (uint8_t)rnd(256); return u; }());
        if (rnd(2)) for (int k = 0; k < 4; ++k) m[m.size() - 1 - rnd(400)] = (uint8_t)rnd(256);
        any(m);
    }
    sentinel();
}
#endif

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: ipsw_test <new dir>\n"); return 2; }
    g_dir = argv[1];
    if (::mkdir(g_dir.c_str(), 0755) != 0) { perror(argv[1]); return 2; }
    overrides();
    valid();
#ifndef __APPLE__
    damaged();
#endif
    if (!failures) wipe(g_dir);
    printf("%s\n", failures ? "FAILED" : "ipsw_test: all passed");
    return failures != 0;
}
