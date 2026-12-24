// The package tool (apprt/linux/purplish.cpp: build, list, status, erase) inside libpurplish.so: an app cannot start
// programs, so it calls purplish_tool_main in a process of its own.
#define main purplish_tool_run
#include "../../../apprt/linux/purplish.cpp"
#undef main

#include "plat/android/entry.h"

extern "C" int purplish_tool_main(int argc, char** argv) { return purplish_tool_run(argc, argv); }
