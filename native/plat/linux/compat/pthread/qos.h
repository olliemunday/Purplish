// Stand-in: thread QoS is a scheduling hint with no Linux equivalent we use. Setting it succeeds
// and does nothing (plat/thread.h may add one later).
#pragma once
#include <pthread.h>
typedef enum {
    QOS_CLASS_USER_INTERACTIVE = 0x21, QOS_CLASS_USER_INITIATED = 0x19, QOS_CLASS_DEFAULT = 0x15,
    QOS_CLASS_UTILITY = 0x11, QOS_CLASS_BACKGROUND = 0x09, QOS_CLASS_UNSPECIFIED = 0x00,
} qos_class_t;
static inline int pthread_set_qos_class_self_np(qos_class_t c, int relpri) { (void)c; (void)relpri; return 0; }
static inline qos_class_t qos_class_self(void) { return QOS_CLASS_DEFAULT; }
