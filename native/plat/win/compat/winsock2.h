// For <curl/curl.h>: the few names it wants. The core never talks to Winsock itself.
#pragma once
#include "plat/win/lx.h"
typedef uintptr_t SOCKET;
#define INVALID_SOCKET (~(SOCKET)0)
struct fd_set;
