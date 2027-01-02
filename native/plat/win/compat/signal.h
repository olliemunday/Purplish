#pragma once
#include "plat/win/lx.h"
#include_next <signal.h>
#undef NSIG
#define NSIG 65
#undef pthread_sigmask
#define pthread_sigmask lx_pthread_sigmask
#define pthread_kill lx_pthread_kill
