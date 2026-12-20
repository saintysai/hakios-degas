#ifndef M7_QEMU
#error Diskless ARM64 lab only
#endif
#ifndef M7_STRING_H
#define M7_STRING_H
#include <stddef.h>
void *memcpy(void *,const void *,size_t);
void *memmove(void *,const void *,size_t);
void *memchr(const void *,int,size_t);
int memcmp(const void *,const void *,size_t);
size_t strlen(const char *);
size_t strnlen(const char *,size_t);
int strcmp(const char *,const char *);
int strncmp(const char *,const char *,size_t);
char *strrchr(const char *,int);
#endif
