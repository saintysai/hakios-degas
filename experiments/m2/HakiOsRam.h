// Standalone alternative to the Linux-specific MainlineBoot dispatch, QEMU only.
// The generated includes retain the pinned degas memory path and EFI call sites.
// No boot picker, physical device init, persistent variables, FDT installation or reset.
#ifndef M2_QEMU_ONLY
#error This is a QEMU experiment, not a phone DXE
#endif
#include <Uefi.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>

STATIC EFI_STATUS HakiOsRam(
    EFI_BOOT_SERVICES *gBS, EFI_HANDLE mCheckpointImage, VOID *Image,
    UINTN ImageBytes, UINT32 ExpectedCrc, VOID *Options, UINT32 OptionsSize)
{
    EFI_LOADED_IMAGE_PROTOCOL *Loaded=NULL;
    EFI_HANDLE Kernel=NULL; // name from Mu, this handle is only the parser EFI app
    EFI_STATUS S;
    UINT32 Crc=0;
    if(!Image || !Options || ImageBytes<256 || ImageBytes>1024*1024 ||
       (UINTN)Image>MAX_UINTN-ImageBytes || !OptionsSize || OptionsSize>4096)
        return EFI_INVALID_PARAMETER;
    UINT8 *p=Image;
    if(p[0]!='M' || p[1]!='Z') return EFI_LOAD_ERROR;
    UINT32 pe=(UINT32)p[60]|((UINT32)p[61]<<8)|((UINT32)p[62]<<16)|((UINT32)p[63]<<24);
    if(pe>ImageBytes-96 || p[pe]!='P' || p[pe+1]!='E' || p[pe+2] || p[pe+3] ||
       p[pe+4]!=0x64 || p[pe+5]!=0xaa || p[pe+24]!=0x0b || p[pe+25]!=2 ||
       p[pe+92]!=10 || p[pe+93]!=0) return EFI_LOAD_ERROR;
#define MAINLINE_IMAGE_BASE ((EFI_PHYSICAL_ADDRESS)(UINTN)Image)
#define MAINLINE_IMAGE_SIZE ImageBytes
#define MAINLINE_IMAGE_CRC ExpectedCrc
#include "MuPathAndLoad.inc"
#undef MAINLINE_IMAGE_BASE
#undef MAINLINE_IMAGE_SIZE
#undef MAINLINE_IMAGE_CRC
    if(!Loaded) { S=EFI_PROTOCOL_ERROR; goto Done; }
    Loaded->LoadOptions=Options;
    Loaded->LoadOptionsSize=OptionsSize;
#include "MuStart.inc"
    // StartImage is synchronous. EFI applications are unloaded when they exit.
    return S;
Done:
    if(Kernel) gBS->UnloadImage(Kernel);
    return S;
}
