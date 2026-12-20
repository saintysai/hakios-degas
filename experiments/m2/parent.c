// QEMU lab with compiled-in non-device fixtures only.
#include "HakiOsRam.h"
#include <Protocol/SimpleTextOut.h>
#include <Protocol/BlockIo.h>
#include "fixtures.inc"

EFI_GUID gEfiLoadedImageProtocolGuid=EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID BlockIoId=EFI_BLOCK_IO_PROTOCOL_GUID;
void *memcpy(void *dst,const void *src,__SIZE_TYPE__ n) {
    UINT8 *p=dst; const UINT8 *q=src;
    for(;n;n--) *p++=*q++;
    return dst;
}
#define SAY(x) System->ConOut->OutputString(System->ConOut,L##x)
#define CHECK_CASE(data,len,crc,status,marker) do { \
    S=HakiOsRam(BS,Handle,Image,sizeof(probe),crc,data,len); \
    if(S!=(status)){SAY("M2_FAIL_CASE\r\n");goto End;} \
    SAY(marker); \
} while(0)

EFI_STATUS EFIAPI efi_main(EFI_HANDLE Handle,EFI_SYSTEM_TABLE *System) {
    if(!System || !System->BootServices || !System->ConOut) return EFI_ABORTED;
    EFI_BOOT_SERVICES *BS=System->BootServices;
    UINTN n=0;
    // Supplemental check only. The host enforces the no-block-device condition.
    if(BS->LocateHandle(ByProtocol,&BlockIoId,NULL,&n,NULL)!=EFI_NOT_FOUND || n!=0) {
        SAY("M2_FAIL_MEDIA\r\n");return EFI_ABORTED;
    }
    VOID *Image=NULL;
    EFI_STATUS S=BS->AllocatePool(EfiBootServicesData,sizeof(probe),&Image);
    if(EFI_ERROR(S) || !Image) return EFI_OUT_OF_RESOURCES;
    memcpy(Image,probe,sizeof(probe));
    SAY("M2_MU_READY\r\n");
    CHECK_CASE(good,sizeof(good),PROBE_CRC^1u,EFI_CRC_ERROR,"M2_DENY_CRC\r\n");
    CHECK_CASE(good,sizeof(good)-1,PROBE_CRC,EFI_BAD_BUFFER_SIZE,"M2_DENY_SHORT\r\n");
    CHECK_CASE(bad_entry,sizeof(bad_entry),PROBE_CRC,EFI_COMPROMISED_DATA,"M2_DENY_ENTRY\r\n");
    CHECK_CASE(extra,sizeof(extra),PROBE_CRC,EFI_UNSUPPORTED,"M2_DENY_EXTRA\r\n");
    CHECK_CASE(bad_layout,sizeof(bad_layout),PROBE_CRC,EFI_LOAD_ERROR,"M2_DENY_LAYOUT\r\n");
    CHECK_CASE(good,sizeof(good),PROBE_CRC,EFI_SUCCESS,"M2_RETURN_OK\r\n");
    if(BS->FreePool(Image)!=EFI_SUCCESS) return EFI_ABORTED;
    SAY("M2_COMPLETE\r\n");
    return EFI_SUCCESS;
End:
    BS->FreePool(Image);
    return EFI_ABORTED;
}
