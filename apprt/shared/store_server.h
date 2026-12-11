// Backend for the stock App Store app (AppStore.app + iTunesStoreUI + itunesstored), served by ipa_server under /s/.
// The bag (ipa_server's /bag.xml) points the store's tabs, purchases and downloads here, so the real iOS 6 App Store
// shows our catalog with its own native UI: Featured, Genius, Top Charts, Search, Updates, app pages and the buy
// button, which installs through itunesstored + installd with the placeholder icon and progress.
//
// Catalog: a built-in demo list (no download: buying shows a dialog) plus every IPA in the store folder set with
// store_set_ipa_dir (installable). A database / Internet Archive source can replace store_catalog() later.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

struct StoreReply {
    int code = 404;
    std::string type;   // Content-Type
    std::string body;
    std::string file;   // or: serve this file (Range aware)
    uint64_t stream_size = 0;                                       // or: stream this many bytes from
    std::function<bool(uint64_t off, void* buf, size_t len)> stream;   // here (Range aware, in order)
};

// Folder with installable IPAs (iPhone app: Documents/Store, Mac app: Application Support/Purplish/Store).
void store_set_ipa_dir(const std::string& dir);
void store_set_bundled_db(const std::string& path);   // the app's own catalog (data/store/catalog.db), used unless <dir>/catalog.db is newer   // also opens <dir>/catalog.db (AppArchive catalog), cache in <dir>/cache
void store_set_home(std::function<void()> press);   // presses Home after a purchase starts (back to SpringBoard)
void store_purchase_started();                     // runs the Home press (also for purchases served by the dev server)
void store_set_os(const std::string& profile);     // guest iOS ("ios6.1.4:n41ap"): the catalog offers what it can run
// Extra <key>..</key> entries for the URL bag (inside its top dict).
std::string store_bag_entries(const std::string& base);
// One request below /s/. `path` has no query; `query` is the raw query string.
void store_handle(const std::string& method, const std::string& path, const std::string& query, const std::string& body,
                  const std::string& base, StoreReply* out);
