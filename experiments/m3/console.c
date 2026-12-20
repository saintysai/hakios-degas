// The real UEFI console for this test. Use only the emulated GOP Blt service.
#ifndef M3_LAB
#error QEMU only
#endif
#define efi_main parser_cases
#include "../m2/parent.c"
#undef efi_main
#undef SAY
#include <Protocol/GraphicsOutput.h>
static EFI_GUID GopId=EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static const UINT8 chars[][7]={
{14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{15,16,16,16,16,16,15},
{30,17,17,17,17,17,30},{31,16,16,30,16,16,31},{31,16,16,30,16,16,16},
{15,16,16,23,17,17,15},{17,17,17,31,17,17,17},{31,4,4,4,4,4,31},
{7,2,2,2,2,18,12},{17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
{17,27,21,21,17,17,17},{17,25,25,21,19,19,17},{14,17,17,17,17,17,14},
{30,17,17,30,16,16,16},{14,17,17,17,21,18,13},{30,17,17,30,20,18,17},
{15,16,16,14,1,1,30},{31,4,4,4,4,4,4},{17,17,17,17,17,17,14},
{17,17,17,17,17,10,4},{17,17,17,21,21,21,10},{17,17,10,4,10,17,17},
{17,17,10,4,4,4,4},{31,1,2,4,8,16,31},
{14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},
{30,1,1,14,1,1,30},{2,6,10,18,31,2,2},{31,16,16,30,1,1,30},
{14,16,16,30,17,17,14},{31,1,2,4,8,8,8},{14,17,17,14,17,17,14},
{14,17,17,15,1,1,14},{0,0,0,31,0,0,0},{1,1,2,4,8,16,16},
{0,0,0,0,0,6,6},{0,0,0,0,0,0,0}};
enum { BG=0x0a121e, WHITE=0xeaf3ff, MUTED=0x899eb4, TEAL=0x59e7c5, RULE=0x243449 };
static EFI_GRAPHICS_OUTPUT_PROTOCOL *screen;
static UINTN ox,oy,scale;
static int bad;
static void rect(UINTN x,UINTN y,UINTN w,UINTN h,UINT32 color){
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL pixel={(UINT8)color,(UINT8)(color>>8),(UINT8)(color>>16),0};
    if(screen->Blt(screen,&pixel,EfiBltVideoFill,0,0,ox+x*scale,oy+y*scale,
                   w*scale,h*scale,0)) bad=1;
}
static void line(UINTN x,UINTN y,UINTN s,UINT32 c,const char *text){
    for(;*text;text++,x+=7*s){
        int v=*text;
        int index=v>='A' && v<='Z'?v-'A':v>='0' && v<='9'?v-'0'+26:
                  v=='-'?36:v=='/'?37:v=='.'?38:39;
        for(unsigned r=0;r<7;r++)
            for(unsigned a=0;a<5;a++)
                if((chars[index][r]>>(4-a))&1) rect(x+a*s,y+r*s,s,s,c);
    }
}
static int panel(EFI_BOOT_SERVICES *bs){
    if(bs->LocateProtocol(&GopId,NULL,(VOID **)&screen) || !screen ||
       !screen->Mode || !screen->Mode->Info || !screen->Blt) return 0;
    UINTN w=screen->Mode->Info->HorizontalResolution,h=screen->Mode->Info->VerticalResolution;
    if(w<640 || h<410 || w>8192 || h>8192) return 0;
    scale=1;
    rect(0,0,w,h,BG);
    scale=w/640<h/410?w/640:h/410;
    ox=(w-640*scale)/2;
    oy=(h-410*scale)/2;
    rect(12,16,7,23,TEAL);
    rect(24,10,7,23,TEAL);
    rect(36,16,7,23,TEAL);
    line(58,18,2,WHITE,"HAKIOS / DEGAS");
    line(434,18,2,MUTED,"QEMU ARM64");
    rect(12,60,616,1,RULE);
    line(12,89,4,WHITE,"M3  RAM PREFLIGHT");
    line(12,143,2,TEAL,"UEFI TEST PASSED");
    const char *labels[]={"INPUT VERIFIED","MEMORY ALLOCATED","BOUNDARIES INTACT","MEMORY RELEASED"};
    const char *notes[]={"XNUP","32 MIB","4 GUARDS","UEFI"};
    for(unsigned i=0;i<4;i++){
        UINTN y=201+38*i;
        rect(13,y+3,8,8,TEAL);
        line(40,y,2,WHITE,labels[i]);
        line(499,y,2,MUTED,notes[i]);
    }
    rect(12,355,616,1,RULE);
    line(12,381,2,MUTED,"SIMULATION ONLY / XNU NOT STARTED");
    return !bad;
}
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    EFI_STATUS s=parser_cases(h,t);
    if(s!=EFI_SUCCESS) return s;
    t->ConOut->OutputString(t->ConOut,L"M3_DRAW\r\n");
    if(!panel(t->BootServices)){
        t->ConOut->OutputString(t->ConOut,L"M3_NO_GOP\r\n");
        return EFI_UNSUPPORTED;
    }
    // Leave the completed screen visible for the host's QMP capture.
    t->BootServices->Stall(5000000);
    return EFI_SUCCESS;
}
