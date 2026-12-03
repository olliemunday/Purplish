// Mach-O loader (32-bit ARM): fat -> armv7 slice, LC_SEGMENT, LC_UNIXTHREAD / LC_MAIN,
// LC_LOAD_DYLINKER. Plus the dyld shared cache and the XNU-style initial stack.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace mem { class GuestMem; }

namespace loader {

struct Image {
    uint32_t mach_header = 0;   // guest address of the mach header
    uint32_t entry = 0;         // LC_UNIXTHREAD pc (or LC_MAIN entry); bit 0 = Thumb
    bool has_main = false;      // LC_MAIN (entry is main(), dyld calls it)
    std::string dylinker;       // LC_LOAD_DYLINKER path
    uint32_t end = 0;           // highest mapped address
    uint32_t all_image_info = 0, all_image_info_size = 0;   // dyld's __DATA,__all_image_info (xnu note_all_image_info_section)
};

// Load a Mach-O file (host path) at its preferred address. Returns false + err on failure.
bool load_macho(mem::GuestMem& m, const std::string& host_path, Image& out, std::string& err);

// Map dyld_shared_cache_armv7 at its preferred addresses. Returns base (0 on failure).
uint32_t map_shared_cache(mem::GuestMem& m, const std::string& host_path, std::string& err, uint32_t* hi = nullptr);

// Build the initial stack like XNU exec: [mh][argc][argv..0][envp..0][apple..0] strings.
// Returns the initial sp.
uint32_t build_stack(mem::GuestMem& m, uint32_t stack_top, uint32_t stack_size, uint32_t mh,
                     const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                     const std::vector<std::string>& apple);

}  // namespace loader
