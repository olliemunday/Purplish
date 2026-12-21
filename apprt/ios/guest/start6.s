@ Minimal crt1 for iPhone OS 1/2 (armv6, LC_UNIXTHREAD): dyld jumps here with sp -> argc.
@ dyld_stub_binder: the stub helper's binder, never reached (armv6fix.py makes every lazy pointer bind at load); defined
@ here so it is no import (iPhone OS 2's libSystem has none).
@ _NXArgc, _NXArgv, _environ, ___progname: iPhone OS 1.x libSystem looks these up in the program by name
@ (_NSGetEnviron); without them getenv and execv read through a null pointer.
.data
.align 2
.globl _NXArgc, _NXArgv, _environ, ___progname
_NXArgc: .long 0
_NXArgv: .long 0
_environ: .long 0
___progname: .long 0
.text
.arm
.globl start
start:
  ldr r0, [sp]
  add r1, sp, #4
  add r2, r1, r0, lsl #2
  add r2, r2, #4
  ldr r3, Lvars
  stm r3, {r0, r1, r2}
  ldr r12, [r1]
  str r12, [r3, #12]
  bic sp, sp, #7
  bl _main
  bl _exit
Lvars: .long _NXArgc
.globl dyld_stub_binder
dyld_stub_binder:
  bx lr
