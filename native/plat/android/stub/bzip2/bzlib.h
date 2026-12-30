// Stand-in until the Android build has bzip2 (PURPLISH_BZIP2_DIR): a bzip2 dmg chunk reads as damaged.
#pragma once
#include <stdio.h>
#define BZ_OK 0
#define BZ_UNEXPECTED_EOF (-7)
static inline int BZ2_bzBuffToBuffDecompress(char* dest, unsigned* destLen, char* source, unsigned sourceLen,
                                             int small, int verbosity) {
    static int said;
    (void)dest; (void)destLen; (void)source; (void)sourceLen; (void)small; (void)verbosity;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[android] stub: built without bzip2: bzip2 dmg chunks cannot be read\n");
    return BZ_UNEXPECTED_EOF;
}
