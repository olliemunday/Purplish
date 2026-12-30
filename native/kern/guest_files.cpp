#include "kern/guest_files.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "kern/guestfs.h"
#include "plat/plist.h"

namespace {

using plat::plist::Value;

std::string decode(const char* s) {
    std::string out;
    auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
    for (; *s; s++) {
        if (*s == '%' && hex(s[1]) >= 0 && hex(s[2]) >= 0) {
            out += (char)(hex(s[1]) * 16 + hex(s[2]));
            s += 2;
        } else {
            out += *s;
        }
    }
    return out;
}

std::string encode(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c > 0x20 && c < 0x7f && c != '%' && c != '"' && c != '\\') {
            out += (char)c;
        } else {
            char hex[4];
            snprintf(hex, sizeof hex, "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

const char* code(int e) {
    switch (e) {
    case 0: return "";
    case ENXIO: return "not-started";
    case EEXIST: case ENOTEMPTY: return "exists";
    case ENOENT: return "missing";
    case ENOTDIR: return "not-folder";
    case EINVAL: return "into-itself";
    case EPERM: case EACCES: return "refused";
    case ENOSPC: return "no-space";
    case EAGAIN: return "starting";
    default: return "failed";
    }
}

struct Entry { std::string kind, size, mtime, flags, name, app; };

struct Files {
    const char *root, *overlay;

    int list(const std::string& dir, std::vector<Entry>& out) const {
        char* text = nullptr;
        size_t n = 0;
        if (int e = purplish_fs_list(root, overlay, dir.c_str(), &text, &n)) return e;
        for (const char *p = text, *end = text + n; p < end; p += strlen(p) + 1) {
            Entry e;
            const char* at = p;
            for (std::string* field : {&e.kind, &e.size, &e.mtime, &e.flags}) {
                const char* tab = strchr(at, '\t');
                if (!tab) break;
                field->assign(at, tab);
                at = tab + 1;
            }
            e.name = at;
            out.push_back(std::move(e));
        }
        purplish_fs_free(text);
        return 0;
    }

    Value plist(const std::string& path) const {
        Value v;
        char* text = nullptr;
        size_t n = 0;
        if (purplish_fs_read(root, overlay, path.c_str(), 4 << 20, &text, &n) == 0) {
            if (!plat::plist::parse(text, n, &v)) v = Value();
            purplish_fs_free(text);
        }
        return v;
    }

    // Name and bundle id of the app in one container of apps. False: there is none.
    bool app(const std::string& folder, std::string& name, std::string& id) const {
        std::vector<Entry> in;
        if (list(folder, in)) return false;
        for (const Entry& e : in) {
            if (e.kind != "d" || !ends(e.name, ".app")) continue;
            const Value info = plist(folder + "/" + e.name + "/Info.plist");
            name = text(info, "CFBundleDisplayName");
            if (name.empty()) name = text(info, "CFBundleName");
            if (name.empty()) name = e.name.substr(0, e.name.size() - 4);
            id = text(info, "CFBundleIdentifier");
            return true;
        }
        return false;
    }

    // As AppNames in ui/Sources/Files.swift: iOS 2-7 keep an app with its data in mobile/Applications/<UUID>, iOS 8 and
    // later the app in Containers/Bundle/Application/<UUID> and its data in Containers/Data/Application/<UUID>.
    void name_apps(const std::string& dir, std::vector<Entry>& entries) const {
        const std::string data = "/Containers/Data/Application", bundle = "/Containers/Bundle/Application";
        const bool is_data = ends(dir, data);
        if (!is_data && !ends(dir, bundle) && !ends(dir, "/mobile/Applications")) return;
        std::string name, id;
        std::map<std::string, std::string> names;
        if (is_data) {
            const std::string apps = dir.substr(0, dir.size() - data.size()) + bundle;
            std::vector<Entry> in;
            list(apps, in);
            for (const Entry& e : in)
                if (e.kind == "d" && app(apps + "/" + e.name, name, id)) names[id] = name;
        }
        for (Entry& e : entries) {
            if (e.kind != "d" || e.name.size() != 36 || e.name[8] != '-') continue;
            if (!is_data) {
                if (app(dir + "/" + e.name, name, id)) e.app = name;
                continue;
            }
            id = text(plist(dir + "/" + e.name + "/.com.apple.mobile_container_manager.metadata.plist"), "MCMMetadataIdentifier");
            const auto it = names.find(id);
            e.app = it != names.end() ? it->second : id;
        }
    }

    static bool ends(const std::string& s, const std::string& with) {
        return s.size() >= with.size() && s.compare(s.size() - with.size(), with.size(), with) == 0;
    }
    static std::string text(const Value& dict, const char* key) {
        const Value* v = dict.get(key);
        return v && v->is(Value::Type::String) ? v->s : "";
    }
};

int run(const Files& f, const std::vector<std::string>& w, std::vector<Entry>& entries) {
    const std::string op = w.empty() ? "" : w[0];
    const char *a = w.size() > 1 ? w[1].c_str() : nullptr, *b = w.size() > 2 ? w[2].c_str() : nullptr;
    if (op == "list" && a) {
        const int e = f.list(a, entries);
        if (!e) f.name_apps(a, entries);
        return e;
    }
    if (op == "mkdir" && a) return purplish_fs_mkdir(f.root, f.overlay, a);
    if (op == "remove" && a) return purplish_fs_remove(f.root, f.overlay, a);
    if (op == "move" && b) return purplish_fs_move(f.root, f.overlay, a, b);
    if (op == "import" && b) return purplish_fs_import(f.root, f.overlay, a, b);
    if (op == "export" && b) return purplish_fs_export(f.root, f.overlay, a, b);
    return ENOSYS;
}

}  // namespace

extern "C" int purplish_files(const char* root, const char* overlay, int argc, const char* const* argv, const char* out,
                              bool live_only) {
    std::vector<std::string> words;
    for (int i = 0; i < argc; i++) words.push_back(decode(argv[i]));
    std::vector<Entry> entries;
    const int e = live_only && !guestfs_is_live(root, overlay) ? EAGAIN : run({root, overlay}, words, entries);
    std::string j = std::string("{\"error\":\"") + code(e) + "\",\"detail\":\"" + (e ? encode(strerror(e)) : "") + "\"";
    if (!e && !words.empty() && words[0] == "list") {
        j += ",\"entries\":[";
        for (const Entry& n : entries) {
            if (j.back() != '[') j += ',';
            j += "[\"" + n.kind + "\"," + n.size + "," + n.mtime + ",\"" + n.flags + "\",\"" + encode(n.name) + "\",\"" + encode(n.app) + "\"]";
        }
        j += "]";
    }
    j += "}\n";
    FILE* to = fopen(out, "w");
    if (!to) return errno;
    const bool wrote = fwrite(j.data(), 1, j.size(), to) == j.size();
    return (fclose(to) == 0 && wrote) ? 0 : EIO;
}
