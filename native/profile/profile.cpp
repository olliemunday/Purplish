// Profile tables and selection (profile/profile.h, profile/README.md).
#include <atomic>
#include "profile/profile.h"

#include <sys/mount.h>
#ifndef __APPLE__
#include <sys/statvfs.h>
#endif

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "kern/kernel.h"

namespace profile {

// ---- devices ----------------------------------------------------------------------------------
static const Device kDevices[] = {
    // iPhone 4 (GSM), 16 GB black. 640x960 retina, 512 MB, A4.
    {"n90ap", "N90AP", "iPhone3,1", "N90AP", "N90DEV", "MC603", "B", "s5l8930x", "RELEASE_ARM_S5L8930X",
     640, 960, 512, 524288, "AppleD1815PMUPowerSource", 1420, nullptr,
     "armv7", 9, 0x0f8fbc06, 0, "AppleCS42L61Audio", "AppleVXD375", nullptr, 1, "Codec", false,
     "inpt=imic"},   // DT audio-codec mic3-intmic (built-in mic)
    // iPhone 5 (GSM), 16 GB black. 640x1136 retina, 1 GB, A6 (Swift, armv7s, 2 cores). Class names from the
    // 10B329 n41 kernelcache. Video decoder: AppleVXD390 (media/vxd.cpp).
    {"n41ap", "N41AP", "iPhone5,1", "N41AP", "N41DEV", "MD297", "B", "s5l8950x", "RELEASE_ARM_S5L8950X",
     640, 1136, 1024, 1048576, "AppleD1972PMUPowerSource", 1440, nullptr,
     "armv7s", 11, 0x1e2d6381, 1300000000, "AppleCS42L65Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L65Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L65Audio:Reference:glob=ap2x", 2, "Codec", true,
     // DT spi3/audio-codec: mic3a-intmic 'imic' (bottom), mic4a-intmic 'smic', mic4b-intmic 'fmic'.
     // Multi-select: Siri (AVVoiceController) selects the smic + fmic pair at once ("!siz" from the HAL on a single-selector).
     "inpt*=imic/smic/fmic", false, true},
    // iPhone 4S (GSM/CDMA), 16 GB black (iOS 5.0, 5.1.1 and 6.1.3 bring-up). 640x960 retina, 512 MB, A5 (S5L8940X,
    // dual Cortex-A9, armv7, 800 MHz, 1 MB L2 PL310). From the 9A334 n94ap DeviceTree (pmu,d1881, audio-control,cs42l63,
    // vxd,s5l8940x) and kernelcache (AppleD1881PMUPowerSource, AppleCS42L63Audio, AppleVXD390). hw.cpufamily
    // CPUFAMILY_ARM_14 0x96077ef1: the 9A334 kernelcache cpuid code (file offset 0x7e65a) maps MIDR part 0xC09
    // (Cortex-A9) to it. abm_baseband: AppleBaseband entry for locationd's QMI control (main.cpp).
    {"n94ap", "N94AP", "iPhone4,1", "N94AP", "N94DEV", "MD239", "B", "s5l8940x", "RELEASE_ARM_S5L8940X",
     640, 960, 512, 1048576, "AppleD1881PMUPowerSource", 1432, nullptr,
     "armv7", 9, 0x96077ef1, 800000000, "AppleCS42L63Audio", "AppleVXD390",
     "AppleSecondaryAudio:Voice:glob=ap2v/ap2d", 2, "Codec", true,
     "inpt=imic"},   // DT audio-codec mic3-intmic (built-in mic)
    // iPhone 3GS (iOS 3.1.3 bring-up, branch ios-versions), 16 GB black. 320x480, 256 MB, S5L8920 (Cortex-A8), PMU D1755.
    {"n88ap", "N88AP", "iPhone2,1", "N88AP", "N88DEV", "MC131", "B", "s5l8920x", "RELEASE_ARM_S5L8920X",
     320, 480, 256, 262144, "AppleD1755PMUPowerSource", 1219, "AppleM2CLCD",
     "armv7", 9, 0x0f8fbc06, 0, "AppleCS42L61Audio", "AppleVXD375", nullptr, 1, "Codec", false,
     "inpt=imic"},   // built-in mic (iOS 4+; iPhone OS 3 has its own 'inpt' list, audio.cpp)
    // iPhone 2G (iOS 1.0 bring-up, branch ios-versions), 8 GB. 320x480, 128 MB, S5L8900 (ARM1176JZF-S, ARMv6, 412 MHz),
    // 1A543a DeviceTree: compatible M68AP, pmu,pcf50635, audio-control,wm8758 (Wolfson codec), clcd,s5l8900x, mbx,s5l8900x.
    // The IOKit class names below follow those nodes but are not yet checked against the kernelcache (8900 + compressed).
    {"m68ap", "M68AP", "iPhone1,1", "M68AP", "M68DEV", "MA712", "B", "s5l8900x", "RELEASE_ARM_S5L8900X",
     320, 480, 128, 262144, "ApplePCF50635PMUPowerSource", 1400, "AppleH1CLCD",   // 1.0 SpringBoard matches AppleH1CLCD
     // MeCCA (getMeCCAAudioHWDeviceExistsOnSystem) name-matches AppleBasebandOutput / AppleBasebandInput: without
     // both it reads the non-baseband (iPod) routing tables, which lack the ringtone categories, and the
     // speaker/receiver routes go through "Baseband Output" / "Baseband Input" CoreAudio devices.
     "armv6", 6, 0x8ff620d8, 412000000, "AppleWM8758Audio", nullptr,
     "AppleBasebandOutput:Baseband Output;AppleBasebandInput:Baseband Input", 1, "WM8758 Output Device audio0"},
    // iPod touch 1st generation (iPod1,1), 8 GB (iPhone OS 1.1 bring-up). The 2G's SoC, PMU, codec and display: 3A101a DeviceTree
    // N45AP: pmu,pcf50635, audio-control,wm8758, clcd,s5l8900x, mbx,s5l8900x, multi-touch,z2; class names and the
    // kernel config are in the 3A101a kernelcache. No baseband, so no AppleBaseband* audio devices (MeCCA then reads the
    // iPod routing tables). 580 mAh.
    {"n45ap", "N45AP", "iPod1,1", "N45AP", "N45DEV", "MA623", "B", "s5l8900x", "RELEASE_ARM_S5L8900XRB",
     320, 480, 128, 262144, "ApplePCF50635PMUPowerSource", 580, "AppleH1CLCD",
     "armv6", 6, 0x8ff620d8, 412000000, "AppleWM8758Audio", nullptr,
     nullptr, 1, "WM8758 Output Device audio0"},
    // iPhone 3G (iPhone OS 2.0 bring-up, branch ios-versions), 8 GB black. Same S5L8900 SoC as the 2G (ARM1176JZF-S,
    // ARMv6, 412 MHz), 128 MB, 320x480; adds 3G baseband and GPS. 5A347 DeviceTree: compatible N82AP, pmu,pcf50635,
    // audio-control,wm8991 (AppleWM8991Audio in the kernelcache), clcd,s5l8900x (AppleH1CLCD), baseband,n82.
    {"n82ap", "N82AP", "iPhone1,2", "N82AP", "N82DEV", "MB046", "B", "s5l8900x", "RELEASE_ARM_S5L8900X",
     320, 480, 128, 262144, "ApplePCF50635PMUPowerSource", 1150, "AppleH1CLCD",
     "armv6", 6, 0x8ff620d8, 412000000, "AppleWM8991Audio", nullptr,
     // UID from Celestial.framework/N82/RouteNameToAudioDeviceUID.plist ("Default"; WM1817 = Apple's WM8991 part).
     "AppleBasebandOutput:Baseband;AppleBasebandInput:Baseband Input", 1, "Codec"},
    // iPod touch 2nd generation (iPod2,1), 8 GB (iPhone OS 2.2.1 bring-up). S5L8720 (ARM1176JZF-S, armv6, 533 MHz), 128 MB,
    // 320x480, no baseband, no camera, no GPS. 5H11a DeviceTree: compatible N72AP, pmu,d1759, audio-control,cs42l58 +
    // lm48821 (speaker amp), clcd,s5l8720x, mbx,s5l8720x. IOKit class names follow those nodes, not yet checked
    // against the kernelcache (AppleD1759PMUPowerSource, AppleCS42L58Audio, AppleH1CLCD are guesses).
    {"n72ap", "N72AP", "iPod2,1", "N72AP", "N72DEV", "MB528", "B", "s5l8720x", "RELEASE_ARM_S5L8720X",
     320, 480, 128, 262144, "AppleD1759PMUPowerSource", 1000, "AppleH1CLCD",
     "armv6", 6, 0x8ff620d8, 533000000, "AppleCS42L58Audio", nullptr,
     nullptr, 1, "Codec"},
    // iPhone 5s (GSM), 16 GB space grey (A7 bring-up, branch ios-versions). 640x1136, 1 GB, S5L8960X (Cyclone, arm64,
    // 2 cores, 1.3 GHz). The system is arm64-only on this device (launchd, SpringBoard, daemons); 32-bit apps use the
    // armv7s cache. PMU, codec and video decoder class names are the iPhone 5 ones until read from an n51 kernelcache.
    {"n51ap", "N51AP", "iPhone6,1", "N51AP", "N51DEV", "ME305", "B", "s5l8960x", "RELEASE_ARM64_S5L8960X",
     640, 1136, 1024, 1048576, "AppleD1972PMUPowerSource", 1560, nullptr,
     "arm64", 0, 0x37a09642, 1300000000, "AppleCS42L65Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L65Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L65Audio:Reference:glob=ap2x", 2, "Codec", true, nullptr, true, false, true},
    // iPod touch 5th generation (iPod5,1), 32 GB black & slate (iOS 6.1.3 bring-up). 640x1136 retina, 512 MB, A5
    // (S5L8942X: 32 nm dual Cortex-A9, armv7, 800 MHz, 1 MB L2), 1030 mAh. From the 10B329 n78ap DeviceTree (pmu,d1881,
    // spi2/audio-codec audio-control,cs42l81 with mic4-intmic 'imic', one cs35l19 speaker amp on mca0, mca1/audio-codec-voice,
    // vxd,s5l8940x). No baseband. Audio shaped like the iPad mini's (same codec + Speaker amp).
    {"n78ap", "N78AP", "iPod5,1", "N78AP", "N78DEV", "MD723", "B", "s5l8942x", "RELEASE_ARM_S5L8942X",
     640, 1136, 512, 1048576, "AppleD1881PMUPowerSource", 1030, nullptr,
     "armv7", 9, 0x96077ef1, 800000000, "AppleCS42L81Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L81Audio:Voice:glob=ap2v", 2, "Codec",
     false, "inpt=imic", false, true},
    // iPod touch 4th generation (iPod4,1), 8 GB (iOS 6.1.6 bring-up). 640x960 retina, 256 MB, A4 (S5L8930X, Cortex-A8,
    // 800 MHz, 512 KB L2), 930 mAh. From the 10B500 n81ap DeviceTree (pmu,d1815, i2c0 audio-control,cs42l59 with
    // mic1-intmic, vxd,s5l8930x, clcd,s5l8930x) and kernelcache (AppleD1815PMUPowerSource, AppleCS42L59Audio,
    // AppleVXD375). No baseband, GPS or compass.
    {"n81ap", "N81AP", "iPod4,1", "N81AP", "N81DEV", "MC540", "B", "s5l8930x", "RELEASE_ARM_S5L8930X",
     640, 960, 256, 524288, "AppleD1815PMUPowerSource", 930, nullptr,
     "armv7", 9, 0x0f8fbc06, 800000000, "AppleCS42L59Audio", "AppleVXD375", nullptr, 1, "Codec", false,
     "inpt=imic"},
    // iPad mini (Wi-Fi, iPad2,5), 16 GB black (iOS 6.1.3 bring-up). 768x1024 at scale 1, 512 MB, A5 (S5L8942X: 32 nm
    // dual Cortex-A9, armv7, 1 GHz, 1 MB L2). From the 10B329 p105ap DeviceTree (pmu,d1946, spi2/audio-codec
    // audio-control,cs42l81 with dmic1a-intmic 'imic', two cs35l19 speaker amps, vxd,s5l8940x) and kernelcache
    // (RELEASE_ARM_S5L8942X, AppleD1946PMUPowerSource, AppleCS42L81Audio, AppleCS35L19Amp, AppleVXD390). No baseband.
    {"p105ap", "P105AP", "iPad2,5", "P105AP", "P105DEV", "MD528", "B", "s5l8942x", "RELEASE_ARM_S5L8942X",
     768, 1024, 512, 1048576, "AppleD1946PMUPowerSource", 4490, nullptr,
     // Audio as on the iPhone 5: output through the CS35L19 Speaker amp (VirtualAudio's speaker-protection routing
     // throws "error getting the speaker device" without it, and mediaserverd hangs), Voice with the
     // mca1/audio-codec-voice data source (ap2v), no Reference.
     "armv7", 9, 0x96077ef1, 1000000000, "AppleCS42L81Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L81Audio:Voice:glob=ap2v", 2, "Codec",
     false, "inpt=imic", false, true, false, 1, 163},
    // iPad (1st gen, Wi-Fi, iPad1,1), 16 GB (iOS 3.2 bring-up). 768x1024 at scale 1, 132 ppi, 256 MB, A4 (S5L8930X,
    // Cortex-A8, armv7, 1 GHz, 512 KB L2), 6613 mAh (24.8 Wh). From the 7B367 k48ap DeviceTree (compatible K48AP, pmu,d1815,
    // audio-control,cs42l61, vxd,s5l8930x, clcd,s5l8930x) and kernelcache (RELEASE_ARM_S5L8930X, AppleD1815PMUPowerSource,
    // AppleCS42L61Audio, AppleVXD375, AppleCLCD): the iPhone 4's parts. dev_model is not K48DEV: 7B367 lockdownd's
    // dealwith_activation takes the dev-board short-cut for an hw.model ending in "DEV" unless it is a K48 one.
    {"k48ap", "K48AP", "iPad1,1", "K48AP", "N90DEV", "MB292", "B", "s5l8930x", "RELEASE_ARM_S5L8930X",
     768, 1024, 256, 524288, "AppleD1815PMUPowerSource", 6613, nullptr,
     "armv7", 9, 0x0f8fbc06, 1000000000, "AppleCS42L61Audio", "AppleVXD375", nullptr, 1, "Codec",
     false, "inpt=imic", false, false, false, 1, 132},
    // iPhone 6 (iPhone7,2, GSM/CDMA), 16 GB space grey (iOS 8.0 bring-up, 12A365 from iPhone7,2_8.0_12A365_Restore.ipsw).
    // 750x1334 at scale 2 (326 ppi), 1 GB, A8 (T7000 "Typhoon", arm64, 2 cores, 1.4 GHz, 1 MB L2), 1810 mAh. DT
    // compatible N61AP, pmu,d2186, audio-control,cs42l67 + audio-control,cs35l19 (speaker amp), arm-io,t7000, mesa
    // (Touch ID, as the 5s), ave,t7000. Class names follow those nodes (AppleD2186PMUPowerSource, AppleCS42L67Audio
    // are guesses by naming pattern, not read from the kernelcache); AppleVXD390 is the n51 PLACEHOLDER (A8 decode is
    // not VXD; the DT has no vxd node). Speaker/Voice/Reference audio_extra is the n51 PLACEHOLDER with the CS42L67 codec.
    // hw.cpufamily CPUFAMILY_ARM_TYPHOON 0x2c91a47e. dev_model N61DEV for the mobactivationd shim, as n51.
    {"n61ap", "N61AP", "iPhone7,2", "N61AP", "N61DEV", "MG472", "B", "t7000", "RELEASE_ARM64_T7000",
     750, 1334, 1024, 1048576, "AppleD2186PMUPowerSource", 1810, nullptr,
     "arm64", 0, 0x2c91a47e, 1400000000, "AppleCS42L67Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L67Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L67Audio:Reference:glob=ap2x", 2, "Codec", true, nullptr, true, false, true},
    // iPhone 6s (iPhone8,1, N71AP = Samsung A9 s8000; the TSMC variant N71mAP is s8003), 16 GB space grey (iOS 9.3.5
    // bring-up, 13G36 from iPhone8,1_9.3.5_13G36_Restore.ipsw). 750x1334 at scale 2, 2 GB, A9 (S8000 "Twister", arm64,
    // 2 cores, 1.85 GHz, 3 MB L2), 1715 mAh. From the DT: compatible N71AP, pmu,d2255, audio-control,cs42l71 + cs35l19,
    // arm-io,s8000. AppleCS42L71Audio is confirmed by the 13G36 shared cache ("codecctl AppleCS42L71Audio dump"). GUESSES (not read
    // from the kernelcache; none for 13G36 here): AppleD2255PMUPowerSource (the AppleD<pmu,dNNNN>PMUPowerSource pattern), model number
    // MKQJ2, dev_model N71DEV, L2 size. AppleD5500 is the class the 13G36 decoder plugins (H264H8, MP4VH8) match. Speaker/Voice/
    // Reference audio_extra is the n51 PLACEHOLDER with the CS42L71 codec. hw.cpufamily CPUFAMILY_ARM_TWISTER 0x92fb37c8.
    // cpu_subtype 0 as n61 (the 64-bit rows never read it).
    {"n71ap", "N71AP", "iPhone8,1", "N71AP", "N71DEV", "MKQJ2", "B", "s8000", "RELEASE_ARM64_S8000",
     750, 1334, 2048, 3145728, "AppleD2255PMUPowerSource", 1715, nullptr,
     "arm64", 0, 0x92fb37c8, 1850000000, "AppleCS42L71Audio", "AppleD5500",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L71Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L71Audio:Reference:glob=ap2x", 2, "Codec", true, nullptr, true, false, true},
};

// iOS 6.1.3 status bar % per CurrentCapacity (UIKit _UIDeviceBatteryDisplayLevel). Unplugged it is
// curved (about capacity / 0.95, 95+ shows 100); charging it is ceil(float(c / 100.f) * 100.f), so
// 15, 27, 30, 54, 60 show one more. Measured on the ios6.1.3 guest with the script `battery` command.
static const uint8_t kIos6BatteryUnplugged[101] = {
    1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 16, 17, 18, 19,
    20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 38, 39, 40, 41,
    42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62,
    63, 64, 65, 66, 67, 68, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83,
    84, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 100, 100, 100, 100,
    100,
};
static const uint8_t kIos6BatteryCharging[101] = {
    1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 16, 17, 18, 19,
    20, 21, 22, 23, 24, 25, 26, 28, 28, 29, 31, 31, 32, 33, 34, 35, 36, 37, 38, 39,
    40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 55, 55, 56, 57, 58, 59,
    61, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
    80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99,
    100,
};

// ---- OS builds (first = default) ---------------------------------------------------------------
static const Os kOses[] = {
    // iOS 6.1.3 (xnu-2107): libsystem split (libsystem_kernel), psynch pthreads, kernelrpc Mach traps
    // (they fall back to MIG), launchd with XPC. The only supported profile, and the default.
    {"ios6.1.3", "10B329", "6.1.3", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 6.1.4 (10B350), iPhone 5 only (Apple shipped it for iPhone5,1/5,2 alone). Same kernel family and userland
    // as 6.1.3: its table and flags.
    {"ios6.1.4", "10B350", "6.1.4", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 6.1.6 (10B500), iPhone 3GS and iPod touch 4G (their last update). Same kernel family and userland as 6.1.3: its
    // table and flags.
    {"ios6.1.6", "10B500", "6.1.6", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 7.1.2 (xnu-2423), bring-up, incomplete (branch ios-versions). Starts from the iOS 6 table and flags;
    // deltas get added as the boot finds them.
    {"ios7.1.2", "11D257", "7.1.2", "14.0.0", 199506, "xnu-2423.10.71~1", &kern::ios7_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 7.0.1 (xnu-2423.1), iPhone 5s only (no public 7.0 restore image for it: the 5s shipped with 7.0).
    // Same kernel generation as 7.1.2: same table and flags.
    {"ios7.0.1", "11A470a", "7.0.1", "14.0.0", 199506, "xnu-2423.1.74~2", &kern::ios7_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 8.0 (xnu-2783), iPhone 5s only, bring-up. The iOS 7 flags; table ios8_table (xnu-2782 deltas).
    {"ios8.0", "12A365", "8.0", "14.0.0", 199506, "xnu-2783.1.72~8", &kern::ios8_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 9.3.5 (13G36, xnu-3248.61, Darwin 15.6.0), bring-up on the iPhone 5 (32-bit A6: armv7s userland, A32 path)
    // and the iPhone 6s (arm64). One row serves both: the 0x1fe00000 dyld/usrstack is only the 32-bit tasks' (armv7s
    // dyld __TEXT); an arm64 dyld is __TEXT 0x120000000 and the arm64 cache is picked per device in kernel.cpp.
    // The iOS 7/8 flags; table ios9_table (xnu-3248 deltas on ios8_table).
    {"ios9.3.5", "13G36", "9.3.5", "15.6.0", 199506, "xnu-3248.61.1~1", &kern::ios9_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x1fe00000},   // 13G36 dyld __TEXT at 0x1fe00000; the armv7s cache spans 0x20000000-0x3aa8c000
    // iOS 10.3.3 (14G60, Darwin 16.6.0), bring-up on the iPhone 5 (armv7s). Kernel string is a GUESS (kernelcache is
    // lzss-compressed, not read yet). Rootfs is not encrypted. dyld is a slidable image (vmaddr 0); the armv7s cache spans
    // 0x1a000000-0x3cab0000, so dyld goes just below it (same 2 MB gap as 13G36). Table: ios9_table until deltas are known.
    {"ios10.3.3", "14G60", "10.3.3", "16.6.0", 199506, "xnu-3789.60.24~21", &kern::ios10_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x19e00000},
    // iOS 4.2.1 (xnu-1504), the first bring-up target; back in bring-up on branch ios-versions (untested).
    {"ios4.2.1", "8C148", "4.2.1", "10.4.0", 199506, "xnu-1504.58.28~3", &kern::ios4_table,
     2, 1, 1, true, true, 108037ull * 8192, false, false, 0x40000000, false, false, true},
    // iOS 4.0 (build 8A293, xnu-1504, Darwin 10.3.1), bring-up (iPhone 4). Same kernel family as 4.2.1: its table and
    // flags; rootfs volume size from the image (root_disk_bytes 0). Kernel strings are a guess until read from the kernelcache.
    {"ios4.0", "8A293", "4.0", "10.3.1", 199506, "xnu-1504.50.73~2", &kern::ios4_table,
     2, 1, 1, true, true, 0, false, false, 0x40000000, false, false, true, nullptr, nullptr, 0x2fe00000,
     false, false, false, false, false, false, false,
     true},   // new_thread_first (mediaserverd: FigRecorderServerStart race)
    // iOS 4.3.5 (build 8L1, xnu-1735.47, Darwin 11.0.0 like iOS 5), bring-up on branch ios-versions (iPhone 4, iPhone 3GS).
    // Starts from the 4.2.1 row; kern::ios43_table is the iOS 4 table with 428..437 renumbered as in xnu-1878 (from the
    // 8L1 kernelcache syscallnames[]). Rootfs volume size comes from the mounted image (root_disk_bytes 0). Halfway to
    // iOS 5 in userland: io_connect_method in the iOS 6 field order (32-bit), the 216-byte swap block with the iOS 4
    // IOSurface info block, the iOS 5 IOHIDEvent layout (hid/event.cpp), and chosen/display-scale (registry.cpp).
    {"ios4.3.5", "8L1", "4.3.5", "11.0.0", 199506, "xnu-1735.47~1", &kern::ios43_table,
     // 0/0/1: 8L1 libSystem picks the MP lock code (ldrex/strex, dmb) by commpage caps; only OSMemoryBarrier's UP stub.
     0, 0, 1, true, true, 0, false, false, 0x40000000, false, false, true, nullptr, nullptr, 0x2fe00000,
     false,   // port_context32
     false,   // iokit_no_var_output
     false,   // mfb_swap_notify_trace
     false,   // mig64 (mach_vm_* and the commpage stay 32-bit: with it launchd's first fork hangs)
     false,   // surface_info_v5
     true,    // iokit_inband_first (else GetDisplaySize reads 0 scalars out: IOSurface creates of width 0)
     true},   // mfb_swap_v6 (216-byte swap block; the IOSurface info block stays the iOS 4 one)
    // iOS 4.3.3 (build 8J2, xnu-1735.46, Darwin 11.0.0), bring-up (iPhone 4). Same kernel family as 4.3.5: its table
    // and flags. Kernel version string is a guess until read from the 8J2 kernelcache.
    {"ios4.3.3", "8J2", "4.3.3", "11.0.0", 199506, "xnu-1735.46~10", &kern::ios43_table,
     0, 0, 1, true, true, 0, false, false, 0x40000000, false, false, true, nullptr, nullptr, 0x2fe00000,
     false,   // port_context32
     false,   // iokit_no_var_output
     false,   // mfb_swap_notify_trace
     false,   // mig64
     false,   // surface_info_v5
     true,    // iokit_inband_first
     true},   // mfb_swap_v6
    // iOS 5.0 (build 9A334, xnu-1878.4.43, Darwin 11.0.0), bring-up on branch ios-versions (iPhone 4S; the same build
    // runs on the iPhone 4). The 9A334 kernelcache syscallnames[] number everything like xnu-2107 (psynch, kevent64,
    // fileport/pid_* at 430..436, shared_region_map_and_slide_np 438), so kern::ios5_table is the iOS 6 table minus the
    // 2107-only calls. ARM commpage still at 0x40000000 (A5 kexts read cpufamily at 0x40000080).
    {"ios5.0", "9A334", "5.0", "11.0.0", 199506, "xnu-1878.4.43~2", &kern::ios5_table,
     0, 0, 0, true, true, 0, false, false, 0x40000000, true, false, true, nullptr, nullptr, 0x2fe00000,
     true,    // port_context32 (libxpc: "Could not get context from Mach port" with a 64-bit reply)
     true,    // iokit_no_var_output
     true,    // mfb_swap_notify_trace
     true,    // mig64 (9A334 mach_vm_allocate reply is 44 bytes; io_connect_method output counts read as 0 otherwise)
     true},   // surface_info_v5
    // iOS 5.1.1 (build 9B206, xnu-1878.11.10), bring-up: starts from the 5.0 row (same kernel family and syscall table); commpage moved to 0xffff1000 (dyld reads it).
    {"ios5.1.1", "9B206", "5.1.1", "11.0.0", 199506, "xnu-1878.11.10~1", &kern::ios5_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, false, true, nullptr, nullptr, 0x2fe00000,
     true,    // port_context32 (libxpc: "Could not get context from Mach port" with a 64-bit reply)
     true,    // iokit_no_var_output
     true,    // mfb_swap_notify_trace
     true,    // mig64 (9A334 mach_vm_allocate reply is 44 bytes; io_connect_method output counts read as 0 otherwise)
     true},   // surface_info_v5
    // iOS 3.1.3 (xnu-1357), bring-up on branch ios-versions (iPhone 3GS). Same syscall numbers as the iOS 4 table for everything it calls so far;
    // threads come from Mach thread_create_running, not bsdthread_create; no libdispatch.
    {"ios3.1.3", "7E18", "3.1.3", "10.0.0d3", 199506, "xnu-1357.5.30~6", &kern::ios3_table,
     2, 1, 1, true, false, 0, true, true, 0x40000000, false, false,
     true},   // audio_v6: mediaserverd's IOAudio2Device ("Codec"); without it a movie with sound never starts its clock
    // iPhone OS 3.0 (build 7A341), bring-up on the 3GS, 3G and 2G; all three boot to Home with --gl on. Starts from
    // the 3.1.3 row (same xnu-1357 family, ios3_table plus the 2.x 295 for split-seg dylibs: ios30_table; libSystem patch sites 2/1/1 on armv6 and armv7). No dyld shared
    // cache yet (it came with 3.1). Differences from 3.1.3: drags need the 2.x translation event (hid/event.cpp), and
    // on the 2G/3G the display is published as AppleM2CLCD so QuartzCore skips its MBX-only window server
    // (kern/iokit/registry.cpp, kern/bsd_file.cpp access). Kernel strings are a guess until read from the kernelcache.
    {"ios3.0", "7A341", "3.0", "10.0.0d3", 199506, "xnu-1357.2.89~4", &kern::ios30_table,
     2, 1, 1, true, false, 0, true, true, 0x40000000, false, false, true},
    // iOS 3.2 (build 7B367, "Wildcat"), iPad only, bring-up on the iPad 1 (k48ap). Its kernel is already xnu-1504
    // (Darwin 10.3.1, as iOS 4.0): the 7B367 kernelcache syscallnames[] match the iOS 4 numbering (__semwait_signal 334 /
    // 423, fsgetpath 427, bsdthread_*, workq), so ios4_table. Userland is iOS 3 (no AppleKeyStore): the 3.x flags, but
    // touch_points off: 3.2 SpringBoard takes normalized digitizer x/y as iOS 4 does (in points slide to unlock never moves).
    // Boots to Home with --gl on; unlock, Settings, Wi-Fi, Notes, Safari open (2026-12-15).
    {"ios3.2", "7B367", "3.2", "10.3.1", 199506, "xnu-1504.2.27~18", &kern::ios4_table,
     2, 1, 1, true, false, 0, false, true, 0x40000000, false, false, true},
    // iPhone OS 1.0 (build 1A543a, Darwin 9.0.0d1), bring-up on branch ios-versions (iPhone 2G). Boots to Home
    // (no GL needed), stock apps run. Starts from the iOS 3 flags and the iOS 4 syscall numbering (kern/syscalls_ios4.cpp ios1_table). No dyld shared cache (it came with
    // 3.1); armv6 binaries. The xnu string is a guess until a kernel from the IPSW is read.
    {"ios1.0", "1A543a", "1.0", "9.0.0d1", 199506, "xnu-933.0.0.203~4", &kern::ios1_table,
     0, 0, 0, true, false, 0, true, true, 0x40000000, false, false, true},
    // iPhone OS 1.1 (build 3A101a, iPod touch 1G only). The 1.0 row: the libSystem syscall and Mach trap stubs (221) are
    // the same as 1A543a's. Kernel strings from the 3A101a kernelcache.
    {"ios1.1", "3A101a", "1.1", "9.0.0d1", 199506, "xnu-933.0.0.203~6", &kern::ios1_table,
     0, 0, 0, true, false, 0, true, true, 0x40000000, false, false, true},
    // iPhone OS 2.0 (build 5A347), bring-up on branch ios-versions (iPhone 3G). Starts from the 1.0 row: armv6, no dyld
    // shared cache (it came with 3.0). Kernel string from the 5A347 kernelcache ("Darwin Kernel Version 9.3.1").
    {"ios2.0", "5A347", "2.0", "9.3.1", 199506, "xnu-1228.6.76~45", &kern::ios2_table,
     2, 1, 0, true, false, 0, true, true, 0x40000000, false, false, true},   // 2/1/0: libSystem SWP sites (patch_swp)
    // iPhone OS 2.2.1 (build 5H11), bring-up on branch ios-versions (iPhone 3G). Same kernel family as 2.0 (xnu-1228,
    // ios2_table) and the 2.0 row's flags; kernel strings are a guess until read from the 5H11 kernelcache.
    {"ios2.2.1", "5H11", "2.2.1", "9.4.1", 199506, "xnu-1228.7.37~4", &kern::ios2_table,
     2, 1, 0, true, false, 0, true, true, 0x40000000, false, false, true},
};

static Profile g_cur;
// Panel size override (PURPLISH_SCREEN at boot, set_screen() while running): a copy of the device with another screen.
static Device g_screen_dev;
static std::atomic<bool> g_adaptive_ui{false};   // the host UI's Adaptive Screen is on
static bool parse_panel(const char* s, unsigned& w, unsigned& h) {
    return s && sscanf(s, "%ux%u", &w, &h) == 2 && w >= 640 && h >= w && w <= 2048 && h <= 4096 && !(w & 1) && !(h & 1);
}
// Hidden iOS 6 custom panel (see select()): PURPLISH_SCREEN=<w>x<h> pixels always, or PURPLISH_SCREEN_ADAPTIVE=<w>x<h>
// only while the host UI's Adaptive Screen is on (purplish_set_adaptive; the toggle switches it live).
// Returns 0 off, 1 custom panel now (w, h), 2 capable but stock now (w, h = the adaptive size).
extern "C" int purplish_screen_mode(unsigned* w, unsigned* h) {
    unsigned aw = 0, ah = 0;
    const char* ae = getenv("PURPLISH_SCREEN_ADAPTIVE");
    if (ae && *ae && parse_panel(ae, aw, ah)) {
        *w = aw; *h = ah;
        return g_adaptive_ui.load() ? 1 : 2;
    }
    if (const char* e = getenv("PURPLISH_SCREEN"); e && *e) {
        if (parse_panel(e, *w, *h)) return 1;
        fprintf(stderr, "ios-user: PURPLISH_SCREEN=%s ignored (want <w>x<h> pixels, even, 640+ wide, portrait)\n", e);
    }
    return 0;
}
extern "C" bool purplish_adaptive_exchange(bool on) { return g_adaptive_ui.exchange(on); }
static uint32_t g_stock_w = 0, g_stock_h = 0;
bool set_screen(unsigned w, unsigned h) {
    if (!g_cur.dev || !g_cur.os || g_cur.os->version[0] != '6' || g_cur.os->version[1] != '.') return false;   // iOS 6 only
    if (w < 640 || h < w || w > 2048 || h > 4096 || (w & 1) || (h & 1)) return false;
    if (g_cur.dev != &g_screen_dev) g_screen_dev = *g_cur.dev;
    g_screen_dev.screen_w = w;
    g_screen_dev.screen_h = h;
    g_cur.dev = &g_screen_dev;
    return true;
}
void stock_screen(unsigned& w, unsigned& h) { w = g_stock_w; h = g_stock_h; }

std::string Profile::name() const {
    return std::string(os ? os->id : "?") + ":" + (dev ? dev->id : "?");
}

const Profile& current() {
    if (!g_cur.os) {   // nothing selected (unit tests): iOS 6.1.3 on the iPhone 4
        g_cur.os = &kOses[0];
        g_cur.dev = &kDevices[0];
        g_cur.root_disk_bytes = g_cur.os->root_disk_bytes;
    }
    return g_cur;
}

static std::string read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// <key>K</key> <string>V</string> in an XML plist.
static std::string plist_string(const std::string& xml, const std::string& key) {
    size_t k = xml.find("<key>" + key + "</key>");
    if (k == std::string::npos) return "";
    size_t s = xml.find("<string>", k);
    size_t e = xml.find("</string>", s);
    if (s == std::string::npos || e == std::string::npos) return "";
    return xml.substr(s + 8, e - s - 8);
}

// Root node property of a flat DeviceTree: {nprops, nchildren, {name[32], len, data}...}.
static std::string dt_root_prop(const std::string& buf, const char* want) {
    size_t pos = 0;
    auto u32 = [&]() -> uint32_t { uint32_t v = 0; if (pos + 4 <= buf.size()) memcpy(&v, buf.data() + pos, 4); pos += 4; return v; };
    uint32_t np = u32();
    u32();
    for (uint32_t i = 0; i < np && pos + 36 <= buf.size(); i++) {
        std::string name(buf.data() + pos, strnlen(buf.data() + pos, 32));
        pos += 32;
        uint32_t len = u32() & 0x7fffffff;
        if (pos + len > buf.size()) break;
        if (name == want) return std::string(buf.data() + pos, strnlen(buf.data() + pos, len));
        pos += (len + 3) & ~3u;
    }
    return "";
}

static const Os* find_os(const std::string& s) {
    for (auto& o : kOses)
        if (s == o.id || s == o.build || s == o.version) return &o;
    // iPod touch builds carry a letter suffix on the iPhone build (5H11a = iPod2,1 2.2.1; iPhone 3G is 5H11).
    for (auto& o : kOses)
        if (s.size() == strlen(o.build) + 1 && s.compare(0, strlen(o.build), o.build) == 0 && s.back() >= 'a' && s.back() <= 'z' &&
            !strcmp(o.build, "5H11")) return &o;
    return nullptr;
}
static const Device* find_dev(const std::string& s) {
    for (auto& d : kDevices)
        if (strcasecmp(s.c_str(), d.id) == 0 || strcasecmp(s.c_str(), d.compatible) == 0 || s == d.hw_machine) return &d;
    return nullptr;
}

bool select(const std::string& spec, const std::string& root, const std::string& devicetree) {
    std::string os_s = spec, dev_s;
    if (size_t c = spec.find(':'); c != std::string::npos) { os_s = spec.substr(0, c); dev_s = spec.substr(c + 1); }
    const Os* o = nullptr;
    const Device* d = nullptr;
    if (!os_s.empty() && !(o = find_os(os_s))) { fprintf(stderr, "ios-user: unknown OS profile \"%s\"\n", os_s.c_str()); list(stderr); return false; }
    if (!dev_s.empty() && !(d = find_dev(dev_s))) { fprintf(stderr, "ios-user: unknown device profile \"%s\"\n", dev_s.c_str()); list(stderr); return false; }
    std::string build, compat;
    if (!o) {
        std::string xml = read_file(root + "/System/Library/CoreServices/SystemVersion.plist");
        build = plist_string(xml, "ProductBuildVersion");
        o = find_os(build);
        if (!o) {
            o = &kOses[0];
            fprintf(stderr, "ios-user: rootfs build \"%s\" (%s) has no OS profile; using %s\n", build.c_str(),
                    plist_string(xml, "ProductVersion").c_str(), o->id);
        }
    }
    if (!d) {
        if (!devicetree.empty()) compat = dt_root_prop(read_file(devicetree), "compatible");
        d = find_dev(compat);
        if (!d) {
            // No DeviceTree (or an unknown board): the device the OS row was first brought up on.
            const Device* d3gs = find_dev("n88ap");   // iOS 3 was brought up on the 3GS
            const Device* d2g = find_dev("m68ap");   // iPhone OS 1.0 was brought up on the iPhone 2G
            const Device* d3g = find_dev("n82ap");   // iPhone OS 2.0 was brought up on the iPhone 3G
            d = (!strcmp(o->build, "7E18") || !strcmp(o->build, "7A341")) && d3gs ? d3gs : !strcmp(o->build, "1A543a") && d2g ? d2g
                : !strcmp(o->build, "3A101a") ? find_dev("n45ap")   // iPhone OS 1.1: iPod touch 1G only
                : (!strcmp(o->build, "5A347") || !strcmp(o->build, "5H11")) && d3g ? d3g
                : !strcmp(build.c_str(), "5H11a") ? find_dev("n72ap")   // iPod touch 2G (iPod2,1) 2.2.1
                : !strcmp(o->build, "10B350") ? find_dev("n41ap")   // iOS 6.1.4 shipped for the iPhone 5 only
                : !strcmp(o->build, "13G36") ? find_dev("n41ap")    // iOS 9.3.5: brought up on the iPhone 5
                : !strcmp(o->build, "14G60") ? find_dev("n41ap")    // iOS 10.3.3: brought up on the iPhone 5
                : !strcmp(o->build, "7B367") ? find_dev("k48ap")    // iOS 3.2: iPad only
                : !strcmp(o->build, "10B500") && d3gs ? d3gs        // iOS 6.1.6: iPhone 3GS (iPod touch 4G comes from its DeviceTree)
                : &kDevices[0];
            if (!compat.empty()) fprintf(stderr, "ios-user: DeviceTree \"%s\" has no device profile; using %s\n", compat.c_str(), d->id);
        }
    }
    if ((o->version[0] == '1' && o->version[1] == '.') || o->version[0] == '2' || o->version[0] == '3' || o->version[0] == '4' || o->version[0] == '5')
        fprintf(stderr, "ios-user: WARNING: profile %s is in bring-up and untested; iOS 6.1.3 is the supported target.\n", o->id);
    // PURPLISH_SCREEN=<w>x<h> (test switch): panel pixels (portrait) instead of the device's, e.g. 750x1334 for a
    // 375x667-point screen. Scale stays 2 (even, 640+ wide): everything that sizes the screen (display, HID, IOMFB
    // GetDisplaySize, DT display-scale) reads screen_w/h, so SpringBoard draws the whole panel. Apps still letterbox
    // to 480/568 points until the guest full-screen dylib (apprt/ios/guest/fullscreen.c) tells UIKit the new size.
    g_stock_w = d->screen_w;   // set_screen() can go back to the panel the device really has
    g_stock_h = d->screen_h;
    if (unsigned w = 0, h = 0; o->version[0] == '6' && o->version[1] == '.' && purplish_screen_mode(&w, &h) == 1) {   // iOS 6 only
        g_screen_dev = *d;
        g_screen_dev.screen_w = w;
        g_screen_dev.screen_h = h;
        d = &g_screen_dev;
        fprintf(stderr, "ios-user: custom panel: %ux%u pixels (%ux%u points)\n", w, h, w / 2, h / 2);
    }
    g_cur.os = o;
    g_cur.dev = d;
    g_cur.root_disk_bytes = o->root_disk_bytes;
    if (!g_cur.root_disk_bytes) {
#ifdef __APPLE__
        struct statfs sf;
        if (statfs(root.c_str(), &sf) == 0) g_cur.root_disk_bytes = (uint64_t)sf.f_blocks * sf.f_bsize;
#else
        struct statvfs sf;
        if (statvfs(root.c_str(), &sf) == 0) g_cur.root_disk_bytes = (uint64_t)sf.f_blocks * sf.f_frsize;
#endif
        if (!g_cur.root_disk_bytes) g_cur.root_disk_bytes = 512ull << 20;
    }
    fprintf(stderr, "ios-user: profile %s (iOS %s %s, %s %s, %ux%u)\n", g_cur.name().c_str(), o->version, o->build, d->hw_machine,
            d->compatible, d->screen_w, d->screen_h);
    return true;
}

uint32_t ncpu() {
    static const uint32_t over = [] {
        const char* v = getenv("PURPLISH_NCPU");
        int n = v ? atoi(v) : 0;
        return n >= 1 && n <= 8 ? (uint32_t)n : 0u;
    }();
    return over ? over : dev().ncpu;
}

uint32_t physmem_mb() {
    static const uint32_t over = [] {
        const char* v = getenv("PURPLISH_PHYSMEM_MB");
        int n = v ? atoi(v) : 0;
        return n >= 128 && n <= 4096 ? (uint32_t)n : 0u;
    }();
    return over ? over : dev().physmem_mb;
}

void list(FILE* f) {
    fprintf(f, "OS profiles:");
    for (auto& o : kOses) fprintf(f, " %s (%s)", o.id, o.build);
    fprintf(f, "\ndevice profiles:");
    for (auto& d : kDevices) fprintf(f, " %s (%s)", d.id, d.hw_machine);
    fprintf(f, "\n");
}

}  // namespace profile
