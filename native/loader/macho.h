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
    bool is64 = false;          // arm64 image: addresses above are offsets in the 4 GB window (kern/abi64.h)
    uint32_t text_lo = 0, text_hi = 0;   // first executable segment (arm64: window offsets); 0 = none
};

// Load a Mach-O file (host path) at its preferred address. Returns false + err on failure.
// want64: take the arm64 slice of a fat file (64-bit device), and accept thin arm64 files.
// slide64: added to an arm64 MH_PIE image (keeps the main executable off window offset 0, which the kernel reads as NULL).
bool load_macho(mem::GuestMem& m, const std::string& host_path, Image& out, std::string& err, bool want64 = false,
                uint32_t slide64 = 0, uint32_t slide32 = 0);
// slide32: added to a 32-bit MH_DYLINKER linked at vmaddr 0 (iOS 10 dyld is slid by the kernel; older dylds sit at a fixed address).
// Does this program run as arm64 on a 64-bit device? Not when that slice is still encrypted and a 32-bit one is not.
bool has_arm64_slice(const std::string& host_path, bool* has_arm32 = nullptr);

// Map dyld_shared_cache_armv7 at its preferred addresses. Returns base (0 on failure).
// The arm64 cache (dyld_shared_cache_arm64, at 0x180000000) maps at window offsets (address - 4 GB).
uint32_t map_shared_cache(mem::GuestMem& m, const std::string& host_path, std::string& err, uint32_t* hi = nullptr);

// Build the initial stack like XNU exec: [mh][argc][argv..0][envp..0][apple..0] strings.
// Returns the initial sp.
uint32_t build_stack(mem::GuestMem& m, uint32_t stack_top, uint32_t stack_size, uint32_t mh,
                     const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                     const std::vector<std::string>& apple);
// 64-bit task: 8-byte words, pointers as window addresses (offset + 4 GB). Arguments are window offsets.
uint32_t build_stack64(mem::GuestMem& m, uint32_t stack_top, uint32_t stack_size, uint32_t mh,
                       const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                       const std::vector<std::string>& apple);

}  // namespace loader
