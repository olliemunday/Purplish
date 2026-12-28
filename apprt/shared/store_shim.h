// iOS 8 and 9 App Store path for IPA installs: itunesstored gets storeshim.dylib (apprt/ios/guest/storeshim.c) through
// IOSUSER_EXEC_ENV (it has no __RESTRICT section, so the stock binary takes it).
#pragma once
#include <unistd.h>
#include <filesystem>
#include <string>

static const char* const kStoreShimRule = "/iTunesStore.framework/Support/itunesstored:DYLD_INSERT_LIBRARIES=/usr/lib/purplish/storeshim.dylib";

// Copies the dylib into the overlay, or removes it (dylib empty): appinstalld takes the App Store path on iOS 8+ only
// when it is there. True when it is in place.
static inline bool store_shim_seed(const std::string& ov, const std::string& dylib) {
    const std::string dst = ov + "/usr/lib/purplish/storeshim.dylib";
    std::error_code ec;
    if (dylib.empty()) { unlink(dst.c_str()); return false; }
    std::filesystem::create_directories(ov + "/usr/lib/purplish", ec);
    return std::filesystem::copy_file(dylib, dst, std::filesystem::copy_options::overwrite_existing, ec);
}
