// Stand-in: CPU types (xnu osfmk/mach/machine.h).
#pragma once
typedef int cpu_type_t, cpu_subtype_t;
#define CPU_ARCH_ABI64 0x01000000
#define CPU_TYPE_ARM 12
#define CPU_TYPE_ARM64 (CPU_TYPE_ARM | CPU_ARCH_ABI64)
#define CPU_SUBTYPE_ARM_ALL 0
#define CPU_SUBTYPE_ARM_V6 6
#define CPU_SUBTYPE_ARM_V7 9
#define CPU_SUBTYPE_ARM_V7S 11
#define CPU_SUBTYPE_ARM64_ALL 0
