// Diskless ARM64 simulation. Only the EFI fixture can run. No OS is started.
#ifndef M4_QEMU
#error QEMU only
#endif
#include "m3gfx.inc"
#include <Protocol/SimpleTextIn.h>

enum { DIM=0x15263a, GOLD=0xf6c183 };
static int draw(EFI_BOOT_SERVICES *bs,unsigned state){
    if(bs->LocateProtocol(&GopId,NULL,(VOID **)&screen) || !screen || !screen->Mode ||
       !screen->Mode->Info || !screen->Blt) return 0;
    UINTN w=screen->Mode->Info->HorizontalResolution,h=screen->Mode->Info->VerticalResolution;
    if(w<640 || h<430 || w>8192 || h>8192) return 0;
    scale=1;ox=0;oy=0;
    rect(0,0,w,h,BG);
    scale=w/640<h/430?w/640:h/430;
    ox=(w-640*scale)/2; oy=(h-430*scale)/2;
    rect(12,16,7,23,TEAL);rect(24,10,7,23,TEAL);rect(36,16,7,23,TEAL);
    line(58,18,2,WHITE,"HAKIOS / DEGAS");
    line(416,18,2,MUTED,"M4  /  ARM64");
    rect(12,60,616,1,RULE);
    if(state==2){
        line(12,89,4,WHITE,"RAM LAYOUT PASSED");
        line(12,143,2,TEAL,"UEFI / MEMORY RELEASED");
        const char *labels[]={"FRAGMENTED MEMORY","DUPLICATE CLAIM","PAYLOAD AND TREE","BOOT ARGUMENTS"};
        const char *notes[]={"MOVED","DENIED","STAGED","READY"};
        for(unsigned i=0;i<4;i++){
            UINTN y=203+38*i;
            rect(13,y+3,8,8,TEAL);line(40,y,2,WHITE,labels[i]);line(510,y,2,MUTED,notes[i]);
        }
    }else{
        line(12,89,4,WHITE,"BOOT MENU");
        line(12,141,2,MUTED,"QEMU SIMULATION / NO STORAGE");
        for(unsigned i=0;i<2;i++){
            UINTN y=186+i*89;
            UINT32 accent=i?TEAL:(state?GOLD:MUTED);
            rect(12,y,616,74,DIM);rect(12,y,4,74,accent);
            rect(30,y+18,38,38,BG);line(42,y+27,3,accent,i?"H":"A");
            line(93,y+17,3,WHITE,i?"HAKIOS 27":"ANDROID");
            line(93,y+49,2,accent,i?"TEST RAM LAYOUT ONLY":(state?"NO OS LOADED / BACK WITH B":"PREVIEW ONLY"));
        }
    }
    rect(12,377,616,1,RULE);
    line(12,402,2,MUTED,"QEMU ONLY / XNU NOT STARTED");
    return !bad;
}
#define NOTE(x) t->ConOut->OutputString(t->ConOut,L##x)
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->ConIn || !t->ConOut || !t->BootServices) return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    unsigned state=0;
    NOTE("M4_MENU_READY\r\n");
    if(!draw(bs,state)) return EFI_UNSUPPORTED;
    for(unsigned tick=0;tick<3000;tick++){
        bs->Stall(10000);
        EFI_INPUT_KEY key={0};
        EFI_STATUS rc=t->ConIn->ReadKeyStroke(t->ConIn,&key);
        if(rc==EFI_NOT_READY) continue;
        if(rc) return EFI_ABORTED;
        if(key.UnicodeChar=='a' && !state){
            state=1;
            NOTE("M4_ANDROID_BLOCKED\r\n");
        }else if(key.UnicodeChar=='b' && state==1){
            state=0;
            NOTE("M4_BACK\r\n");
        }else if(key.UnicodeChar=='h' && !state){
            NOTE("M4_LAB_ONLY\r\n");
            rc=parser_cases(h,t);
            if(rc!=EFI_SUCCESS){NOTE("M4_FAIL\r\n");return rc;}
            NOTE("M4_COMPLETE\r\n");
            if(!draw(bs,2)) return EFI_UNSUPPORTED;
            bs->Stall(6000000);
            return EFI_SUCCESS;
        }else{
            NOTE("M4_KEY_DENIED\r\n");
        }
        if(!draw(bs,state)) return EFI_UNSUPPORTED;
    }
    NOTE("M4_TIMEOUT\r\n");
    return EFI_ABORTED;
}
