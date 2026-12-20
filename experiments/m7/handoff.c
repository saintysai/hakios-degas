// QEMU only. Input is a fixed M6 data set. No physical addresses or DT-installed services.
#ifndef M7_QEMU
#error Diskless ARM64 lab only
#endif
#include "m5helpers.inc"
#include "string.h"
#include "cases.inc"
#include "child.inc"
extern unsigned m7_validate(const void *,size_t);
#define COUNT(x) (sizeof(x)/sizeof((x)[0]))
_Static_assert(COUNT(cases)==37,"M6 fixture set");
enum change { UNCHANGED, INVALID_FB, VALID_INITRD, SHRINK, GROW, SOURCE_AND_COPY,
              PRIVATE_ONLY, TAG_CHANGE, CELL_WIDTH, LATE_SOURCE, CLEAN };
struct parcel {
    UINT64 first;
    _Alignas(16) UINT8 bytes[4096];
    UINT64 last;
};
static struct parcel source,private_copy;
static unsigned calls,initial_denials,changed_denials,valid_changes;
static int guards(void){
    return source.first==0x77773333 && private_copy.first==0x99995555 &&
           source.last==0x11119999 && private_copy.last==0x88884444;
}
static void reset_bytes(void){
    memset(source.bytes,0,sizeof source.bytes);
    memset(private_copy.bytes,0,sizeof private_copy.bytes);
}
static int changed(UINTN n,const struct sample *original){
    // Compare length before any read. The third reference is a read-only fixture.
    return n!=original->size || n>sizeof source.bytes ||
           memcmp(source.bytes,original->data,n) ||
           memcmp(private_copy.bytes,original->data,n);
}
static unsigned check_and_send(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,const struct sample *s,unsigned mode){
    if(!s || !s->data || !s->size || s->size>sizeof source.bytes)return 99;
    UINTN n=s->size;
    memcpy(source.bytes,s->data,n);
    memcpy(private_copy.bytes,source.bytes,n);
    unsigned initial=m7_validate(private_copy.bytes,n);
    if(initial){
        if(mode!=UNCHANGED)return 99;
        initial_denials++;
        return initial;
    }
    // Perturb only our own synthetic data, after the first check.
    switch(mode){
        case UNCHANGED:case LATE_SOURCE:case CLEAN:break;
        case INVALID_FB:memcpy(source.bytes,cases[12].data,n);break;
        case VALID_INITRD:memcpy(source.bytes,cases[4].data,n);break;
        case SHRINK:--n;break;
        case GROW:n=sizeof source.bytes+1;break;
        case SOURCE_AND_COPY:
            memcpy(source.bytes,cases[4].data,n);
            memcpy(private_copy.bytes,cases[4].data,n);
            break;
        case PRIVATE_ONLY:memcpy(private_copy.bytes,cases[4].data,n);break;
        case TAG_CHANGE:{
            UINTN i=0;
            while(i+5<=n && memcmp(source.bytes+i,"test",5))i++;
            if(i+5>n)return 99;
            source.bytes[i]='b';break;
        }
        case CELL_WIDTH:
            n=cases[2].size;memcpy(source.bytes,cases[2].data,n);break;
        default:return 99;
    }
    if(changed(n,s)){
        // Record whether a second syntax/field check alone would miss the change.
        int valid=!m7_validate(source.bytes,n) && !m7_validate(private_copy.bytes,s->size);
        changed_denials++;
        if(valid)valid_changes++;
        return valid?5:4;
    }
    if(m7_validate(private_copy.bytes,s->size) || !guards())return 99;
    // After the comparison, the receiver only consumes the private copy.
    if(mode==LATE_SOURCE){
        memcpy(source.bytes,cases[4].data,n);
        if(!memcmp(source.bytes,private_copy.bytes,n) || m7_validate(source.bytes,n))return 99;
        NOTE("M7_SOURCE_DETACHED\r\n");
    }
    EFI_STATUS rc=EFI_ABORTED;
    calls++;
    if(!invoke(h,t,receiver,sizeof receiver,RECEIVER_CRC,private_copy.bytes,(UINT32)s->size,0,&rc)
       || rc!=EFI_SUCCESS || memcmp(private_copy.bytes,s->data,s->size))return 99;
    return 0;
}
static int exercise(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,UINTN index,UINTN sample,unsigned change){
    source.first=0x77773333;source.last=0x11119999;
    private_copy.first=0x99995555;private_copy.last=0x88884444;
    unsigned prior=calls;
    NOTE("M7_CASE");number(t,index);NOTE("\r\n");
    unsigned outcome=check_and_send(h,t,cases+sample,change);
    int ok=outcome<6 && calls==prior+(outcome==0) && guards();
    reset_bytes();
    if(!ok || !guards() || !empty_media(t->BootServices))return 0;
    for(UINTN i=0;i<sizeof source.bytes;i++)
        if(source.bytes[i] || private_copy.bytes[i])return 0;
    NOTE("M7_RESULT");number(t,outcome);number(t,calls);NOTE("\r\n");
    return 1;
}
static int summary(EFI_BOOT_SERVICES *bs){
    if(bs->LocateProtocol(&GopId,NULL,(VOID **)&screen) || !screen || !screen->Mode ||
       !screen->Mode->Info || !screen->Blt)return 0;
    UINTN w=screen->Mode->Info->HorizontalResolution,h=screen->Mode->Info->VerticalResolution;
    if(w<640 || h<440 || w>8192 || h>8192)return 0;
    scale=1;ox=0;oy=0;rect(0,0,w,h,BG);
    scale=w/640<h/440?w/640:h/440;
    ox=(w-640*scale)/2;oy=(h-440*scale)/2;
    rect(12,14,7,23,TEAL);rect(24,8,7,23,TEAL);rect(36,14,7,23,TEAL);
    line(58,16,2,WHITE,"HAKIOS / DEGAS");line(390,16,2,MUTED,"M7 / QEMU ARM64");
    rect(12,56,616,1,RULE);
    line(12,84,4,WHITE,"DTB HANDOFF PASSED");
    line(12,138,2,TEAL,"47 / 47 SYNTHETIC TESTS");
    const char *labels[]={"INVALID INPUTS","CHANGES BEFORE DISPATCH","PRIVATE COPY","EFI RECEIVER"};
    const char *results[]={"31 BLOCKED","8 BLOCKED","ISOLATED","8 RETURNS"};
    for(UINTN i=0;i<4;i++){
        UINTN y=181+44*i;
        rect(12,y,616,38,i%2?BG:TILE);
        rect(25,y+15,7,7,TEAL);line(49,y+12,2,WHITE,labels[i]);
        line(468,y+12,2,TEAL,results[i]);
    }
    rect(12,374,616,1,RULE);
    line(12,398,2,MUTED,"DISKLESS EFI TEST  /  NO OS STARTED");
    return !bad;
}
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->ConOut || !t->BootServices)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    if(!empty_media(bs) || !inventory(bs,&before) ||
       cases[1].size!=cases[4].size || cases[1].size!=cases[12].size ||
       cases[2].size>sizeof source.bytes)goto fail;
    NOTE("M7_BEGIN\r\n");
    for(UINTN i=0;i<COUNT(cases);i++)
        if(!exercise(h,t,i,i,UNCHANGED))goto fail;
    if(calls!=6 || initial_denials!=31)goto fail;
    NOTE("M7_BASELINE\r\n");
    for(unsigned i=1;i<=CLEAN;i++)
        if(!exercise(h,t,36+i,i==TAG_CHANGE?5:1,i))goto fail;
    if(changed_denials!=8 || valid_changes!=5 || calls!=8 || !empty_media(bs))goto fail;
    NOTE("M7_COMPLETE\r\n");
    if(!summary(bs))goto fail;
    bs->Stall(7000000);
    return EFI_SUCCESS;
fail:
    NOTE("M7_FAIL\r\n");
    return EFI_ABORTED;
}
