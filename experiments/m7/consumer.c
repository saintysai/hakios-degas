// Separate EFI receiver, never starts Android. Re-parse the private options in the child.
#ifndef M7_QEMU
#error Diskless ARM64 lab only
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/BlockIo.h>
#include "string.h"
#include "cases.inc"
static EFI_GUID image_id=EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID disk_id=EFI_BLOCK_IO_PROTOCOL_GUID;
extern unsigned m7_validate(const void *,size_t);
static void number(EFI_SYSTEM_TABLE *t,UINT64 n){
    CHAR16 buf[18];
    buf[0]=' ';buf[17]=0;
    for(UINTN i=17;i>1;){buf[--i]=L"0123456789ABCDEF"[n&15];n>>=4;}
    t->ConOut->OutputString(t->ConOut,buf);
}
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->BootServices || !t->ConOut)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *img=NULL;
    UINTN n=0;
    if(bs->LocateHandle(ByProtocol,&disk_id,NULL,&n,NULL)!=EFI_NOT_FOUND || n ||
       bs->HandleProtocol(h,&image_id,(VOID **)&img) || !img || !img->ParentHandle ||
       m7_validate(img->LoadOptions,img->LoadOptionsSize))return EFI_COMPROMISED_DATA;
    const UINT8 *p=img->LoadOptions;
    const unsigned accepted[]={1,2,3,4,5};
    int found=0;
    for(UINTN i=0;i<sizeof accepted/sizeof accepted[0];i++){
        const struct sample *s=&cases[accepted[i]];
        if(s->size==img->LoadOptionsSize && !memcmp(s->data,p,s->size)){found=1;break;}
    }
    UINT32 crc=0;
    if(!found || bs->CalculateCrc32(img->LoadOptions,img->LoadOptionsSize,&crc))
        return EFI_COMPROMISED_DATA;
    t->ConOut->OutputString(t->ConOut,L"M7_RX");
    number(t,img->LoadOptionsSize);number(t,crc);
    return t->ConOut->OutputString(t->ConOut,L"\r\n");
}
