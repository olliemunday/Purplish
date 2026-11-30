/* ios-user: QEMU header stand-in. The guest-services call numbers the GL path uses, and gles.h. */
#include "gles_compat.h"
#ifndef IOS_USER_GENERAL_H
#define IOS_USER_GENERAL_H
enum { QC_GLES = 0x140, QC_GLES_PING = 0x141, QC_GLES_HELLO = 0x142 };
#define QC_GLES_PING_MAGIC 0x6a17c0deLL
#endif
#include "hw/arm/guest-services/gles.h"
