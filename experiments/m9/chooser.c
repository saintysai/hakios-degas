// Diskless ARM64 QEMU boot picker integrating M6 timed menu and M8 temp CFG table DTB handoff.
#ifndef M9_QEMU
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

enum {
    SCEN_TIMEOUT_ANDROID = 0,
    SCEN_HAKIOS_INVALID_DTB = 1,
    SCEN_HAKIOS_ABORT_FALLBACK = 2,
    SCEN_HAKIOS_RETRY_SUCCESS = 3,
    SCEN_MANUAL_ANDROID = 4,
    SCEN_DOUBLE_FAULT_GUARD = 5,
    SCEN_COUNT = 6,
};

enum {
    STATE_MENU = 0,
    STATE_HOLD = 1,
    STATE_RETRIED = 2,
};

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
static unsigned lab_installs;
static unsigned rx_calls;
static unsigned android_ok;
static unsigned double_faults;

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

static int begin_frame(EFI_BOOT_SERVICES *bs) {
    if (bs->LocateProtocol(&GopId, NULL, (VOID **)&screen) || !screen || !screen->Mode ||
        !screen->Mode->Info || !screen->Blt) {
        return 0;
    }
    UINTN w = screen->Mode->Info->HorizontalResolution;
    UINTN h = screen->Mode->Info->VerticalResolution;
    if (w < 640 || h < 440 || w > 8192 || h > 8192) return 0;
    bad = 0;
    scale = 1;
    ox = 0;
    oy = 0;
    rect(0, 0, w, h, BG);
    scale = w / 640 < h / 440 ? w / 640 : h / 440;
    ox = (w - 640 * scale) / 2;
    oy = (h - 440 * scale) / 2;
    rect(12, 14, 7, 23, TEAL);
    rect(24, 8, 7, 23, TEAL);
    rect(36, 14, 7, 23, TEAL);
    line(58, 16, 2, WHITE, "HAKIOS / DEGAS");
    line(390, 16, 2, MUTED, "M9 / QEMU ARM64");
    rect(12, 56, 616, 1, RULE);
    return !bad;
}

static int paint_state(EFI_BOOT_SERVICES *bs, unsigned scenario, unsigned state) {
    static const char *names[SCEN_COUNT] = {
        "TIMEOUT DEFAULT",
        "INVALID DTB",
        "HAKIOS ABORT",
        "HAKIOS RETRY",
        "MANUAL ANDROID",
        "DOUBLE FAULT",
    };
    if (scenario >= SCEN_COUNT || state > STATE_RETRIED || !begin_frame(bs)) return 0;
    const int fault = (state == STATE_HOLD && scenario == SCEN_DOUBLE_FAULT_GUARD);
    UINT32 accent = fault ? GOLD : TEAL;
    const char *title = state == STATE_MENU ? "BOOT MENU" :
                        fault ? "FAULT GUARD" :
                        state == STATE_RETRIED ? "RECOVERY OK" : "MENU RETURN";
    const char *sub = state == STATE_MENU ? "2 SECOND TIMER / A ANDROID / H HAKIOS" :
                      fault ? "AUTO RETRY DISABLED" :
                      state == STATE_RETRIED ? "MANUAL RETRY PASSED" : "EFI PATH COMPLETED";
    line(12, 86, 4, WHITE, title);
    line(12, 138, 2, accent, sub);
    rect(12, 184, 616, 92, TILE);
    rect(12, 184, 4, 92, accent);
    line(35, 205, 2, MUTED, "SCENARIO");
    line(35, 239, 2, WHITE, names[scenario]);
    line(12, 313, 2, WHITE, fault ? "WAITING FOR MANUAL INPUT" : "9 FW TABLES / 0 STALE");
    if (fault) line(446, 313, 2, TEAL, "A  RETRY");
    rect(12, 378, 616, 1, RULE);
    line(12, 398, 2, MUTED, "DISKLESS EFI TEST / NO OS STARTED");
    return !bad;
}

static int paint_summary(EFI_BOOT_SERVICES *bs) {
    static const char *left[SCEN_COUNT] = {
        "TIMEOUT DEFAULT",
        "INVALID DTB",
        "HAKIOS ABORT",
        "HAKIOS RETRY",
        "MANUAL ANDROID",
        "DOUBLE FAULT",
    };
    static const char *right[SCEN_COUNT] = {
        "ANDROID OK",
        "BLOCKED",
        "FALLBACK OK",
        "DTB RX OK",
        "PREVIEW OK",
        "RECOVERED",
    };
    if (!begin_frame(bs)) return 0;
    line(12, 76, 4, WHITE, "BOOT PICKER M9");
    line(12, 118, 2, TEAL, "6 / 6 CHOOSER AND CFG TABLE PATHS");
    for (UINTN i = 0; i < SCEN_COUNT; i++) {
        UINTN y = 148 + 36 * i;
        rect(12, y, 616, 32, i % 2 ? BG : TILE);
        rect(24, y + 12, 7, 7, TEAL);
        line(44, y + 9, 2, WHITE, left[i]);
        line(446, y + 9, 2, TEAL, right[i]);
    }
    rect(12, 378, 616, 1, RULE);
    line(12, 398, 2, MUTED, "9 FW TABLES INTACT / 0 STALE / NO OS");
    return !bad;
}

static int wait_choice(EFI_SYSTEM_TABLE *t, unsigned scenario, int *choice) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    EFI_EVENT events[2] = {NULL, t->ConIn->WaitForKey};
    if (!events[1] || bs->CreateEvent(EVT_TIMER, TPL_CALLBACK, NULL, NULL, &events[0])) return 0;
    int ok = 0;
    if (!bs->SetTimer(events[0], TimerRelative, 20000000ULL)) {
        NOTE("M9_ARM\r\n");
        for (unsigned i = 0; i < 96; i++) {
            UINTN n = 2;
            if (bs->WaitForEvent(2, events, &n)) break;
            if (!n) {
                *choice = 0;
                ok = 1;
                break;
            }
            if (n != 1) break;
            EFI_INPUT_KEY k = {0};
            EFI_STATUS s = t->ConIn->ReadKeyStroke(t->ConIn, &k);
            if (s == EFI_NOT_READY) continue;
            if (s) break;
            CHAR16 ch = k.UnicodeChar;
            if (ch == 'A') ch = 'a';
            if (ch == 'H') ch = 'h';
            if (ch == 'a' || ch == 'h') {
                *choice = (int)ch;
                ok = 1;
                break;
            }
            NOTE("M9_IGNORED\r\n");
        }
    }
    EFI_STATUS cancel = bs->SetTimer(events[0], TimerCancel, 0);
    EFI_STATUS close = bs->CloseEvent(events[0]);
    if (cancel || close || !ok) return 0;
    NOTE("M9_CLOSED\r\n");
    if (!*choice) NOTE("M9_TIMEOUT\r\n");
    else if (*choice == 'h') NOTE("M9_H_KEY\r\n");
    else NOTE("M9_A_KEY\r\n");
    if (scenario == SCEN_TIMEOUT_ANDROID) return *choice == 0;
    if (scenario == SCEN_MANUAL_ANDROID) return *choice == 'a';
    return *choice == 'h';
}

static int acknowledge(EFI_SYSTEM_TABLE *t, CHAR16 action) {
    for (unsigned i = 0; i < 1500; i++) {
        EFI_INPUT_KEY k = {0};
        EFI_STATUS s = t->ConIn->ReadKeyStroke(t->ConIn, &k);
        if (s == EFI_NOT_READY) {
            t->BootServices->Stall(10000);
            continue;
        }
        if (s) return 0;
        if (k.UnicodeChar == action) return 1;
        NOTE("M9_BLOCKED\r\n");
    }
    NOTE("M9_SUPERVISOR_TIMEOUT\r\n");
    return 0;
}

static int run_preview(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, unsigned scenario, int bad_opts,
                       EFI_STATUS *rc) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    UINT8 opts[8] = {
        'M', '5', 'U', 'I', (UINT8)scenario, (UINT8)(scenario ^ 0xffu),
        (UINT8)(bad_opts ? 1 : 0), 0
    };
    *rc = EFI_NOT_READY;
    if (!invoke(h, t, preview_image, sizeof preview_image, PREVIEW_CRC, opts, sizeof opts, 0, rc)) {
        return 0;
    }
    NOTE("M9_ANDROID_RC"); number(t, *rc); NOTE("\r\n");
    return cfg_check(t, 0, NULL) && empty_media(bs) && snapshot(bs) && largest_start();
}

static int run_hakios(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, UINTN sample_i, UINT32 mode,
                      EFI_STATUS *rc) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    if (sample_i >= COUNT(cases)) return 0;
    const struct sample *s = &cases[sample_i];
    unsigned err = m7_validate(s->data, s->size);
    if (err != 0) {
        if (!cfg_check(t, 0, NULL) || !empty_media(bs)) return 0;
        NOTE("M9_DTB_BLOCKED"); number(t, err); number(t, lab_installs); NOTE("\r\n");
        *rc = EFI_COMPROMISED_DATA;
        return 1;
    }
    struct m8_slot *slot = alloc_slot(bs, s);
    if (!slot) return 0;
    if (bs->InstallConfigurationTable(&lab_guid, slot->dtb)) {
        retire_slot(bs, slot, s);
        return 0;
    }
    lab_installs++;
    if (!cfg_check(t, 1, slot->dtb)) return 0;
    NOTE("M9_LAB_INSTALLED"); number(t, lab_installs); number(t, t->NumberOfTableEntries); NOTE("\r\n");

    struct m8_options opt = { HAKIOS_M8_OPT_MAGIC, mode };
    *rc = EFI_NOT_READY;
    int invoked = invoke(h, t, receiver, sizeof receiver, RECEIVER_CRC, &opt, sizeof opt, 0, rc);
    if (invoked) {
        rx_calls++;
        NOTE("M9_HAKIOS_RC"); number(t, *rc); NOTE("\r\n");
    }

    int uninst_ok = (bs->InstallConfigurationTable(&lab_guid, NULL) == EFI_SUCCESS);
    int retire_ok = retire_slot(bs, slot, s);
    int clean_ok = cfg_check(t, 0, NULL) && empty_media(bs) && snapshot(bs) && largest_start();
    if (!invoked || !uninst_ok || !retire_ok || !clean_ok) return 0;
    NOTE("M9_LAB_CLEANED"); number(t, stale_count); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    return 1;
}

static int exercise(EFI_HANDLE h, EFI_SYSTEM_TABLE *t, unsigned scenario) {
    EFI_BOOT_SERVICES *bs = t->BootServices;
    int choice = -1;
    NOTE("M9_SCENARIO"); number(t, scenario); NOTE("\r\n");
    if (!paint_state(bs, scenario, STATE_MENU) || !wait_choice(t, scenario, &choice)) return 0;

    EFI_STATUS rc = EFI_NOT_READY;
    if (scenario == SCEN_TIMEOUT_ANDROID || scenario == SCEN_MANUAL_ANDROID) {
        NOTE("M9_ANDROID_CALL"); number(t, scenario); NOTE("\r\n");
        if (!run_preview(h, t, scenario, 0, &rc) || rc != EFI_SUCCESS) return 0;
        android_ok++;
    } else if (scenario == SCEN_HAKIOS_INVALID_DTB) {
        if (!run_hakios(h, t, 22, M8_RX_NORMAL, &rc) || rc != EFI_COMPROMISED_DATA ||
            lab_installs != 0 || rx_calls != 0 || stale_count != 0) {
            return 0;
        }
    } else if (scenario == SCEN_HAKIOS_ABORT_FALLBACK) {
        if (!run_hakios(h, t, 1, M8_RX_FORCE_ABORT, &rc) || rc != EFI_ABORTED) return 0;
        NOTE("M9_FALLBACK"); number(t, scenario); NOTE("\r\n");
        if (!run_preview(h, t, scenario, 0, &rc) || rc != EFI_SUCCESS) return 0;
        android_ok++;
    } else if (scenario == SCEN_HAKIOS_RETRY_SUCCESS) {
        if (!run_hakios(h, t, 2, M8_RX_NORMAL, &rc) || rc != EFI_SUCCESS) return 0;
    } else if (scenario == SCEN_DOUBLE_FAULT_GUARD) {
        if (!run_hakios(h, t, 3, M8_RX_FORCE_ABORT, &rc) || rc != EFI_ABORTED) return 0;
        NOTE("M9_FALLBACK"); number(t, scenario); NOTE("\r\n");
        if (!run_preview(h, t, scenario, 1, &rc) || rc != EFI_INVALID_PARAMETER) return 0;
        double_faults++;
        NOTE("M9_DOUBLE_FAULT"); number(t, scenario); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    } else {
        return 0;
    }

    if (!cfg_check(t, 0, NULL) || !empty_media(bs) || !snapshot(bs) || !largest_start()) return 0;
    NOTE("M9_CLEAN"); number(t, scenario); number(t, t->NumberOfTableEntries); NOTE("\r\n");
    if (!paint_state(bs, scenario, STATE_HOLD)) return 0;
    NOTE("M9_HOLD\r\n");

    if (scenario == SCEN_DOUBLE_FAULT_GUARD) {
        if (!acknowledge(t, 'a')) return 0;
        NOTE("M9_EXPLICIT\r\n");
        if (!run_preview(h, t, scenario, 0, &rc) || rc != EFI_SUCCESS) return 0;
        android_ok++;
        NOTE("M9_RECOVERY_CLEAN"); number(t, scenario); number(t, t->NumberOfTableEntries); NOTE("\r\n");
        if (!paint_state(bs, scenario, STATE_RETRIED)) return 0;
        NOTE("M9_RECOVERED\r\n");
    }

    if (!acknowledge(t, 'n')) return 0;
    NOTE("M9_MENU_RETURN\r\n");
    return 1;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE h, EFI_SYSTEM_TABLE *t) {
    if (!t || !t->BootServices || !t->ConIn || !t->ConOut) return EFI_ABORTED;
    EFI_BOOT_SERVICES *bs = t->BootServices;
    if (!empty_media(bs) || !inventory(bs, &before) || !snapshot(bs) || !largest_start() ||
        !snapshot_init_cfg(t)) {
        goto fail;
    }
    NOTE("M9_BEGIN\r\n");
    NOTE("M9_CFG_INIT"); number(t, init_count); NOTE("\r\n");

    for (unsigned scenario = 0; scenario < SCEN_COUNT; scenario++) {
        if (!exercise(h, t, scenario) || !empty_media(bs) || !cfg_check(t, 0, NULL)) goto fail;
    }

    if (lab_installs != 3 || rx_calls != 3 || stale_count != 3 || android_ok != 4 ||
        double_faults != 1 || !cfg_check(t, 0, NULL) || !empty_media(bs) ||
        !snapshot(bs) || !largest_start()) {
        goto fail;
    }
    NOTE("M9_SUMMARY"); number(t, stale_count); number(t, init_count); NOTE("\r\n");
    NOTE("M9_PASS\r\n");
    if (!paint_summary(bs)) goto fail;
    bs->Stall(7000000);
    return EFI_SUCCESS;
fail:
    NOTE("M9_FAIL\r\n");
    return EFI_ABORTED;
}
