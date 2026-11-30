@ Minimal crt1 for iOS 4 (LC_UNIXTHREAD): dyld jumps here with sp -> argc.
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
