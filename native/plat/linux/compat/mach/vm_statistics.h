// Stand-in: VM allocation flags. The tags mean nothing to mmap off Apple.
#pragma once
#define VM_FLAGS_FIXED 0x0000
#define VM_FLAGS_ANYWHERE 0x0001
#define VM_FLAGS_PURGABLE 0x0002
#define VM_FLAGS_OVERWRITE 0x4000
#define VM_MAKE_TAG(tag) ((tag) << 24)
