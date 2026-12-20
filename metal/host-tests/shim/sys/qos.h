#pragma once
#include <pthread.h>
#define QOS_CLASS_USER_INTERACTIVE 0x21
static inline int pthread_attr_set_qos_class_np(pthread_attr_t *a, unsigned c, int p) { (void)a; (void)c; (void)p; return 0; }
#define pthread_setname_np(name) ((void)(name))
#ifdef __cplusplus
extern "C" {
#endif
const char *getprogname(void);
#ifdef __cplusplus
}
#endif
