// Keeps the UCRT's getpid and execv out of the way of the POSIX layer's.
#pragma once
#define getpid lx_hidden_getpid
#define execv lx_hidden_execv
#include_next <process.h>
#undef getpid
#undef execv
