#pragma once
#include "plat/win/lx.h"
#include_next <pthread.h>
#include <signal.h>
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP ((pthread_mutex_t)-3)
