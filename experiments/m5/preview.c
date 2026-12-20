// A separately loaded EFI test application. No kernel, driver, disk or reset.
#ifndef M5_DISKLESS
#error Emulator only
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/BlockIo.h>
static EFI_GUID image_id=EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID disk_id=EFI_BLOCK_IO_PROTOCOL_GUID;
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->BootServices || !t->ConOut)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *img=NULL;
    UINTN n=0;
    if(bs->LocateHandle(ByProtocol,&disk_id,NULL,&n,NULL)!=EFI_NOT_FOUND || n ||
       bs->HandleProtocol(h,&image_id,(VOID **)&img) || !img || !img->ParentHandle ||
       !img->LoadOptions || img->LoadOptionsSize!=8) return EFI_UNSUPPORTED;
    const UINT8 *p=img->LoadOptions;
    if(p[0]!='M'||p[1]!='5'||p[2]!='U'||p[3]!='I'||p[4]>5||
       p[5]!=(UINT8)(p[4]^0xff)||p[6]||p[7])return EFI_INVALID_PARAMETER;
    CHAR16 msg[]=L"M5_PREVIEW_0\r\n";
    msg[11]=(CHAR16)('0'+p[4]);
    return t->ConOut->OutputString(t->ConOut,msg);
}
