// Diskless firmware exercise. Control inputs select fixed lab cases, never a phone OS.
#ifndef M6_DISKLESS
#error requires the M6 test runner
#endif
#include "m5helpers.inc"
enum { IDLE_TEST, TIMEOUT_CRC, BOTH_FAIL, USER_KEY };
enum { MENU, HOLD, RETRIED, COMPLETE };
static int paint(EFI_BOOT_SERVICES *bs,UINTN scenario,UINTN state){
    if(bs->LocateProtocol(&GopId,NULL,(VOID **)&screen) || !screen || !screen->Mode ||
       !screen->Mode->Info || !screen->Blt || scenario>3 || state>COMPLETE)return 0;
    UINTN w=screen->Mode->Info->HorizontalResolution,h=screen->Mode->Info->VerticalResolution;
    if(w<640 || h<440 || w>8192 || h>8192)return 0;
    scale=1; ox=0; oy=0; rect(0,0,w,h,BG);
    scale=w/640<h/440?w/640:h/440;
    ox=(w-640*scale)/2;oy=(h-440*scale)/2;
    const int failed=state==HOLD && (scenario==TIMEOUT_CRC || scenario==BOTH_FAIL);
    UINT32 accent=failed?GOLD:TEAL;
    rect(12,14,7,23,TEAL);rect(24,8,7,23,TEAL);rect(36,14,7,23,TEAL);
    line(58,16,2,WHITE,"HAKIOS / DEGAS");line(390,16,2,MUTED,"M6 / QEMU ARM64");
    rect(12,56,616,1,RULE);
    const char *title=state==MENU?"BOOT MENU":state==COMPLETE?"CHECKS PASSED":
        failed?"PREVIEW STOPPED":"ANDROID PREVIEW";
    const char *sub=state==MENU?"2 SECOND TIMER":state==COMPLETE?"4 / 4 CASES COMPLETED":
        failed?"WAITING FOR MANUAL INPUT":state==RETRIED?"MANUAL RETRY PASSED":"EFI TEST RETURNED";
    line(12,86,4,WHITE,title);line(12,138,2,accent,sub);
    const char *left[]={"NO INPUT","BAD IMAGE CRC","INVALID OPTIONS","MANUAL KEY"};
    const char *right[]={"PREVIEW ONCE","REJECTED","REJECTED","PREVIEW ONCE"};
    if(state==COMPLETE){
        for(UINTN i=0;i<4;i++){
            UINTN y=185+43*i;
            rect(12,y+3,8,8,TEAL);line(40,y,2,WHITE,left[i]);line(438,y,2,TEAL,right[i]);
        }
    }else{
        rect(12,184,616,92,TILE);rect(12,184,4,92,accent);
        line(35,205,2,MUTED,"TEST CASE");line(35,239,2,WHITE,left[scenario]);
        line(12,313,2,WHITE,failed?"AUTO RETRY DISABLED":"NO PERSISTENT CHANGES");
        if(failed)line(474,313,2,TEAL,"A  RETRY");
    }
    rect(12,373,616,1,RULE);
    line(12,398,2,MUTED,"DISKLESS EFI TEST  /  NO OS STARTED");
    return !bad;
}
// The first event is the deadline. Rejected input never replaces the timer.
// Every exit closes the event before calling a child, including error paths.
static int wait_choice(EFI_SYSTEM_TABLE *t,unsigned scenario,int *choice){
    EFI_BOOT_SERVICES *bs=t->BootServices;
    EFI_EVENT events[2]={NULL,t->ConIn->WaitForKey};
    if(!events[1] || bs->CreateEvent(EVT_TIMER,TPL_CALLBACK,NULL,NULL,&events[0]))return 0;
    int ok=0;
    if(!bs->SetTimer(events[0],TimerRelative,20000000ULL)){
        NOTE("M6_ARM\r\n");
        for(unsigned i=0;i<96;i++){
            UINTN n=2;
            if(bs->WaitForEvent(2,events,&n))break;
            if(!n){*choice=0;ok=1;break;}
            if(n!=1)break;
            EFI_INPUT_KEY k={0};
            EFI_STATUS s=t->ConIn->ReadKeyStroke(t->ConIn,&k);
            if(s==EFI_NOT_READY)continue;
            if(s)break;
            if(k.UnicodeChar=='a' || k.UnicodeChar=='h'){
                *choice=(int)k.UnicodeChar;ok=1;break;
            }
            NOTE("M6_IGNORED\r\n");
        }
    }
    EFI_STATUS cancel=bs->SetTimer(events[0],TimerCancel,0);
    EFI_STATUS close=bs->CloseEvent(events[0]);
    if(cancel || close || !ok)return 0;
    NOTE("M6_CLOSED\r\n");
    if(!*choice)NOTE("M6_TIMEOUT\r\n");
    else if(*choice=='h')NOTE("M6_H_KEY\r\n");
    else NOTE("M6_A_KEY\r\n");
    return !*choice?scenario<2:(*choice=='h'?scenario==BOTH_FAIL:scenario==USER_KEY);
}
// Terminal state has no timed transition to another payload. Test supervisor can
// explicitly acknowledge with n or issue one a retry when the preview failed.
static int acknowledge(EFI_SYSTEM_TABLE *t,CHAR16 action){
    for(unsigned i=0;i<1200;i++){
        EFI_INPUT_KEY k={0};
        EFI_STATUS s=t->ConIn->ReadKeyStroke(t->ConIn,&k);
        if(s==EFI_NOT_READY){t->BootServices->Stall(10000);continue;}
        if(s)return 0;
        if(k.UnicodeChar==action)return 1;
        NOTE("M6_BLOCKED\r\n");
    }
    NOTE("M6_SUPERVISOR_TIMEOUT\r\n");
    return 0;
}
static int exercise(EFI_HANDLE h,EFI_SYSTEM_TABLE *t,unsigned scenario){
    EFI_BOOT_SERVICES *bs=t->BootServices;
    int choice=-1;
    if(!paint(bs,scenario,MENU) || !wait_choice(t,scenario,&choice))return 0;
    EFI_STATUS rc=EFI_NOT_READY;
    if(choice=='h'){
        if(!invoke(h,t,probe,sizeof probe,PROBE_CRC,bad_layout,sizeof bad_layout,0,&rc)
           || rc!=EFI_LOAD_ERROR)return 0;
        NOTE("M6_LAYOUT_REJECTED\r\n");
    }
    UINT8 opts[8]={'M','5','U','I',(UINT8)scenario,(UINT8)(scenario^255),0,0};
    if(scenario==BOTH_FAIL)opts[6]=1;
    NOTE("M6_ONCE\r\n");
    if(!invoke(h,t,preview_image,sizeof preview_image,PREVIEW_CRC,opts,sizeof opts,
               scenario==TIMEOUT_CRC,&rc))return 0;
    NOTE("M6_RC");number(t,rc);NOTE("\r\n");
    EFI_STATUS expected=scenario==TIMEOUT_CRC?EFI_CRC_ERROR:
                        scenario==BOTH_FAIL?EFI_INVALID_PARAMETER:EFI_SUCCESS;
    if(rc!=expected || !snapshot(bs) || !largest_start())return 0;
    NOTE("M6_CLEAN\r\n");
    if(!paint(bs,scenario,HOLD))return 0;
    NOTE("M6_HOLD\r\n");
    if(rc!=EFI_SUCCESS){
        if(!acknowledge(t,'a'))return 0;
        NOTE("M6_EXPLICIT\r\n");
        if(!preview(h,t,scenario) || !paint(bs,scenario,RETRIED))return 0;
        NOTE("M6_RETRIED\r\n");
    }
    if(!acknowledge(t,'n'))return 0;
    NOTE("M6_NEXT\r\n");
    return 1;
}
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->BootServices || !t->ConIn || !t->ConOut)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    if(!empty_media(bs) || !inventory(bs,&before))goto fail;
    for(unsigned scenario=0;scenario<=USER_KEY;scenario++)
        if(!exercise(h,t,scenario) || !empty_media(bs))goto fail;
    if(!paint(bs,USER_KEY,COMPLETE))goto fail;
    NOTE("M6_PASS\r\n");
    bs->Stall(7000000);
    return EFI_SUCCESS;
fail:
    NOTE("M6_FAILED\r\n");
    return EFI_ABORTED;
}
