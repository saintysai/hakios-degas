/*
 * MT6897 read-only 60 Hz polled hardware button driver for HakiOS (Xiaomi 14T / degas).
 *
 * Wiring verified from Mu degasPkg/Drivers/CheckpointDxe/{Checkpoint.c,PmicRead.h}:
 *   - Power (Lock):  !(MT6363[0x1e] & BIT(1)) on SPMI SID 4 -> HAKIOS_BUTTON_LOCK
 *   - Volume Down:   !(MT6363[0x1e] & BIT(3)) on SPMI SID 4 -> HAKIOS_BUTTON_VOLUME_DOWN
 *   - Volume Up:     !(GPIO_DIN(0x10005210) & BIT(0)) GPIO 32 -> HAKIOS_BUTTON_VOLUME_UP
 *
 * 100% read-only: never writes to any PMIC or GPIO register.
 * Gated on board "degas-mt6897" and boot-arg mtk_buttons (default 1; mtk_buttons=0 disables).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>

#define HAKIOS_MMIO_SYNC
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_buttons.h"
#include "mtk_ft3683.h"
#include "mtk_mali_csf.h"
#include "mtk_conninfra.h"
#include "mtk_pmif.h"
#include "mtk_ufs.h"
#include "time.h"

#define MTK_GPIO_PA                 0x10005000ULL
#define MTK_GPIO_SIZE               0x1000u
#define MTK_GPIO_DIN1_OFFSET        0x210u          /* GPIO 32..63 input levels */
#define MTK_GPIO_VOL_UP_BIT         (1u << 0)       /* GPIO 32 (active low) */

#define MTK_BTN_POLL_MS             16u             /* ~60 Hz */
#define MTK_BTN_DEBOUNCE_SAMPLES    2u
#define MTK_BTN_UNREAD_RELEASE      60u             /* ~1 s of PMIC read errors -> release held keys */
#define MTK_BTN_MAX_FAIL_BASE       1000u
#define MTK_BTN_RESET_COMBO_TICKS   180u            /* 180 ticks @ ~60 Hz ~= 3 s continuous VolUp+VolDown */

/* MT6897 TOPRGU warm reset (verified from Mu BootWatchdog.h / OsHandoff.h / BootAndroid.h) */
#define MTK_TOPRGU_PA               0x1c00a000ULL
#define MTK_TOPRGU_SIZE             0x1000u
#define MTK_WDT_MODE                0x00u
#define MTK_WDT_LENGTH              0x04u
#define MTK_WDT_RESTART             0x08u
#define MTK_WDT_SWRST               0x14u
#define MTK_WDT_MODE_KEY            0x22000000u
#define MTK_WDT_MODE_EN             0x00000001u
#define MTK_WDT_MODE_CLEAR_IRQ_DUAL 0x00000048u
#define MTK_WDT_LENGTH_KEY          0x00000008u
#define MTK_WDT_RESTART_KEY         0x00001971u
#define MTK_WDT_SWRST_KEY           0x00001209u

struct mtk_button_state {
	const char *name;
	uint32_t code;          /* HAKIOS_BUTTON_* */
	uint8_t stable_count;
	bool last_raw;
	bool down;
	bool live;              /* false if already held at boot until first observed released */
	uint32_t presses;
	uint64_t pressed_at;
};

static struct mtk_button_state btn_power = {
	.name = "power",
	.code = HAKIOS_BUTTON_LOCK,
};
static struct mtk_button_state btn_vol_up = {
	.name = "volume up",
	.code = HAKIOS_BUTTON_VOLUME_UP,
};
static struct mtk_button_state btn_vol_down = {
	.name = "volume down",
	.code = HAKIOS_BUTTON_VOLUME_DOWN,
};

extern void ramoops_console_line(const char *s);
extern void mtk_cpufreq_dump_quiesce(void);
extern void hakios_display_dump_quiesce(void);

static vm_offset_t mtk_btn_gpio_va;
static vm_offset_t mtk_toprgu_va;
static volatile uint32_t mtk_toprgu_reset_stage;
static volatile bool mtk_btn_stop;
static bool mtk_btn_started;

static void
mtk_toprgu_busy_spin_ms(uint32_t ms)
{
	uint64_t frq = 0, start = 0, ticks = 0;

	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frq));
	__asm__ volatile ("isb; mrs %0, cntpct_el0" : "=r" (start));
	if (frq >= 1000ULL && frq <= 0xffffffffULL) {
		ticks = (frq * (uint64_t)ms) / 1000ULL;
		for (uint32_t guard = 0u; guard < 0x10000000u; guard++) {
			uint64_t now = 0;
			__asm__ volatile ("mrs %0, cntpct_el0" : "=r" (now));
			if ((now - start) >= ticks) {
				break;
			}
			__asm__ volatile ("yield" ::: "memory");
		}
	} else {
		spin_us(ms * 1000u);
	}
}

static void
mtk_toprgu_probe_init(void)
{
	vm_offset_t va;
	uint32_t wdt_mode, wdt_len;

	if (mtk_toprgu_va != 0) {
		return;
	}
	va = ml_io_map((vm_offset_t)MTK_TOPRGU_PA, (vm_size_t)MTK_TOPRGU_SIZE);
	if (va == 0) {
		hakios_say("mtk-toprgu: ml_io_map(0x%llx) failed; warm-reset/watchdog disabled\n",
		    MTK_TOPRGU_PA);
		return;
	}
	wdt_mode = rd(va + MTK_WDT_MODE);
	wdt_len  = rd(va + MTK_WDT_LENGTH);
	/*
	 * Verify real MT6897 TOPRGU silicon (reject QEMU unmapped 0xffffffff or RAZ 0x00000000).
	 * On MT6897, WDT_MODE[31:24] is write-only key (reads 0x00) and WDT_LENGTH[31:16] reads 0x0000.
	 */
	if (wdt_mode != 0xffffffffu && wdt_len != 0xffffffffu &&
	    (wdt_mode & 0xff000000u) == 0u &&
	    (wdt_len & 0xffff0000u) == 0u &&
	    (wdt_mode != 0u || wdt_len != 0u)) {
		mtk_toprgu_va = va;
		__asm__ volatile ("dsb sy" ::: "memory");
		hakios_say("mtk-toprgu: MT6897 TOPRGU ready at 0x%llx (mode=0x%08x len=0x%08x)\n",
		    MTK_TOPRGU_PA, (unsigned int)wdt_mode, (unsigned int)wdt_len);
	} else {
		mtk_toprgu_va = 0;
		hakios_say("mtk-toprgu: TOPRGU absent/emulated (mode=0x%08x len=0x%08x); warm-reset/watchdog disabled\n",
		    (unsigned int)wdt_mode, (unsigned int)wdt_len);
	}
}

bool
hakios_mtk_toprgu_available(void)
{
	return mtk_toprgu_va != 0;
}

void
hakios_mtk_toprgu_arm_watchdog(uint32_t seconds, const char *why)
{
	uint32_t mode;
	uint32_t secs = seconds;

	if (mtk_toprgu_va == 0) {
		return;
	}
	if (secs < 2u) {
		secs = 2u;
	} else if (secs > 30u) {
		secs = 30u;
	}
	hakios_say("mtk-toprgu: arming %u s reset-only hardware watchdog (%s)\n",
	    (unsigned int)secs, why ? why : "unnamed");
	__asm__ volatile ("dsb sy" ::: "memory");

	wr(mtk_toprgu_va + MTK_WDT_LENGTH, ((secs & 0x1fu) << 11) | MTK_WDT_LENGTH_KEY);
	wr(mtk_toprgu_va + MTK_WDT_RESTART, MTK_WDT_RESTART_KEY);
	mode = rd(mtk_toprgu_va + MTK_WDT_MODE);
	wr(mtk_toprgu_va + MTK_WDT_MODE,
	    MTK_WDT_MODE_KEY | ((mode & 0x00ffffffu) & ~MTK_WDT_MODE_CLEAR_IRQ_DUAL) | MTK_WDT_MODE_EN);
	wr(mtk_toprgu_va + MTK_WDT_RESTART, MTK_WDT_RESTART_KEY);
	__asm__ volatile ("dsb sy" ::: "memory");
}

void
hakios_mtk_toprgu_disarm_watchdog(const char *why)
{
	uint32_t mode;

	if (mtk_toprgu_va == 0) {
		return;
	}
	mode = rd(mtk_toprgu_va + MTK_WDT_MODE);
	wr(mtk_toprgu_va + MTK_WDT_MODE,
	    MTK_WDT_MODE_KEY | ((mode & 0x00ffffffu) & ~MTK_WDT_MODE_EN));
	__asm__ volatile ("dsb sy" ::: "memory");
	hakios_say("mtk-toprgu: disarmed hardware watchdog (%s)\n", why ? why : "unnamed");
}

static void
mtk_toprgu_warm_reset_impl(const char *why, uint32_t settle_ms)
{
	uint32_t mode;

	if (mtk_toprgu_va == 0) {
		return;
	}

	if (mtk_toprgu_reset_stage == 0u) {
		mtk_toprgu_reset_stage = 1u;
		__asm__ volatile ("dsb sy" ::: "memory");
		ramoops_console_line("\nmtk-toprgu: warm reset requested (");
		ramoops_console_line(why ? why : "unknown");
		ramoops_console_line(") -> quiescing & preserving ramoops\n");
		hakios_mtk_ufs_quiesce();
		hakios_mtk_ft3683_quiesce();
		hakios_mtk_mali_csf_quiesce();
		hakios_mtk_wifi_quiesce();
		mtk_cpufreq_dump_quiesce();
		hakios_display_dump_quiesce();
	}

	mtk_toprgu_reset_stage = 2u;
	(void)ml_set_interrupts_enabled(FALSE);
	__asm__ volatile ("dsb sy" ::: "memory");

	if (settle_ms > 0u) {
		mtk_toprgu_busy_spin_ms(settle_ms);
	}
	ramoops_console_line("mtk-toprgu: firing WDT_LENGTH=2s + WDT_MODE_EN + WDT_SWRST=0x1209\n");
	__asm__ volatile ("dsb sy" ::: "memory");

	/* Arm 2 s reset-only TOPRGU fallback (DRAM self-refresh kept alive) then trigger SWRST=0x1209. */
	mode = rd(mtk_toprgu_va + MTK_WDT_MODE);
	wr(mtk_toprgu_va + MTK_WDT_LENGTH, (2u << 11) | MTK_WDT_LENGTH_KEY);
	wr(mtk_toprgu_va + MTK_WDT_MODE,
	    MTK_WDT_MODE_KEY | ((mode & 0x00ffffffu) & ~MTK_WDT_MODE_CLEAR_IRQ_DUAL) | MTK_WDT_MODE_EN);
	wr(mtk_toprgu_va + MTK_WDT_RESTART, MTK_WDT_RESTART_KEY);
	__asm__ volatile ("dsb sy" ::: "memory");
	for (;;) {
		wr(mtk_toprgu_va + MTK_WDT_SWRST, MTK_WDT_SWRST_KEY);
		__asm__ volatile ("dsb sy" ::: "memory");
		mtk_toprgu_busy_spin_ms(5u);
	}
}

void
hakios_mtk_toprgu_warm_reset_now(const char *why)
{
	/* On QEMU or non-degas (mtk_toprgu_va == 0), returns immediately without touching MMIO. */
	mtk_toprgu_warm_reset_impl(why, 2000u);
}

static void __attribute__((noreturn))
mtk_trigger_toprgu_warm_reset(void)
{
	hakios_say("mtk-buttons: VolUp+VolDown held 3s -> triggering TOPRGU warm reset (ramoops preserved)\n");
	mtk_toprgu_warm_reset_impl("VolUp+VolDown 3s combo", 200u);
	for (;;) {
		__asm__ volatile ("wfi");
	}
}

static void
mtk_button_update(struct mtk_button_state *b, bool raw_pressed)
{
	if (raw_pressed == b->last_raw) {
		if (b->stable_count < MTK_BTN_DEBOUNCE_SAMPLES) {
			b->stable_count++;
		}
	} else {
		b->last_raw = raw_pressed;
		b->stable_count = 1u;
		return;
	}

	if (b->stable_count < MTK_BTN_DEBOUNCE_SAMPLES) {
		return;
	}

	if (!b->live) {
		if (!raw_pressed) {
			b->live = true;
			hakios_say("mtk-buttons: %s released after boot, now active\n", b->name);
		}
		return;
	}

	if (raw_pressed == b->down) {
		return;
	}

	b->down = raw_pressed;
	if (raw_pressed) {
		b->pressed_at = now_us();
		b->presses++;
		hakios_say("mtk-buttons: %s PRESSED (#%u)\n", b->name, b->presses);
	} else {
		uint64_t held_ms = (now_us() - b->pressed_at) / 1000ULL;
		hakios_say("mtk-buttons: %s released (held %llu ms)\n", b->name, held_ms);
	}
	hakios_touch_post(raw_pressed ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, b->code, 0u, 0u);
}

static void
mtk_button_force_release(struct mtk_button_state *b, const char *why)
{
	if (!b->down) {
		return;
	}
	b->down = false;
	b->last_raw = false;
	b->stable_count = 0u;
	hakios_say("mtk-buttons: %s released (%s)\n", b->name, why);
	hakios_touch_post(HAKIOS_BUTTON_UP, b->code, 0u, 0u);
}

static void
mtk_buttons_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint8_t pmic_val = 0xffu;
	uint32_t din1;
	uint32_t pmic_unread = 0u;
	uint32_t combo_ticks = 0u;
	uint64_t pmic_reads = 0ULL, pmic_failed = 0ULL;
	bool pmic_ok = false;
	int err;

	thread_set_thread_name(current_thread(), "mtk-buttons");

	err = mtk_pmif_init();
	if (err == 0) {
		err = mtk_pmif_read_byte(MTK_PMIF_SID_MT6363, MT6363_REG_KEY_STATUS, &pmic_val);
	}
	if (err == 0) {
		pmic_ok = true;
		btn_power.last_raw    = (pmic_val & MT6363_KEY_PWRKEY_BIT) == 0u;
		btn_vol_down.last_raw = (pmic_val & MT6363_KEY_HOMEKEY_VOLDN_BIT) == 0u;
		btn_power.live        = !btn_power.last_raw;
		btn_vol_down.live     = !btn_vol_down.last_raw;
	} else {
		hakios_say("mtk-buttons: MT6363 SID4[0x1e] initial read failed (err=%d); Power/VolDown disabled\n", err);
	}

	din1 = rd(mtk_btn_gpio_va + MTK_GPIO_DIN1_OFFSET);
	btn_vol_up.last_raw = (din1 & MTK_GPIO_VOL_UP_BIT) == 0u;
	btn_vol_up.live     = !btn_vol_up.last_raw;

	hakios_say("mtk-buttons: polling at ~60 Hz (power=%s voldown=%s volup=gpio32, init pmic=0x%02x din1=0x%08x)\n",
	    pmic_ok ? "mt6363" : "off", pmic_ok ? "mt6363" : "off", pmic_val, din1);

	while (!mtk_btn_stop) {
		if (pmic_ok) {
			pmic_reads++;
			err = mtk_pmif_read_byte(MTK_PMIF_SID_MT6363, MT6363_REG_KEY_STATUS, &pmic_val);
			if (err == 0) {
				pmic_unread = 0u;
				mtk_button_update(&btn_power, (pmic_val & MT6363_KEY_PWRKEY_BIT) == 0u);
				mtk_button_update(&btn_vol_down, (pmic_val & MT6363_KEY_HOMEKEY_VOLDN_BIT) == 0u);
			} else {
				pmic_failed++;
				if (pmic_unread < MTK_BTN_UNREAD_RELEASE) {
					pmic_unread++;
				}
				if (pmic_unread >= MTK_BTN_UNREAD_RELEASE) {
					mtk_button_force_release(&btn_power, "PMIC unread");
					mtk_button_force_release(&btn_vol_down, "PMIC unread");
				}
				if (pmic_failed >= MTK_BTN_MAX_FAIL_BASE && pmic_failed * 2ULL > pmic_reads) {
					hakios_say("mtk-buttons: PMIC read failure threshold reached (%llu/%llu); disabling PMIC keys\n",
					    pmic_failed, pmic_reads);
					mtk_button_force_release(&btn_power, "PMIC disabled");
					mtk_button_force_release(&btn_vol_down, "PMIC disabled");
					pmic_ok = false;
				}
			}
		}

		din1 = rd(mtk_btn_gpio_va + MTK_GPIO_DIN1_OFFSET);
		mtk_button_update(&btn_vol_up, (din1 & MTK_GPIO_VOL_UP_BIT) == 0u);

		if (btn_vol_up.down && btn_vol_down.down) {
			combo_ticks++;
			if (combo_ticks >= MTK_BTN_RESET_COMBO_TICKS) {
				mtk_trigger_toprgu_warm_reset();
			}
		} else {
			combo_ticks = 0u;
		}

		sleep_ms(MTK_BTN_POLL_MS);
	}

	mtk_button_force_release(&btn_power, "quiesce");
	mtk_button_force_release(&btn_vol_down, "quiesce");
	mtk_button_force_release(&btn_vol_up, "quiesce");
	thread_terminate(current_thread());
}

void
hakios_mtk_buttons_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enabled = 1u;
	thread_t thread = THREAD_NULL;

	if (board == NULL || strcmp(board->name, "degas-mt6897") != 0) {
		return;
	}
	/* Map & validate MT6897 TOPRGU eagerly even if mtk_buttons=0 so panic auto-reset + Mali WDT work. */
	mtk_toprgu_probe_init();

	(void)PE_parse_boot_argn("mtk_buttons", &enabled, sizeof(enabled));
	if (enabled == 0u) {
		hakios_say("mtk-buttons: disabled by boot-arg mtk_buttons=0\n");
		return;
	}

	mtk_btn_gpio_va = ml_io_map((vm_offset_t)MTK_GPIO_PA, (vm_size_t)MTK_GPIO_SIZE);
	if (mtk_btn_gpio_va == 0) {
		hakios_say("mtk-buttons: ml_io_map(GPIO 0x%llx) failed\n", MTK_GPIO_PA);
		return;
	}

	mtk_btn_stop = false;
	if (kernel_thread_start(mtk_buttons_thread, NULL, &thread) != KERN_SUCCESS) {
		hakios_say("mtk-buttons: kernel_thread_start failed\n");
		return;
	}
	thread_deallocate(thread);
	mtk_btn_started = true;
}

void
hakios_mtk_buttons_quiesce(void)
{
	if (!mtk_btn_started) {
		return;
	}
	mtk_btn_stop = true;
}
