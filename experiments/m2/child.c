// EFI options are binary XNUP data and are valid only for this synchronous call.
#ifndef M2_QEMU_ONLY
#error Emulator harness required
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
extern unsigned inspect_xnup(const UINT8 *,UINT32);
static EFI_GUID LoadedId=EFI_LOADED_IMAGE_PROTOCOL_GUID;

EFI_STATUS EFIAPI efi_main(EFI_HANDLE Handle, EFI_SYSTEM_TABLE *System) {
    EFI_LOADED_IMAGE_PROTOCOL *Loaded=NULL;
    if(!System || !System->BootServices || !System->ConOut) return EFI_ABORTED;
    EFI_STATUS S=System->BootServices->HandleProtocol(Handle,&LoadedId,(VOID **)&Loaded);
    if(EFI_ERROR(S) || !Loaded || !Loaded->ParentHandle) return EFI_ABORTED;
    unsigned code=inspect_xnup(Loaded->LoadOptions,Loaded->LoadOptionsSize);
    switch(code) {
        case 0:
            System->ConOut->OutputString(System->ConOut,L"M2_XNUP_OK M2_MACH_LAYOUT_OK M2_TREE_MATCH\r\n");
            return EFI_SUCCESS;
        case 1: return EFI_BAD_BUFFER_SIZE;
        case 2: return EFI_COMPROMISED_DATA;
        case 3: return EFI_UNSUPPORTED;
        case 4: return EFI_LOAD_ERROR;
        default: return EFI_ABORTED;
    }
}
