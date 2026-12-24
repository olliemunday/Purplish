// The core as a library (libpurplish.so): the three functions it exports.
//
// Same arguments as the ios-user program, argv[0] included. Call it once per process, on a thread of its own with at
// least an 8 MB stack. It returns only when it could not start; a guest shutdown ends the process.
// Set every environment variable before loading the library: the core reads some in static constructors.
//
// No host path is built in. Besides the arguments:
//   PURPLISH_GUEST_DIR  the prebuilt guest helpers (tools/prebuild-guest.sh, its guest/ folder), for --install
//   PURPLISH_TZ         IANA time zone of the host, e.g. Europe/London
//   PURPLISH_ZONEINFO   a folder of TZif files, or Android's one-file tzdata
//   PURPLISH_DNS        DNS servers, comma separated
//   PURPLISH_CA_PATH    the folder of root certificates for the core's own HTTPS requests, one PEM file each:
//                       /apex/com.android.conscrypt/cacerts where it exists, else /system/etc/security/cacerts
//   PURPLISH_RAM_LIMIT_MB  host memory the whole process may use; the guest's memory management keeps clear of it
// Output goes to stdout and stderr, which an app has to redirect itself.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

__attribute__((visibility("default"))) int purplish_core_main(int argc, char** argv);
// The host's network changed. `dns`: its DNS servers now, comma separated; NULL (or nothing usable in it) keeps the
// ones known. Any thread, also while purplish_core_main runs or before it (instead of setenv, which is not safe then).
__attribute__((visibility("default"))) void purplish_core_network_changed(const char* dns);

// The package tool (libpurplish.so only): `argv` as the `purplish` program takes it, argv[0] included. Returns its exit
// status. Not in the process of the core, and once per process. "boot" needs another program: not for an app.
__attribute__((visibility("default"))) int purplish_tool_main(int argc, char** argv);

#ifdef __cplusplus
}
#endif
