#include "host_devices.h"

#include <cstdlib>

#include "ipsw.h"

namespace purplish {
namespace {

// SHA-1 of Apple's (or the archive's) file, copied from the comments of the firmware table (ipsw/package.mm),
// which has no field for it. A row without one is checked by its size and the zip's checksums only.
constexpr struct { const char *filename, *sha1; } kSha1[] = {
    {"iPhone4,1_6.1.3_10B329_Restore.ipsw", "7a62ee60b574301a6aafc48dcc9cccf0894ffb27"},
    {"iPad2,5_6.1.3_10B329_Restore.ipsw", "02a679b092037c2086fb27646c1ca2698307c7f4"},
    {"iPod5,1_6.1.3_10B329_Restore.ipsw", "9cd17c39294c62447c2a6ef2e4e9445b98ce88a4"},
    {"iPhone2,1_6.1.3_10B329_Restore.ipsw", "15e92a89ff3caf51523962fdb125e918d78c1807"},
    {"iPhone5,1_6.1.4_10B350_Restore.ipsw", "53b6aa61ee9c258ea66d8c28bb5bfe3fd4ba7939"},
    {"iPhone2,1_6.1.6_10B500_Restore.ipsw", "eb7f495760a500bb284b07f11492a4fadf687802"},
    {"iPod4,1_6.1.6_10B500_Restore.ipsw", "693bb78c8f6baf4186f7797bf3a0ef7d3b18255e"},
    {"iPhone5,1_9.3.5_13G36_Restore.ipsw", "37ed8a2f652dd7d46dfd20268c2a259703a46d6e"},
    {"iPhone5,1_10.3.3_14G60_Restore.ipsw", "db8a4d22bda6b9a88b429eb439b5721ceb4e9fd3"},
    {"iPhone8,1_9.3.5_13G36_Restore.ipsw", "0f04c6e685a1ffc87b0bb3ff6bdf390b962cf95d"},
    {"iPhone8,1_10.3.3_14G60_Restore.ipsw", "c5e6caabd61022ed5580301cd8fec3c6c4bb4abf"},
    {"iPhone3,1_7.1.2_11D257_Restore.ipsw", "81da17b3e893a61508fe203849b7e1f60e2127b1"},
    {"iPhone5,1_7.1.2_11D257_Restore.ipsw", "bf9be36c5141da03213507d2ca1813421fed83e3"},
    {"iPhone6,1_7.1.2_11D257_Restore.ipsw", "d4b2280d210ec61c14a8c82ddde50d8da3b40e31"},
    {"iPhone6,1_7.0.1_11A470a_Restore.ipsw", "df7c1790291470e1a734f16adc122c3b1dc993f2"},
    {"iPhone6,1_8.0_12A365_Restore.ipsw", "a1fdf212c4cd705bc5c81c5e79b98f951206a298"},
    {"iPhone7,2_8.0_12A365_Restore.ipsw", "b7851e068a6187cd0b85c4137d1a8844776b6e2c"},
    {"iPhone3,1_5.0_9A334_Restore.ipsw", "8f070dc74f5dae469d655d8795fbc7cd13466f01"},
    {"iPhone4,1_5.0_9A334_Restore.ipsw", "254b52c3404c17b88a3c1f12a6b67426769e0aa6"},
    {"iPhone4,1_5.1.1_9B206_Restore.ipsw", "ac99928cc52fcb24502959ace3c36a63ba75ab6c"},
    {"iPhone3,1_5.1.1_9B206_Restore.ipsw", "a03a29c4dd2016edb3da72c3e26e30fbf0f42b2f"},
    {"iPhone2,1_5.1.1_9B206_Restore.ipsw", "2a35ac00cd00c4bc499a971391b99471bf2fdd05"},
    {"iPhone3,1_4.2.1_8C148_Restore.ipsw", "b8b485c111fc25515487dbada0f2e630b66ccdb1"},
    {"iPhone3,1_4.0_8A293_Restore.ipsw", "171c2a3995fa149f2a369ccd87f82c5c30da3f88"},
    {"iPhone3,1_4.3.5_8L1_Restore.ipsw", "7099307319c669356955e9aff11a3129d6b8d8b4"},
    {"iPhone3,1_4.3.3_8J2_Restore.ipsw", "7dcfd428d08e089f41ceb984ad0ce57d374fde04"},
    {"iPhone2,1_4.3.5_8L1_Restore.ipsw", "80119c009590066dc093ccaeafc9056c05fb73ff"},
    {"iPhone2,1_3.1.3_7E18_Restore.ipsw", "8cb3775e62c6f72059a962bf891b4e145b965052"},
    {"iPad1,1_3.2_7B367_Restore.ipsw", "172e8297af74b91971a802e6ad137c891f553099"},
    {"iPhone1,1_1.0_1A543a_Restore.ipsw", "fb8bb3ee2e9a997affbb97868599f2995c78209c"},
    {"iPod1,1_1.1_3A101a_Restore.ipsw", "9b0d83c7f8b4328174a3f31e0e93f60e591ae143"},
    {"iPod1,1_3.1.3_7E18_Restore.ipsw", "5f897990f19d2f093b35e0813d7d77806404fb1f"},
    {"iPhone1,2_2.0_5A347_Restore.ipsw", "af9506ca0034e462674f9f59c5406f159eaf9fc1"},
    {"iPhone1,2_2.2.1_5H11_Restore.ipsw", "e0098e6fab5c90b59e067e03ae3ccd4a7cd0f39c"},
    {"iPod2,1_2.2.1_5H11a_Restore.ipsw", "9af5625ea34acdd8abeb6fce71a72651d0c815d5"},
    {"iPod2,1_3.1.3_7E18_Restore.ipsw", "5f4f5c01eda2f811f73167e7d1f82dbeed82367b"},
    {"iPod2,1_4.2.1_8C148_Restore.ipsw", "b9efddc7bb4350c237a8d3846af61bbfc8a2f647"},
};

Device from_row(const ipsw::Firmware& f) {
    Device d;
    d.os = f.profile;
    d.board = f.board;
    d.id = d.os + ":" + d.board;
    d.product = f.device;
    d.version = f.version;
    d.build = f.build;
    d.url = f.url;
    d.filename = f.filename;
    d.ipsw_size = f.size;
    for (const auto& h : kSha1)
        if (d.filename == h.filename) d.sha1 = h.sha1;
    // Its APFS image can be read now (ipsw/apfs.cpp), but no boot of it off Apple works yet.
    if (d.id == "ios10.3.3:n71ap") d.unbuildable = "This version cannot be built on this device yet.";
    // The OS's first row keeps the plain name; other boards add theirs (apprt/ios/main.mm pkg_dir_for).
    d.package = "ios" + ipsw::package_os_tag(&f) + "-ipsw";
    if (&f != ipsw::known_firmware(f.profile)) d.package += "-" + d.board;
    return d;
}

}  // namespace

std::vector<Device> devices() {
    size_t n = 0;
    const ipsw::Firmware* rows = ipsw::firmware_rows(&n);
    std::vector<Device> out;
    for (size_t i = 0; i < n; i++) out.push_back(from_row(rows[i]));
    return out;
}

bool find_device(const std::string& profile, Device* out) {
    const ipsw::Firmware* f = ipsw::known_firmware(profile);
    if (!f) return false;
    if (out) *out = from_row(*f);
    return true;
}

bool find_device_by_ipsw(const std::string& path, Device* out) {
    const std::string name = path.substr(path.find_last_of('/') + 1);
    for (const Device& d : devices())
        if (d.filename == name) {
            if (out) *out = d;
            return true;
        }
    return false;
}

int version_major(const Device& d) { return atoi(d.version.c_str()); }

}  // namespace purplish
