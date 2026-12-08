@ dyld_stub_binder: the lazy-binding helper ld references; never reached (fixup.py makes every lazy pointer non-lazy,
@ bound at load) and defined here so it is no import (iPhone OS 2's libSystem has none).
.text
.arm
.globl dyld_stub_binder
dyld_stub_binder:
  bx lr
