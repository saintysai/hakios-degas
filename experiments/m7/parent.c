// Add the freestanding function missing from attempt 01, only in the test parent.
#ifndef M7_QEMU
#error Diskless ARM64 lab only
#endif
#include <stddef.h>
void *memset(void *dst,int value,size_t n){
    volatile unsigned char *p=dst;
    while(n--)*p++=(unsigned char)value;
    return dst;
}
#include "handoff.c"
