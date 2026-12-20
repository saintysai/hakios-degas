// Diskless QEMU only. Execute the pinned M4 test client and an inert EFI preview.
#ifndef M5_DISKLESS
#error Emulator only
#endif
#include "m3gfx.inc"
#include <Protocol/SimpleTextIn.h>
#include "pressure.h"
#include "preview.inc"
enum { WAIT_KEY, PREVIEW, PASSED };
enum { GOLD=0xf7bd73, TILE=0x152538 };
#define NOTE(x) t->ConOut->OutputString(t->ConOut,L##x)
static void number(EFI_SYSTEM_TABLE *t,UINT64 n){
    CHAR16 buf[18];
    buf[0]=' ';buf[17]=0;
    for(UINTN i=17;i>1;){buf[--i]=L"0123456789ABCDEF"[n&15];n>>=4;}
    t->ConOut->OutputString(t->ConOut,buf);
}
static int draw(EFI_BOOT_SERVICES *bs,unsigned state,unsigned count){
    static const char *why[]={"MANUAL PREVIEW","CRC MISMATCH","SHORT PAYLOAD",
                             "INVALID ENTRY","INVALID LAYOUT","NO 128 MIB WINDOW"};
    if(count>5 || bs->LocateProtocol(&GopId,NULL,(VOID **)&screen) || !screen ||
       !screen->Mode || !screen->Mode->Info || !screen->Blt)return 0;
    UINTN w=screen->Mode->Info->HorizontalResolution,h=screen->Mode->Info->VerticalResolution;
    if(w<640 || h<440 || w>8192 || h>8192)return 0;
    scale=1;ox=0;oy=0;rect(0,0,w,h,BG);
    scale=w/640<h/440?w/640:h/440;
    ox=(w-640*scale)/2;oy=(h-440*scale)/2;
    rect(12,16,7,23,TEAL);rect(24,10,7,23,TEAL);rect(36,16,7,23,TEAL);
    line(58,18,2,WHITE,"HAKIOS / DEGAS");line(390,18,2,MUTED,"M5 / QEMU ARM64");
    rect(12,60,616,1,RULE);
    const char *title=state==PASSED?"RETRY PASSED":state==PREVIEW?"ANDROID PREVIEW":"BOOT MENU";
    const char *sub=state==PASSED?"128 MIB AVAILABLE AGAIN":
        state==PREVIEW?(count?"RETURNED TO EFI MENU":"EFI TEST APPLICATION"):"DISKLESS RECOVERY TEST";
    line(12,88,4,WHITE,title);line(12,143,2,TEAL,sub);
    rect(12,184,616,85,TILE);rect(12,184,4,85,state==PREVIEW?GOLD:TEAL);
    if(state==WAIT_KEY){
        line(35,202,2,WHITE,"A  ANDROID PREVIEW");
        line(35,236,2,TEAL,"H  HAKIOS RAM TEST");
    }else{
        line(35,202,2,MUTED,state==PASSED?"HAKIOS RAM TEST":"LAST EVENT");
        line(35,235,2,state==PASSED?TEAL:GOLD,state==PASSED?"LAYOUT VERIFIED AND RELEASED":why[count]);
    }
    char score[]="0 / 5";
    score[0]=(char)('0'+count);
    line(12,300,2,MUTED,"RECOVERIES");line(540,300,2,WHITE,score);
    for(UINTN i=0;i<5;i++)rect(12+125*i,331,116,5,i<count?TEAL:RULE);
    rect(12,370,616,1,RULE);
    line(12,397,2,MUTED,state==PREVIEW?"B  BACK TO MENU  /  NO OS STARTED":"SIMULATION ONLY  /  NO OS STARTED");
    return !bad;
}
// Copy the checked-in fixture to a temporary pool, exactly as in M2.
// The CRC case changes only the copy. The original stays immutable for retry.
static int invoke(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,const UINT8 *image,UINTN bytes,
                  UINT32 crc,VOID *opts,UINT32 size,int damage,EFI_STATUS *rc){
    EFI_BOOT_SERVICES *bs=t->BootServices;
    VOID *buf=NULL;
    if(!inventory(bs,&before) || !bytes || bs->AllocatePool(EfiBootServicesData,bytes,&buf) || !buf)
        return 0;
    memcpy(buf,image,bytes);
    if(damage)((UINT8 *)buf)[bytes-1]^=1;
    *rc=HakiOsRam(bs,h,buf,bytes,crc,opts,size);
    if(bs->FreePool(buf))return 0;
    UINT32 check=0;
    return !bs->CalculateCrc32((VOID *)image,bytes,&check) && check==crc && restored(bs);
}
static int preview(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,unsigned count){
    UINT8 opts[8]={'M','5','U','I',(UINT8)count,(UINT8)(count^0xff),0,0};
    EFI_STATUS rc=EFI_ABORTED;
    if(!invoke(h,t,preview_image,sizeof preview_image,PREVIEW_CRC,opts,sizeof opts,0,&rc) ||
       rc!=EFI_SUCCESS)return 0;
    NOTE("M5_PREVIEW_RETURN\r\n");
    return 1;
}
static int attempt(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,unsigned idx){
    if(idx>5)return 0;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    EFI_STATUS expected[]={EFI_CRC_ERROR,EFI_BAD_BUFFER_SIZE,EFI_COMPROMISED_DATA,
                           EFI_LOAD_ERROR,EFI_ABORTED,EFI_SUCCESS};
    VOID *opts[]={good,good,bad_entry,bad_layout,good,good};
    UINT32 n[]={sizeof good,sizeof good-1,sizeof bad_entry,sizeof bad_layout,sizeof good,sizeof good};
    EFI_STATUS rc=EFI_NOT_READY;
    NOTE("M5_TRY");number(t,idx+1);NOTE("\r\n");
    int ok=1;
    if(idx==4)ok=pack_windows(bs);
    if(ok)ok=invoke(h,t,probe,sizeof probe,PROBE_CRC,opts[idx],n[idx],idx==0,&rc);
    if(idx==4){
        if(!snapshot(bs) || largest_start())ok=0;
        for(UINTN i=0;i<live;i++)if(!contains(&guest,held[i],EfiLoaderData))ok=0;
        if(!release_all(bs) || !acquired)ok=0;
        NOTE("M5_PAGES");number(t,acquired);number(t,released);NOTE("\r\n");
    }
    NOTE("M5_STATUS");number(t,rc);NOTE("\r\n");
    if(!ok || live || rc!=expected[idx] || !snapshot(bs) || !largest_start())return 0;
    NOTE("M5_CLEAN\r\n");
    return 1;
}
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->ConIn || !t->ConOut || !t->BootServices)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    unsigned state=WAIT_KEY,count=0;
    if(!empty_media(bs) || !snapshot(bs) || !largest_start())goto fail;
    NOTE("M5_READY\r\n");
    if(!draw(bs,state,count))goto fail;
    for(unsigned i=0;i<6500;i++){
        EFI_INPUT_KEY k={0};
        bs->Stall(10000);
        EFI_STATUS s=t->ConIn->ReadKeyStroke(t->ConIn,&k);
        if(s==EFI_NOT_READY)continue;
        if(s)goto fail;
        if(k.UnicodeChar=='b' && state==PREVIEW){
            state=WAIT_KEY;
            NOTE("M5_BACK\r\n");
        }else if(k.UnicodeChar=='a' && state==WAIT_KEY && count==0){
            if(!preview(h,t,0))goto fail;
            state=PREVIEW;
            NOTE("M5_MANUAL\r\n");
        }else if(k.UnicodeChar=='h' && state==WAIT_KEY){
            if(!attempt(h,t,count))goto fail;
            if(count==5){
                NOTE("M5_PASS\r\n");
                if(!draw(bs,PASSED,count))goto fail;
                bs->Stall(8000000);
                return EFI_SUCCESS;
            }
            count++;
            if(!preview(h,t,count))goto fail;
            state=PREVIEW;
            NOTE("M5_RECOVERED\r\n");
        }else{
            NOTE("M5_DENIED\r\n");
            continue;
        }
        if(!draw(bs,state,count))goto fail;
    }
fail:
    NOTE("M5_FAILED\r\n");
    return EFI_ABORTED;
}
