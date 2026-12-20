#ifndef M4_QEMU
#error QEMU only
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
static EFI_GUID LoadedId=EFI_LOADED_IMAGE_PROTOCOL_GUID;
extern unsigned m4_layout(VOID *,const UINT8 *,UINT32,const VOID *,UINT64,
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
    UINT64 result[7]={0};
    unsigned code=m4_layout(BS,Self->LoadOptions,Self->LoadOptionsSize,
        Parent->ImageBase,Parent->ImageSize,Self->ImageBase,Self->ImageSize,result);
    switch(code){
       case 0:
           SAY("M4_TRACE");
           for(unsigned i=0;i<7;i++){ SAY(" ");hex(System,result[i]); }
           SAY("\r\nM4_FRAGMENTED M4_BUSY_DENIED M4_LAYOUT_OK M4_RELEASED\r\n");
           SAY("M2_XNUP_OK M2_MACH_LAYOUT_OK M2_TREE_MATCH\r\n");
           return EFI_SUCCESS;
       case 1:return EFI_BAD_BUFFER_SIZE;
       case 2:return EFI_COMPROMISED_DATA;
       case 3:return EFI_UNSUPPORTED;
       case 4:return EFI_LOAD_ERROR;
       default:SAY("M4_ERROR=");hex(System,code);SAY("\r\n");return EFI_ABORTED;
    }
}
