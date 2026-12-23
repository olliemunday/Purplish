// Stand-in: Mach types and constants only, no calls (there is no Mach kernel; use plat/).
// A compile error on a mach_* / vm_* / task_* function is a call site its owner must move to plat/.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <mach/machine.h>
#include <mach/vm_statistics.h>

typedef int kern_return_t;
typedef int integer_t;
typedef int boolean_t;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
typedef unsigned int natural_t;
typedef natural_t mach_port_t;
typedef natural_t mach_msg_type_number_t;
typedef uintptr_t vm_offset_t, vm_address_t;
typedef uintptr_t vm_size_t;
typedef uint64_t mach_vm_address_t, mach_vm_size_t, mach_vm_offset_t;
typedef int vm_prot_t;
typedef mach_port_t vm_map_t, task_t, thread_t;
typedef unsigned int vm_inherit_t;

#define MACH_PORT_NULL 0
#define KERN_SUCCESS 0
#define KERN_INVALID_ADDRESS 1
#define KERN_PROTECTION_FAILURE 2
#define KERN_NO_SPACE 3
#define KERN_INVALID_ARGUMENT 4
#define KERN_FAILURE 5
#define KERN_RESOURCE_SHORTAGE 6

#define VM_PROT_NONE 0
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define VM_PROT_DEFAULT 3
#define VM_PROT_ALL 7
#define VM_PROT_NO_CHANGE 8
#define VM_PROT_COPY 0x10

#define VM_INHERIT_SHARE 0
#define VM_INHERIT_COPY 1
#define VM_INHERIT_NONE 2
