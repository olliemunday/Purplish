// The core as a library (libpurplish.so): the one function it exports.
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
// Output goes to stdout and stderr, which an app has to redirect itself.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

__attribute__((visibility("default"))) int purplish_core_main(int argc, char** argv);

#ifdef __cplusplus
}
#endif
