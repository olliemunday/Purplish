@ Minimal crt1 for iPhone OS 1/2 (armv6, LC_UNIXTHREAD): dyld jumps here with sp -> argc.
@ dyld_stub_binder: the stub helper's binder, never reached (armv6fix.py makes every lazy pointer bind at load); defined
@ here so it is no import (iPhone OS 2's libSystem has none).
.text
.arm
.globl start
start:
  ldr r0, [sp]
  add r1, sp, #4
  add r2, r1, r0, lsl #2
  add r2, r2, #4
  bic sp, sp, #7
  bl _main
  bl _exit
.globl dyld_stub_binder
dyld_stub_binder:
  bx lr
