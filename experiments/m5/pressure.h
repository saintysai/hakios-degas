// Remove only the contiguous choices needed by the existing M4 client.
// Allocate one *real* 4 KiB guest page at a time, never claim the whole machine.
#ifndef M5_DISKLESS
#error QEMU only
#endif
#include "../m3/policy.h"
#define NEED_BYTES (4*LAB_SIZE)
#define CAP 24
static _Alignas(16) UINT8 map_storage[65536];
static struct table guest;
static struct span held[CAP];
static UINTN live,acquired,released;
static int snapshot(EFI_BOOT_SERVICES *bs){
    UINTN n=sizeof map_storage,stride=0,key=0;
    UINT32 ver=0;
    return !bs->GetMemoryMap(&n,(VOID *)map_storage,&key,&stride,&ver) &&
           n<=sizeof map_storage && decode(&guest,map_storage,n,stride,ver);
}
static int empty_media(EFI_BOOT_SERVICES *bs){
    UINTN n=0;
    return bs->LocateHandle(ByProtocol,&BlockIoId,NULL,&n,NULL)==EFI_NOT_FOUND && !n;
}
static UINT64 largest_start(void){
    UINT64 candidate=0;
    for(unsigned j=0;j<guest.count;j++){
        struct view d=guest.item[j];
        if(d.kind!=EfiConventionalMemory || (d.attr&BLOCKED_ATTR) ||
           d.range.hi-d.range.lo<NEED_BYTES) continue;
        UINT64 start=(d.range.hi-NEED_BYTES)&~(LAB_SIZE-1);
        if(start>=d.range.lo && start>candidate)candidate=start;
    }
    return candidate;
}
static int release_all(EFI_BOOT_SERVICES *bs){
    int ok=1;
    while(live){
        struct span p=held[--live];
        if(bs->FreePages(p.lo,1))ok=0;
        else released++;
    }
    if(!snapshot(bs) || !largest_start() || acquired!=released)return 0;
    for(UINTN i=0;i<acquired;i++)
        if(!contains(&guest,held[i],EfiConventionalMemory))ok=0;
    return ok;
}
static int pack_windows(EFI_BOOT_SERVICES *bs){
    if(live || acquired || released)return 0;
    for(;;){
        if(!snapshot(bs))return 0;
        UINT64 start=largest_start();
        if(!start)return live>0;
        if(live>=CAP)return 0;
        EFI_PHYSICAL_ADDRESS addr=start+NEED_BYTES/2;
        struct span s={addr,addr+PAGE};
        if(!contains(&guest,s,EfiConventionalMemory) ||
           bs->AllocatePages(AllocateAddress,EfiLoaderData,1,&addr)) return 0;
        held[live++]=(struct span){addr,addr+PAGE};
        acquired++;
        if(addr!=s.lo || !snapshot(bs) || !contains(&guest,s,EfiLoaderData))return 0;
    }
}
#define MAX_IMAGES 256
struct census {
    EFI_HANDLE list[MAX_IMAGES];
    UINTN bytes;
    EFI_GET_MEMORY_MAP get_map;
    EFI_EXIT_BOOT_SERVICES exit_bs;
    UINT32 crc;
};
static struct census before,after;
static int inventory(EFI_BOOT_SERVICES *bs,struct census *s){
    s->bytes=sizeof s->list;
    s->get_map=bs->GetMemoryMap;
    s->exit_bs=bs->ExitBootServices;
    s->crc=bs->Hdr.CRC32;
    return empty_media(bs) && !bs->LocateHandle(ByProtocol,&gEfiLoadedImageProtocolGuid,
        NULL,&s->bytes,s->list) && s->bytes && s->bytes<=sizeof s->list &&
        !(s->bytes%sizeof(EFI_HANDLE));
}
static int restored(EFI_BOOT_SERVICES *bs){
    if(!inventory(bs,&after) || after.bytes!=before.bytes ||
       after.get_map!=before.get_map || after.exit_bs!=before.exit_bs ||
       after.crc!=before.crc)return 0;
    UINTN n=before.bytes/sizeof(EFI_HANDLE);
    for(UINTN i=0;i<n;i++){
        UINTN count=0;
        for(UINTN j=0;j<n;j++)if(before.list[i]==after.list[j])count++;
        if(count!=1)return 0;
    }
    return 1;
}
