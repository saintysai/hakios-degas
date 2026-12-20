// Freestanding subset for read-only libfdt. The parent has its own M2 memcpy.
#include <stdint.h>
#include "string.h"
#ifndef M7_PARENT
void *memcpy(void *d,const void *s,size_t n){
    unsigned char *a=d;const unsigned char *b=s;
    while(n--)*a++=*b++;
    return d;
}
#endif
void *memmove(void *d,const void *s,size_t n){
    unsigned char *a=d;const unsigned char *b=s;
    if((uintptr_t)a<=(uintptr_t)b)return memcpy(d,s,n);
    while(n){--n;a[n]=b[n];}
    return d;
}
int memcmp(const void *a,const void *b,size_t n){
    const unsigned char *p=a,*q=b;
    for(size_t i=0;i<n;i++)if(p[i]!=q[i])return (int)p[i]-(int)q[i];
    return 0;
}
void *memchr(const void *p,int ch,size_t n){
    const unsigned char *b=p;
    for(size_t i=0;i<n;i++)if(b[i]==(unsigned char)ch)return (void *)(b+i);
    return NULL;
}
size_t strnlen(const char *s,size_t n){
    size_t i=0;while(i<n && s[i])i++;return i;
}
size_t strlen(const char *s){return strnlen(s,SIZE_MAX);}
int strncmp(const char *s,const char *t,size_t n){
    for(size_t i=0;i<n;i++){
        int d=(unsigned char)s[i]-(unsigned char)t[i];
        if(d || !s[i])return d;
    }
    return 0;
}
int strcmp(const char *s,const char *t){return strncmp(s,t,SIZE_MAX);}
char *strrchr(const char *s,int c){
    const char *p=NULL;
    do{if((unsigned char)*s==(unsigned char)c)p=s;}while(*s++);
    return (char *)p;
}
