// No memory access at DT-supplied addresses. Only the M6 synthetic format is accepted.
#ifndef M7_QEMU
#error Diskless ARM64 lab only
#endif
#include <libfdt.h>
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

static int chosen_node(const void *p){
    int chosen=-1,i,total=0;
    fdt_for_each_subnode(i,p,0){
        int len=0;
        const char *name=fdt_get_name(p,i,&len);
        if(!name || len<=0 || ++total>64 || !strncmp(name,"chosen@",7))return -1;
        if(!strcmp(name,"chosen")){
            if(chosen>=0)return -1;
            chosen=i;
        }
    }
    if(i!=-FDT_ERR_NOTFOUND || chosen<0 || fdt_path_offset(p,"/chosen")!=chosen)return -1;
    const char *keys[32];
    unsigned count=0;
    fdt_for_each_property_offset(i,p,chosen){
        int len=0;
        const char *key=NULL;
        if(!fdt_getprop_by_offset(p,i,&key,&len) || len<0 || !key || !*key || count==32)return -1;
        for(unsigned j=0;j<count;j++)if(!strcmp(key,keys[j]))return -1;
        keys[count++]=key;
    }
    return i==-FDT_ERR_NOTFOUND?chosen:-1;
}

unsigned m7_validate(const void *p,size_t n){
    if(!p || ((uintptr_t)p&7) || n<40 || n>4096 || n>ANDROID_FDT_LIMIT)return 1;
    if(fdt_totalsize(p)!=n || fdt_version(p)!=17 || fdt_check_full(p,n)!=0)return 1;
    int chosen=chosen_node(p);
    if(chosen<0)return 2;
    return check_fields(p,chosen)?0:3;
}
