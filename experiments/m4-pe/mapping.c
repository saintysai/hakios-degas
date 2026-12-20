// Measurement only. Construct blank sections in guest RAM. Never start the loaded image.
#ifndef M4_DISKLESS
#error for diskless QEMU only
#endif
#include <Uefi.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
#include "shape.inc"
static EFI_GUID loaded_id=EFI_LOADED_IMAGE_PROTOCOL_GUID;
static void number(EFI_SYSTEM_TABLE *t,UINT64 n){
    CHAR16 buf[18];
    buf[0]=' ';buf[17]=0;
    for(UINTN i=17;i>1;){buf[--i]=L"0123456789ABCDEF"[n&15];n>>=4;}
    t->ConOut->OutputString(t->ConOut,buf);
}
#define NOTE(x) t->ConOut->OutputString(t->ConOut,L##x)
#define TRY(expr,num) do{err=(num);status=(expr);if(status!=EFI_SUCCESS)goto done;}while(0)
#define NEED(expr,num) do{if(!(expr)){err=(num);status=EFI_ABORTED;goto done;}}while(0)
EFI_STATUS EFIAPI efi_main(EFI_HANDLE h,EFI_SYSTEM_TABLE *t){
    if(!t || !t->BootServices || !t->ConOut)return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs=t->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *img=NULL;
    EFI_HANDLE handle=NULL;
    EFI_PHYSICAL_ADDRESS addr=0;
    EFI_STATUS status=EFI_ABORTED;
    UINT32 err=0,in_crc=0,out_crc=0;
    UINTN count=(STAGE+4095)/4096;
    UINT64 dst=0;
    NOTE("PE_BEGIN\r\n");
    TRY(bs->AllocatePages(AllocateAnyPages,EfiBootServicesData,count,&addr),1);
    UINT8 *buf=(UINT8 *)(UINTN)addr;
    bs->SetMem(buf,RAW,0);
    bs->SetMem(buf+RAW,STAGE-RAW,0xa5);
    bs->CopyMem(buf,(VOID *)header,sizeof(header));
    buf[DATA]=0x47;buf[RAW-1]=0x3b;
    TRY(bs->CalculateCrc32(buf,STAGE,&in_crc),2);
    struct {MEMMAP_DEVICE_PATH map;EFI_DEVICE_PATH_PROTOCOL end;} path={
        {{HARDWARE_DEVICE_PATH,HW_MEMMAP_DP,{sizeof(MEMMAP_DEVICE_PATH),0}},
         EfiBootServicesData,addr,addr+RAW-1},
        {END_DEVICE_PATH_TYPE,END_ENTIRE_DEVICE_PATH_SUBTYPE,{4,0}}};
    TRY(bs->LoadImage(FALSE,h,(EFI_DEVICE_PATH_PROTOCOL *)&path,buf,RAW,&handle),3);
    TRY(bs->HandleProtocol(handle,&loaded_id,(VOID **)&img),4);
    NEED(img && img->ImageBase && img->ImageSize==FULL && img->ParentHandle==h,5);
    dst=(UINTN)img->ImageBase;
    NEED(!(dst%ALIGNMENT) && dst<=MAX_UINT64-FULL &&
         (dst>=addr+STAGE || dst+FULL<=addr),6);
    UINT8 *p=img->ImageBase;
    NEED(p[DATA]==0x47 && p[RAW-1]==0x3b,7);
    for(UINTN i=RAW;i<FULL;i++)NEED(!p[i],8);
    err=0;
done:
    if(handle && bs->UnloadImage(handle)!=EFI_SUCCESS)err=9;
    if(addr){
        if(bs->CalculateCrc32((VOID *)(UINTN)addr,STAGE,&out_crc)!=EFI_SUCCESS ||
           out_crc!=in_crc)err=10;
        if(bs->FreePages(addr,count)!=EFI_SUCCESS)err=11;
    }
    if(err){
        NOTE("PE_FAIL");number(t,err);number(t,status);NOTE("\r\n");
        return EFI_ABORTED;
    }
    NOTE("PE_RANGE");number(t,addr);number(t,dst);number(t,in_crc);number(t,out_crc);
    NOTE("\r\nPE_UNLOADED\r\n");
    bs->Stall(4000000);
    return EFI_SUCCESS;
}
