// Host test only. Never map a DT address or dereference a numerical property.
#if !defined(M6_HOST) || defined(__aarch64__)
#error Requires the x86-64 Boxd host test
#endif
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <assert.h>

extern int fdt_check_full(const void *,size_t);
extern int fdt_path_offset(const void *,const char *);
extern int fdt_first_subnode(const void *,int);
extern int fdt_next_subnode(const void *,int);
extern const char *fdt_get_name(const void *,int,int *);
extern int fdt_first_property_offset(const void *,int);
extern int fdt_next_property_offset(const void *,int);
extern const void *fdt_getprop_by_offset(const void *,int,const char **,int *);
extern const void *fdt_getprop(const void *,int,const char *,int *);

typedef int32_t INT32;
typedef uint8_t UINT8;
typedef uint64_t UINT64;
typedef char CHAR8;
typedef int BOOLEAN;
#define TRUE 1
#define FALSE 0
#define VOID void
#define STATIC static
#define CONST const
#define FdtGetProp fdt_getprop
#include "mu_fields.inc"
#include "cases.inc"

enum result { OK, STRUCTURE, AMBIGUOUS, PROPERTIES };
static int unique_node(const void *p){
    int n=fdt_first_subnode(p,0),chosen=-1,count=0;
    for(;n>=0;n=fdt_next_subnode(p,n)){
        int len=0;
        const char *s=fdt_get_name(p,n,&len);
        if(!s || len<=0 || ++count>64)return -1;
        if(!strncmp(s,"chosen@",7))return -1;
        if(!strcmp(s,"chosen")){
            if(chosen>=0)return -1;
            chosen=n;
        }
    }
    if(n!=-1 || chosen<0 || fdt_path_offset(p,"/chosen")!=chosen)return -1;
    const char *seen[32];
    int i=fdt_first_property_offset(p,chosen);
    count=0;
    for(;i>=0;i=fdt_next_property_offset(p,i)){
        const char *key=NULL;
        int len=0;
        if(!fdt_getprop_by_offset(p,i,&key,&len) || !key || !*key || len<0 || count>=32)return -1;
        for(int j=0;j<count;j++)if(!strcmp(key,seen[j]))return -1;
        seen[count++]=key;
    }
    return i==-1?chosen:-1;
}

static enum result inspect(const unsigned char *src,size_t bytes){
    if(bytes<40 || bytes>ANDROID_FDT_LIMIT || bytes>4096)return STRUCTURE;
    uint32_t total=((uint32_t)src[4]<<24)|((uint32_t)src[5]<<16)|((uint32_t)src[6]<<8)|src[7];
    if(total!=bytes || fdt_check_full(src,bytes)!=0)return STRUCTURE;
    int chosen=unique_node(src);
    if(chosen<0)return AMBIGUOUS;
    return check_fields(src,chosen)?OK:PROPERTIES;
}

int main(void){
    for(size_t i=0;i<sizeof cases/sizeof cases[0];i++){
        const struct sample *s=cases+i;
        _Alignas(8) unsigned char copy[4096];
        assert(s->size<=sizeof copy);
        memcpy(copy,s->data,s->size);
        enum result r=inspect(copy,s->size);
        assert(!memcmp(copy,s->data,s->size));
        printf("%s %d\n",s->name,(int)r);
    }
    return 0;
}
