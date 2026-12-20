// Ordinary host process. All pointer targets are local objects or heap allocations.
// The pinned Mu header is compiled as-is against this model, never guest firmware.
#ifdef __aarch64__
#error x86 host test only
#endif
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define STATIC static
#define VOID void
#define EFIAPI
#define EFI_PAGE_SIZE 4096
#define MAX_UINT64 UINT64_MAX
#define MAX_UINTN SIZE_MAX
#define EFI_MEMORY_RUNTIME (1ULL<<63)
#define EFI_MEMORY_WB 8
#define ZeroMem(p,n) memset(p,0,n)
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define EFI_ERROR(rc) ((rc)!=0)
#define DEBUG(x) ((void)0)
enum { EFI_SUCCESS,EFI_COMPROMISED_DATA,EFI_BUFFER_TOO_SMALL,EFI_ALREADY_STARTED,
       EFI_OUT_OF_RESOURCES,EFI_UNSUPPORTED,EFI_DEVICE_ERROR };
enum { EfiReservedMemoryType=0,EfiLoaderData=2,PixelBltOnly=3,ByProtocol=2 };
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t UINTN;
typedef int EFI_STATUS;
typedef void *EFI_HANDLE;
typedef int EFI_GRAPHICS_PIXEL_FORMAT;
typedef struct {UINT32 Type,Pad;UINT64 PhysicalStart,VirtualStart,NumberOfPages,Attribute;} EFI_MEMORY_DESCRIPTOR;
typedef struct {EFI_MEMORY_DESCRIPTOR d;UINT64 tail;} Extended;
typedef struct {EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;
typedef struct {UINT64 FrameBufferBase;EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;} Mode;
typedef struct {Mode *Mode;} EFI_GRAPHICS_OUTPUT_PROTOCOL;
typedef EFI_STATUS (*EFI_GET_MEMORY_MAP)(UINTN *,EFI_MEMORY_DESCRIPTOR *,UINTN *,UINTN *,UINT32 *);
static struct fake_services {
    struct { UINT32 CRC32,HeaderSize; } Hdr;
    EFI_GET_MEMORY_MAP GetMemoryMap;
    EFI_STATUS (*CalculateCrc32)(void *,UINTN,UINT32 *);
    EFI_STATUS (*LocateHandleBuffer)(int,void *,void *,UINTN *,EFI_HANDLE **);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE,void *,void **);
} local,*gBS=&local;
static int gEfiGraphicsOutputProtocolGuid;
static int pools,deny_pool;
static void *AllocatePool(UINTN n){
    if(deny_pool)return NULL;
    void *p=malloc(n);assert(p);++pools;return p;
}
static void FreePool(void *p){assert(p && pools>0);--pools;free(p);}
#include "AndroidMemoryView.h"
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info[9];
static Mode mode[9];
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop[9];
static Extended original[3],saved[3];
static UINTN outputs,broken;
static int deny_crc,deny_list,deny_map;
static struct fake_services frozen;
static EFI_STATUS crc(void *data,UINTN n,UINT32 *out){
    if(deny_crc){deny_crc=0;return EFI_DEVICE_ERROR;}
    const UINT8 *p=data;
    UINT32 c=~0U;
    for(UINTN i=0;i<n;i++){
        c^=p[i];
        for(int j=0;j<8;j++)c=(c>>1)^((0U-(c&1))&0xedb88320U);
    }
    *out=~c;return 0;
}
static EFI_STATUS get(UINTN *n,EFI_MEMORY_DESCRIPTOR *p,UINTN *key,UINTN *stride,UINT32 *ver){
    *key=5;*stride=sizeof(Extended);*ver=1;
    if(!p || *n<sizeof original){*n=sizeof original;return EFI_BUFFER_TOO_SMALL;}
    if(deny_map)return EFI_DEVICE_ERROR;
    memcpy(p,original,sizeof original);*n=sizeof original;return EFI_SUCCESS;
}
static EFI_STATUS locate(int by,void *guid,void *search,UINTN *n,EFI_HANDLE **h){
    assert(by==ByProtocol && guid==&gEfiGraphicsOutputProtocolGuid && !search);
    if(deny_list)return EFI_DEVICE_ERROR;
    *h=AllocatePool(outputs*sizeof(**h));*n=outputs;
    for(UINTN i=0;i<outputs;i++)(*h)[i]=&gop[i];
    return EFI_SUCCESS;
}
static EFI_STATUS lookup(EFI_HANDLE h,void *guid,void **p){
    assert(guid==&gEfiGraphicsOutputProtocolGuid);
    if(broken<9 && h==&gop[broken])return EFI_DEVICE_ERROR;
    *p=h;return EFI_SUCCESS;
}
static void setup(void){
    assert(!pools && !mAndroidOriginalGetMemoryMap && !mAndroidViewCount);
    memset(&local,0,sizeof local);
    local.Hdr.HeaderSize=sizeof local;
    local.GetMemoryMap=get;local.CalculateCrc32=crc;
    local.LocateHandleBuffer=locate;local.HandleProtocol=lookup;
    deny_crc=deny_list=deny_pool=deny_map=0;
    assert(!crc(&local,sizeof local,&local.Hdr.CRC32));
    memcpy(&frozen,&local,sizeof local);
    outputs=3;broken=9;
    for(unsigned i=0;i<9;i++){
        info[i].PixelFormat=(int)(i%3);
        mode[i]=(Mode){ANDROID_FB_BASE,&info[i]};gop[i].Mode=&mode[i];
    }
    memset(original,0,sizeof original);
    original[0].d.PhysicalStart=ANDROID_FB_BASE-EFI_PAGE_SIZE;
    original[0].d.NumberOfPages=1;
    original[1].d.PhysicalStart=ANDROID_FB_BASE;
    original[1].d.NumberOfPages=(ANDROID_FB_EFI_END-ANDROID_FB_BASE)/EFI_PAGE_SIZE;
    original[1].tail=0x5678;
    original[2].d.PhysicalStart=ANDROID_FB_END;
    original[2].d.NumberOfPages=1;
}
static void clean(void){
    assert(!pools && !mAndroidOriginalGetMemoryMap && !mAndroidViewCount);
    assert(!memcmp(&frozen,&local,sizeof local) && !memcmp(original,saved,sizeof original));
    for(unsigned j=0;j<9;j++)assert(info[j].PixelFormat==(int)(j%3));
    for(UINTN j=0;j<ARRAY_SIZE(mAndroidViewInfo);j++)assert(!mAndroidViewInfo[j]);
}
static void scenario(unsigned id){
    setup();
    EFI_STATUS want=EFI_SUCCESS;
    switch(id){
        case 0:break;
        case 1:mode[1].Info=mode[0].Info;break;
        case 2:outputs=8;break;
        case 3:outputs=9;want=EFI_OUT_OF_RESOURCES;break;
        case 4:broken=2;want=EFI_COMPROMISED_DATA;break;
        case 5:deny_crc=1;want=EFI_DEVICE_ERROR;break;
        case 6:mode[0].FrameBufferBase++;want=EFI_UNSUPPORTED;break;
        case 7:deny_pool=1;want=EFI_OUT_OF_RESOURCES;break;
        case 8:deny_list=1;want=EFI_DEVICE_ERROR;break;
        case 9:deny_map=1;want=EFI_DEVICE_ERROR;break;
        case 10:original[1].d.Type=7;want=EFI_COMPROMISED_DATA;break;
        case 11:original[1].d.Attribute=EFI_MEMORY_RUNTIME;want=EFI_COMPROMISED_DATA;break;
        case 12:original[2].d.PhysicalStart=ANDROID_FB_EFI_END;want=EFI_COMPROMISED_DATA;break;
        case 13:original[1].d.NumberOfPages--;want=EFI_COMPROMISED_DATA;break;
        case 14:original[1].d.NumberOfPages=UINT64_MAX;want=EFI_COMPROMISED_DATA;break;
        case 15:original[1].d=original[2].d;want=EFI_COMPROMISED_DATA;break;
        case 16:original[2]=original[1];want=EFI_COMPROMISED_DATA;break;
        default:abort();
    }
    memcpy(saved,original,sizeof original);
    assert(AndroidMemoryViewStart(gop)==want);
    if(!want){
        assert(gBS->GetMemoryMap!=get && mAndroidViewCount==outputs-(id==1));
        assert(AndroidMemoryViewStart(gop)==EFI_ALREADY_STARTED);
        for(UINTN i=0;i<outputs;i++)assert(mode[i].Info->PixelFormat==PixelBltOnly);
        UINTN n=0,k=0,s=0;UINT32 v=0;Extended copy[4]={0};
        assert(gBS->GetMemoryMap(&n,NULL,&k,&s,&v)==EFI_BUFFER_TOO_SMALL);
        assert(n==sizeof copy && s==sizeof(*copy));
        assert(!gBS->GetMemoryMap(&n,(void *)copy,&k,&s,&v));
        assert(n==sizeof copy && k==5 && v==1 && copy[1].tail==0x5678 && !copy[3].tail);
        assert(!memcmp(copy,original,sizeof(*copy)) && !memcmp(copy+2,original+2,sizeof(*copy)));
        assert(copy[1].d.Type==EfiLoaderData && copy[3].d.Type==EfiLoaderData);
        assert(copy[1].d.Attribute==EFI_MEMORY_WB && copy[3].d.Attribute==EFI_MEMORY_WB);
        assert(copy[3].d.PhysicalStart==ANDROID_FB_EFI_END);
        assert(copy[3].d.PhysicalStart+copy[3].d.NumberOfPages*EFI_PAGE_SIZE==ANDROID_FB_END);
        AndroidMemoryViewStop();
    }
    clean();
    AndroidMemoryViewStop();
    clean();
    printf("VIEW %u %d\n",id,want);
}
int main(void){
    for(unsigned i=0;i<17;i++)scenario(i);
    scenario(0);
    puts("VIEW_RETRY_OK");
    return 0;
}
