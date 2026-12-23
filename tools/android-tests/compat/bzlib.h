// Stand-in for the tests only: the NDK has no bzip2 (the Android build has to bring its own). native/ipsw/udif.cpp
// then reports a bzip2 dmg chunk as damaged; the test's dmgs and the manual step's firmware use zlib.
#pragma once
#define BZ_OK 0
static inline int BZ2_bzBuffToBuffDecompress(char*, unsigned*, char*, unsigned, int, int) { return -4; }
