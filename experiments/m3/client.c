#ifndef M3_LAB
#error QEMU only
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
static EFI_GUID LoadedId=EFI_LOADED_IMAGE_PROTOCOL_GUID;
extern unsigned m3_preflight(VOID *,const UINT8 *,UINT32,const VOID *,UINT64,
                              const VOID *,UINT64,UINT64 *);
static void hex(EFI_SYSTEM_TABLE *t,UINT64 n){
    CHAR16 buf[17];
    buf[16]=0;
    for(UINTN i=16;i;){buf[--i]=L"0123456789ABCDEF"[n&15];n>>=4;}
    t->ConOut->OutputString(t->ConOut,buf);
}
#define SAY(x) System->ConOut->OutputString(System->ConOut,L##x)
EFI_STATUS EFIAPI efi_main(EFI_HANDLE Handle,EFI_SYSTEM_TABLE *System){
    if(!System || !System->BootServices || !System->ConOut) return EFI_ABORTED;
    EFI_LOADED_IMAGE_PROTOCOL *Self=NULL,*Parent=NULL;
    EFI_BOOT_SERVICES *BS=System->BootServices;
    if(BS->HandleProtocol(Handle,&LoadedId,(VOID **)&Self) || !Self || !Self->ParentHandle ||
       BS->HandleProtocol(Self->ParentHandle,&LoadedId,(VOID **)&Parent) || !Parent) return EFI_ABORTED;
    UINT64 result[2]={0};
    unsigned code=m3_preflight(BS,Self->LoadOptions,Self->LoadOptionsSize,
        Parent->ImageBase,Parent->ImageSize,Self->ImageBase,Self->ImageSize,result);
    switch(code){
       case 0:
           SAY("M3_BASE=");hex(System,result[0]);SAY(" M3_DESCRIPTORS=");hex(System,result[1]);SAY("\r\n");
           SAY("M3_CLAIM_OK M3_DMA_DENIED M3_GUARDS_OK M3_RELEASED\r\n");
           SAY("M2_XNUP_OK M2_MACH_LAYOUT_OK M2_TREE_MATCH\r\n");
           return EFI_SUCCESS;
       case 1:return EFI_BAD_BUFFER_SIZE;
       case 2:return EFI_COMPROMISED_DATA;
       case 3:return EFI_UNSUPPORTED;
       case 4:return EFI_LOAD_ERROR;
       default:SAY("M3_ERROR=");hex(System,code);SAY("\r\n");return EFI_ABORTED;
    }
}
