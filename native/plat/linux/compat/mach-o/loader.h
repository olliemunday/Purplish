// Stand-in: the Mach-O structs cpu/jit_pcache.cpp reads (loader/macho.cpp has its own).
#pragma once
#include <stdint.h>
#include <mach/machine.h>
#define MH_MAGIC 0xfeedface
#define MH_MAGIC_64 0xfeedfacf
#define LC_UUID 0x1b
struct mach_header_64 { uint32_t magic; cpu_type_t cputype; cpu_subtype_t cpusubtype; uint32_t filetype, ncmds, sizeofcmds, flags, reserved; };
struct load_command { uint32_t cmd, cmdsize; };
struct uuid_command { uint32_t cmd, cmdsize; uint8_t uuid[16]; };
