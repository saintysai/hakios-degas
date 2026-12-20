// QEMU ARM64 only. Tests temporary EFI configuration table DTB handoff and recovery.
#ifndef M8_QEMU
#error Diskless ARM64 lab only
#endif
#include <stddef.h>
void *memset(void *dst, int value, size_t n) {
    volatile unsigned char *p = dst;
    while (n--) *p++ = (unsigned char)value;
    return dst;
}
#include "m5helpers.inc"
#include "string.h"
#include "cases.inc"
#include "child.inc"
#include "m8_guid.h"

extern unsigned m7_validate(const void *, size_t);
#define COUNT(x) (sizeof(x) / sizeof((x)[0]))
_Static_assert(COUNT(cases) == 37, "M6 fixture set");

#define MAX_INIT_TABLES 64u
#define MAX_STALE_ADDRS 32u

struct m8_slot {
    UINT64 front_guard;
    _Alignas(16) UINT8 dtb[4096];
    UINT64 back_guard;
};

static EFI_GUID lab_guid = HAKIOS_M8_DTB_LAB_GUID;
static EFI_CONFIGURATION_TABLE init_tables[MAX_INIT_TABLES];
static UINTN init_count;
static UINTN stale_addrs[MAX_STALE_ADDRS];
static UINTN stale_count;
static unsigned rx_calls;
static unsigned recoveries;

static int st_crc_ok(EFI_SYSTEM_TABLE *t) {
    if (t->Hdr.HeaderSize != sizeof(EFI_SYSTEM_TABLE)) return 0;
    EFI_SYSTEM_TABLE copy = *t;
    UINT32 saved = copy.Hdr.CRC32;
    copy.Hdr.CRC32 = 0;
    UINT32 calc = 0;
    if (t->BootServices->CalculateCrc32(&copy, sizeof copy, &calc)) return 0;
    return calc == saved;
}

static int snapshot_init_cfg(EFI_SYSTEM_TABLE *t) {
    if (!t->ConfigurationTable || !t->NumberOfTableEntries ||
        t->NumberOfTableEntries > MAX_INIT_TABLES) {
        return 0;
    }
    init_count = t->NumberOfTableEntries;
    for (UINTN i = 0; i < init_count; i++) {
        if (!memcmp(&t->ConfigurationTable[i].VendorGuid, &lab_guid, sizeof(EFI_GUID))) {
            return 0;
        }
        init_tables[i] = t->ConfigurationTable[i];
    }
    return st_crc_ok(t);
}

static int is_stale(const VOID *ptr) {
    UINTN addr = (UINTN)ptr;
    for (UINTN i = 0; i < stale_count; i++) {
        if (stale_addrs[i] == addr) return 1;
    }
    return 0;
}

static int record_stale(const VOID *ptr) {
    if (stale_count >= MAX_STALE_ADDRS) return 0;
    stale_addrs[stale_count++] = (UINTN)ptr;
    return 1;
}

static int cfg_check(EFI_SYSTEM_TABLE *t, int expect_lab, const VOID *expect_ptr) {
    if (!t->ConfigurationTable || !st_crc_ok(t)) return 0;
    UINTN want_n = init_count + (expect_lab ? 1u : 0u);
    if (t->NumberOfTableEntries != want_n) return 0;

    // Every original firmware entry must remain present with its exact pointer.
    for (UINTN i = 0; i < init_count; i++) {
        UINTN matches = 0;
        for (UINTN j = 0; j < t->NumberOfTableEntries; j++) {
            if (!memcmp(&t->ConfigurationTable[j].VendorGuid,
                        &init_tables[i].VendorGuid, sizeof(EFI_GUID)) &&
                t->ConfigurationTable[j].VendorTable == init_tables[i].VendorTable) {
                matches++;
            }
        }
        if (matches != 1) return 0;
    }

    // Check lab entry presence and guarantee zero stale addresses anywhere in the table.
    UINTN lab_hits = 0;
    for (UINTN j = 0; j < t->NumberOfTableEntries; j++) {
        int is_lab = !memcmp(&t->ConfigurationTable[j].VendorGuid, &lab_guid, sizeof(EFI_GUID));
        VOID *vt = t->ConfigurationTable[j].VendorTable;
        if (is_lab) {
            lab_hits++;
            if (!expect_lab || vt != expect_ptr) return 0;
        }
        if ((!expect_lab || vt != expect_ptr) && is_stale(vt)) return 0;
    }
    return lab_hits == (expect_lab ? 1u : 0u);
}

static struct m8_slot *alloc_slot(EFI_BOOT_SERVICES *bs, const struct sample *s) {
    if (!s || !s->data || !s->size || s->size > 4096u) return NULL;
    VOID *raw = NULL;
    if (bs->AllocatePool(EfiBootServicesData, sizeof(struct m8_slot), &raw) || !raw) return NULL;
    struct m8_slot *slot = (struct m8_slot *)raw;
    memset(slot, 0, sizeof *slot);
    slot->front_guard = 0x51513333ULL;
    slot->back_guard = 0x99997777ULL;
    memcpy(slot->dtb, s->data, s->size);
    if (((uintptr_t)slot->dtb & 7u) || m7_validate(slot->dtb, s->size) ||
        memcmp(slot->dtb, s->data, s->size)) {
        memset(slot, 0, sizeof *slot);
        bs->FreePool(slot);
        return NULL;
    }
    return slot;
}

static int retire_slot(EFI_BOOT_SERVICES *bs, struct m8_slot *slot, const struct sample *s) {
    if (!slot) return 0;
    int ok = (slot->front_guard == 0x51513333ULL && slot->back_guard == 0x99997777ULL &&
              (!s || !memcmp(slot->dtb, s->data, s->size)));
    if (!record_stale(slot->dtb)) ok = 0;
    memset(slot->dtb, 0, sizeof slot->dtb);
    for (UINTN i = 0; i < sizeof slot->dtb; i++) {
        if (slot->dtb[i] != 0) ok = 0;
    }
    if (slot->front_guard != 0x51513333ULL || slot->back_guard != 0x99997777ULL) ok = 0;
    slot->front_guard = 0;
    slot->back_guard = 0;
    if (bs->FreePool(slot)) ok = 0;
    return ok;
}

static int run_child(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINT32 mode, int damage, EFI_STATUS *rc) {
    struct m8_options opt = { HAKIOS_M8_OPT_MAGIC, mode };
    return invoke(h, t, receiver, sizeof receiver, RECEIVER_CRC, &opt, sizeof opt, damage, rc);
}

static int case_valid(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN idx, UINTN sample_i) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    const struct sample *s = &cases[sample_i];
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    struct m8_slot *slot = alloc_slot(bs, s);
    if (!slot) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, slot->dtb)) return 0;
    if (!cfg_check(t, 1, slot->dtb)) return 0;
    EFI_STATUS rc = EFI_ABORTED;
    if (!run_child(h, t, M8_RX_NORMAL, 0, &rc) || rc != EFI_SUCCESS) return 0;
    rx_calls++;
    if (bs->InstallConfigurationTable(&lab_guid, NULL)) return 0;
    if (!retire_slot(bs, slot, s)) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
    NOTE("M8_RESULT"); number(t, 0); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_reject_preinstall(EFI_SYSTEM_TABLE *t, UINTN idx, UINTN sample_i, unsigned expect_err) {
    const struct sample *s = &cases[sample_i];
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    unsigned err = m7_validate(s->data, s->size);
    if (err != expect_err) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(t->BootServices)) return 0;
    NOTE("M8_RESULT"); number(t, err); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_absent_child(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN idx) {
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    if (!cfg_check(t, 0, NULL)) return 0;
    EFI_STATUS rc = EFI_SUCCESS;
    if (!run_child(h, t, M8_RX_EXPECT_ABSENT, 0, &rc) || rc != EFI_NOT_FOUND) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(t->BootServices)) return 0;
    recoveries++;
    NOTE("M8_RESULT"); number(t, 10); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_child_abort(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN idx, UINTN sample_i) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    const struct sample *s = &cases[sample_i];
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    struct m8_slot *slot = alloc_slot(bs, s);
    if (!slot) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, slot->dtb)) return 0;
    if (!cfg_check(t, 1, slot->dtb)) return 0;
    EFI_STATUS rc = EFI_SUCCESS;
    if (!run_child(h, t, M8_RX_FORCE_ABORT, 0, &rc) || rc != EFI_ABORTED) return 0;
    rx_calls++;
    if (bs->InstallConfigurationTable(&lab_guid, NULL)) return 0;
    if (!retire_slot(bs, slot, s)) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
    recoveries++;
    NOTE("M8_RESULT"); number(t, 11); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_child_crc_fail(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN idx, UINTN sample_i) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    const struct sample *s = &cases[sample_i];
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    struct m8_slot *slot = alloc_slot(bs, s);
    if (!slot) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, slot->dtb)) return 0;
    if (!cfg_check(t, 1, slot->dtb)) return 0;
    EFI_STATUS rc = EFI_SUCCESS;
    if (!run_child(h, t, M8_RX_NORMAL, 1, &rc) || rc != EFI_CRC_ERROR) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, NULL)) return 0;
    if (!retire_slot(bs, slot, s)) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
    recoveries++;
    NOTE("M8_RESULT"); number(t, 12); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_replace_in_place(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN idx) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    const struct sample *sa = &cases[1];
    const struct sample *sb = &cases[5];
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    struct m8_slot *slot_a = alloc_slot(bs, sa);
    struct m8_slot *slot_b = alloc_slot(bs, sb);
    if (!slot_a || !slot_b || slot_a->dtb == slot_b->dtb) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, slot_a->dtb)) return 0;
    if (!cfg_check(t, 1, slot_a->dtb)) return 0;
    // Replace existing lab entry in-place; count must stay init_count + 1.
    if (bs->InstallConfigurationTable(&lab_guid, slot_b->dtb)) return 0;
    if (!retire_slot(bs, slot_a, sa)) return 0;
    if (!cfg_check(t, 1, slot_b->dtb)) return 0;
    NOTE("M8_REPLACED\r\n");
    EFI_STATUS rc = EFI_ABORTED;
    if (!run_child(h, t, M8_RX_NORMAL, 0, &rc) || rc != EFI_SUCCESS) return 0;
    rx_calls++;
    if (bs->InstallConfigurationTable(&lab_guid, NULL)) return 0;
    if (!retire_slot(bs, slot_b, sb)) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
    NOTE("M8_RESULT"); number(t, 0); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int case_double_uninstall(EFI_SYSTEM_TABLE *t, UINTN idx) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    NOTE("M8_CASE"); number(t, idx); NOTE("\r\n");
    EFI_STATUS rc = bs->InstallConfigurationTable(&lab_guid, NULL);
    if (rc != EFI_NOT_FOUND) return 0;
    if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
    recoveries++;
    NOTE("M8_RESULT"); number(t, 13); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int summary(EFI_BOOT_SERVICES *bs) {
    if (bs->LocateProtocol(&GopId, NULL, (VOID **)&screen) || !screen || !screen->Mode ||
        !screen->Mode->Info || !screen->Blt) {
        return 0;
    }
    UINTN w = screen->Mode->Info->HorizontalResolution;
    UINTN h = screen->Mode->Info->VerticalResolution;
    if (w < 640 || h < 440 || w > 8192 || h > 8192) return 0;
    scale = 1; ox = 0; oy = 0;
    rect(0, 0, w, h, BG);
    scale = w / 640 < h / 440 ? w / 640 : h / 440;
    ox = (w - 640 * scale) / 2;
    oy = (h - 440 * scale) / 2;
    rect(12, 14, 7, 23, TEAL);
    rect(24, 8, 7, 23, TEAL);
    rect(36, 14, 7, 23, TEAL);
    line(58, 16, 2, WHITE, "HAKIOS / DEGAS");
    line(390, 16, 2, MUTED, "M8 / QEMU ARM64");
    rect(12, 56, 616, 1, RULE);
    line(12, 84, 4, WHITE, "CFG TABLE HANDOFF");
    line(12, 138, 2, TEAL, "12 / 12 LIFECYCLE TESTS");
    const char *labels[] = {
        "FIRMWARE TABLES",
        "TEMP LAB GUID",
        "FAILURE RECOVERY",
        "STALE ADDRESSES"
    };
    const char *results[] = {
        "PRESERVED",
        "UNINSTALLED",
        "5 RECOVERED",
        "0 LEAKED"
    };
    for (UINTN i = 0; i < 4; i++) {
        UINTN y = 181 + 44 * i;
        rect(12, y, 616, 38, i % 2 ? BG : TILE);
        rect(25, y + 15, 7, 7, TEAL);
        line(49, y + 12, 2, WHITE, labels[i]);
        line(436, y + 12, 2, TEAL, results[i]);
    }
    rect(12, 374, 616, 1, RULE);
    line(12, 398, 2, MUTED, "DISKLESS EFI TEST  /  NO OS STARTED");
    return !bad;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE h, EFI_SYSTEM_TABLE *t) {
    if (!t || !t->ConOut || !t->BootServices) return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs = t->BootServices;
    if (!empty_media(bs) || !inventory(bs, &before) || !snapshot_init_cfg(t)) goto fail;
    NOTE("M8_BEGIN\r\n");
    NOTE("M8_CFG_INIT"); number(t, init_count); NOTE("\r\n");

    if (!case_valid(h, t, 0, 1)) goto fail;
    if (!case_reject_preinstall(t, 1, 22, 1)) goto fail;
    if (!case_reject_preinstall(t, 2, 6, 2)) goto fail;
    if (!case_reject_preinstall(t, 3, 12, 3)) goto fail;
    if (!case_absent_child(h, t, 4)) goto fail;
    if (!case_child_abort(h, t, 5, 2)) goto fail;
    NOTE("M8_MIDPOINT\r\n");

    if (!case_child_crc_fail(h, t, 6, 3)) goto fail;
    if (!case_valid(h, t, 7, 4)) goto fail;
    if (!case_replace_in_place(h, t, 8)) goto fail;
    if (!case_absent_child(h, t, 9)) goto fail;
    if (!case_double_uninstall(t, 10)) goto fail;
    if (!case_valid(h, t, 11, 1)) goto fail;

    if (rx_calls != 5 || recoveries != 5 || stale_count != 7 ||
        !cfg_check(t, 0, NULL) || !empty_media(bs)) {
        goto fail;
    }
    NOTE("M8_STALE_CLEAN"); number(t, stale_count); number(t, init_count); NOTE("\r\n");
    NOTE("M8_COMPLETE\r\n");
    if (!summary(bs)) goto fail;
    bs->Stall(7000000);
    return EFI_SUCCESS;
fail:
    NOTE("M8_FAIL\r\n");
    return EFI_ABORTED;
}
