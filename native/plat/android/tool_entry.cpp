// The package tool (apprt/linux/purplish.cpp: build, list, status, erase) inside libpurplish.so: an app cannot start
// programs, so it calls purplish_tool_main in a process of its own.
#define main purplish_tool_run
#include "../../../apprt/linux/purplish.cpp"
#undef main

#include "kern/guest_files.h"
#include "plat/android/entry.h"

// "--state DIR ... --out FILE files <device> <words of kern/guest_files.h>": the files of an iOS that does not run. Not in
// the purplish program, which has no guest file code.
static int files(int argc, char** argv, int at) {
    purplish::Host h;
    std::string out;
    for (int i = 1; i + 1 < at; i++) {
        if (!strcmp(argv[i], "--state")) h.state_dir = argv[i + 1];
        if (!strcmp(argv[i], "--out")) out = argv[i + 1];
    }
    purplish::Device d;
    if (h.state_dir.empty() || out.empty() || at + 1 >= argc || !purplish::find_device(argv[at + 1], &d)) return 2;
    const purplish::Layout l = purplish::layout(h, d);
    purplish::DeviceLock lock(h, d);   // iOS does not start, and nothing is erased, meanwhile
    const bool idle = lock.held() && access(l.erase_flag.c_str(), F_OK) != 0;
    return purplish_files(l.rootfs.c_str(), l.overlay.c_str(), argc - at - 2, argv + at + 2, out.c_str(), !idle);
}

extern "C" int purplish_tool_main(int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "files")) return files(argc, argv, i);
    return purplish_tool_run(argc, argv);
}
