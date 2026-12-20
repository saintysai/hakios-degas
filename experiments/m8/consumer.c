// Separate EFI receiver for M8. Reads the temporary DTB only via SystemTable->ConfigurationTable.
#ifndef M8_QEMU
#error Diskless ARM64 lab only
#endif
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/BlockIo.h>
#include <libfdt.h>
#include "string.h"
#include "cases.inc"
#include "m8_guid.h"

static EFI_GUID image_id = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID disk_id = EFI_BLOCK_IO_PROTOCOL_GUID;
static EFI_GUID lab_guid = HAKIOS_M8_DTB_LAB_GUID;
extern unsigned m7_validate(const void *, size_t);

static void number(EFI_SYSTEM_TABLE *t, UINT64 n) {
    CHAR16 buf[18];
    buf[0] = ' ';
    buf[17] = 0;
    for (UINTN i = 17; i > 1;) {
        buf[--i] = L"0123456789ABCDEF"[n & 15];
        n >>= 4;
    }
    t->ConOut->OutputString(t->ConOut, buf);
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE h, EFI_SYSTEM_TABLE *t) {
    if (!t || !t->BootServices || !t->ConOut || !t->ConfigurationTable) return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs = t->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *img = NULL;
    UINTN n = 0;
    if (bs->LocateHandle(ByProtocol, &disk_id, NULL, &n, NULL) != EFI_NOT_FOUND || n ||
        bs->HandleProtocol(h, &image_id, (VOID **)&img) || !img || !img->ParentHandle ||
        !img->LoadOptions || img->LoadOptionsSize != sizeof(struct m8_options)) {
        return EFI_COMPROMISED_DATA;
    }
    struct m8_options opt;
    memcpy(&opt, img->LoadOptions, sizeof opt);
    if (opt.magic != HAKIOS_M8_OPT_MAGIC) return EFI_COMPROMISED_DATA;

    const VOID *dtb = NULL;
    UINTN hits = 0;
    for (UINTN i = 0; i < t->NumberOfTableEntries; i++) {
        if (!memcmp(&t->ConfigurationTable[i].VendorGuid, &lab_guid, sizeof(EFI_GUID))) {
            dtb = t->ConfigurationTable[i].VendorTable;
            hits++;
        }
    }
    if (hits > 1) return EFI_COMPROMISED_DATA;
    if (hits == 0) {
        t->ConOut->OutputString(t->ConOut, L"M8_RX_MISS\r\n");
        return EFI_NOT_FOUND;
    }
    if (opt.mode == M8_RX_EXPECT_ABSENT || !dtb || ((uintptr_t)dtb & 7u)) {
        return EFI_COMPROMISED_DATA;
    }
    UINT32 total = fdt_totalsize(dtb);
    if (total < 40u || total > 4096u || m7_validate(dtb, total)) {
        return EFI_COMPROMISED_DATA;
    }
    const unsigned accepted[] = {1, 2, 3, 4, 5};
    int found = 0;
    for (UINTN i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const struct sample *s = &cases[accepted[i]];
        if (s->size == total && !memcmp(s->data, dtb, total)) {
            found = 1;
            break;
        }
    }
    UINT32 crc = 0;
    if (!found || bs->CalculateCrc32((VOID *)dtb, total, &crc)) {
        return EFI_COMPROMISED_DATA;
    }
    t->ConOut->OutputString(t->ConOut, L"M8_RX");
    number(t, total);
    number(t, crc);
    if (t->ConOut->OutputString(t->ConOut, L"\r\n")) return EFI_ABORTED;
    if (opt.mode == M8_RX_FORCE_ABORT) {
        t->ConOut->OutputString(t->ConOut, L"M8_RX_ABORT\r\n");
        return EFI_ABORTED;
    }
    return EFI_SUCCESS;
}
