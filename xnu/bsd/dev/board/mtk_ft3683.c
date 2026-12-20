/*
 * FocalTech FT3683 touchscreen driver over MT6897 SPI2 FIFO for HakiOS (Xiaomi 14T / degas).
 *
 * Ported verbatim from verified hardware sequences in:
 *   - Mu degasPkg/Drivers/CheckpointDxe/{TouchPower.h,TouchSpi.h}
 *   - Mu diagnostic/degas/touch/{mtk_spi_fifo.h,fts_protocol.h,fts_contact.h}
 *   - Linux drivers/input/touchscreen/degas-ft3683.c
 *
 * Hardware resources:
 *   - SPI2 FIFO:   0x11012000 (1 MHz SCK from 26 MHz parent, mode 0, CS0, <= 32 B FIFO)
 *   - Clocks:      topckgen 0x10000000 (+0x130/+0x134/+0x138/+0x00c), peri 0x11036000 (+0x10/+0x24/+0x28)
 *   - GPIOs:       0x10005000 (GPIO 9 IRQ active-low, GPIO 60 reset, GPIO 73 AVDD, SPI2 LK pinmux)
 *   - PMIC VTP:    MT6368 SID 5 reg 0x1c87 (via shared mtk_pmif.h; never writes selector/trim)
 *
 * Gated on board "degas-mt6897" and boot-arg mtk_touch=1 (default 0).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>

#define HAKIOS_MMIO_SYNC
#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_ft3683.h"
#include "mtk_pmif.h"
#include "time.h"

#define FTS_SPI_TIMEOUT_US          20000u
#define FTS_POLL_ACTIVE_MS          8u
#define FTS_POLL_IDLE_MS            16u
#define FTS_LIFT_TIMEOUT_US         120000ULL       /* 120 ms lift guard matching degas-ft3683.c */

static const uint32_t fts_saved_spi_offsets[] = {
	MTK_SPI_CFG0,
	MTK_SPI_CFG1,
	MTK_SPI_PAD_SEL,
	MTK_SPI_CFG2,
	MTK_SPI_CFG3,
};

struct fts_slot_state {
	bool down;
	bool seen;
	uint32_t x;
	uint32_t y;
};

static vm_offset_t fts_topck_va;
static vm_offset_t fts_gpio_va;
static vm_offset_t fts_spi_va;
static vm_offset_t fts_peri_va;

static uint32_t fts_saved_spi[sizeof(fts_saved_spi_offsets) / sizeof(fts_saved_spi_offsets[0])];
static uint32_t fts_saved_cmd;
static uint32_t fts_saved_mux;
static uint32_t fts_saved_gate;
static uint8_t  fts_saved_vtp;

static bool fts_power_owned;
static bool fts_clocks_owned;
static bool fts_spi_owned;
static bool fts_raw_mode_changed;
static bool fts_started;
static volatile bool fts_stop;
static volatile bool fts_restored;

static struct fts_slot_state fts_slots[FTS_MAX_FINGERS];
static uint64_t fts_last_contact_us;

static void
fts_delay_us(uint32_t us, bool spin)
{
	if (spin) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

static int
fts_gpio_set(uint32_t dout_off, uint32_t bit, bool high)
{
	wr(fts_gpio_va + dout_off + (high ? 4u : 8u), bit);
	if (((rd(fts_gpio_va + dout_off) & bit) != 0u) != high) {
		return EIO;
	}
	return 0;
}

static void
fts_clock_select(uint32_t mux, bool gated)
{
	wr(fts_peri_va + MTK_PERI_CG_SET, MTK_CLK_SPI2_GATE);
	wr(fts_topck_va + MTK_TOPCK_CLK_CFG15_CLR, MTK_CLK_SPI2_FIELD);
	if (mux != 0u) {
		wr(fts_topck_va + MTK_TOPCK_CLK_CFG15_SET, mux & MTK_CLK_SPI2_FIELD);
	}
	wr(fts_topck_va + MTK_TOPCK_CLK_UPDATE, MTK_CLK_SPI2_UPDATE);
	spin_us(10u);
	if (!gated) {
		wr(fts_peri_va + MTK_PERI_CG_CLR, MTK_CLK_SPI2_GATE);
	}
	spin_us(10u);
}

/* Bounded single-packet 32-byte FIFO transfer (mtk_spi_fifo.h + degas-ft3683.c). */
static int
fts_spi_fifo_once(const uint8_t *tx, uint8_t *rx, size_t len, bool spin)
{
	uint8_t words[MTK_SPI_FIFO_BYTES];
	uint32_t cmd, cfg, status = 0u;
	uint32_t elapsed;

	if (tx == NULL || rx == NULL || len == 0u || len > MTK_SPI_FIFO_BYTES) {
		return EINVAL;
	}

	bzero(words, sizeof(words));
	memcpy(words, tx, len);

	/* Assert CS_POL before ACT (MT6897 sw_cs) */
	cmd = MTK_SPI_BASE_CMD | MTK_SPI_CMD_CS_POL;
	wr(fts_spi_va + MTK_SPI_CMD, cmd);

	/* Verify clean FIFO mode (no DMA, interrupts, pause, pending ops, endian swap, CPHA/CPOL) */
	{
		uint32_t cur = rd(fts_spi_va + MTK_SPI_CMD);

		if ((cur & (7u | (1u << 4) | (3u << 8) | (3u << 10) | (15u << 14))) != 0u ||
		    (cur & (3u << 12)) != (3u << 12)) {
			wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_BASE_CMD);
			return EBUSY;
		}
	}

	(void)rd(fts_spi_va + MTK_SPI_STATUS0);
	cfg = (rd(fts_spi_va + MTK_SPI_CFG1) & 0xffu) | ((uint32_t)(len - 1u) << 16);
	wr(fts_spi_va + MTK_SPI_CFG1, cfg);

	for (size_t i = 0; i < len; i += 4u) {
		uint32_t w = (uint32_t)words[i] |
		    ((uint32_t)words[i + 1u] << 8) |
		    ((uint32_t)words[i + 2u] << 16) |
		    ((uint32_t)words[i + 3u] << 24);
		wr(fts_spi_va + MTK_SPI_TX_DATA, w);
	}

	hakios_barrier();
	wr(fts_spi_va + MTK_SPI_CMD, cmd | MTK_SPI_CMD_ACT);

	for (elapsed = 0u; elapsed < FTS_SPI_TIMEOUT_US; elapsed++) {
		status = rd(fts_spi_va + MTK_SPI_STATUS1);
		if (status != 0u) {
			break;
		}
		spin_us(1u);
	}

	if (status != 0u) {
		(void)rd(fts_spi_va + MTK_SPI_STATUS0);
		hakios_barrier();
		for (size_t i = 0; i < len; i += 4u) {
			uint32_t w = rd(fts_spi_va + MTK_SPI_RX_DATA);
			words[i]      = (uint8_t)(w & 0xffu);
			words[i + 1u] = (uint8_t)((w >> 8) & 0xffu);
			words[i + 2u] = (uint8_t)((w >> 16) & 0xffu);
			words[i + 3u] = (uint8_t)((w >> 24) & 0xffu);
		}
		memcpy(rx, words, len);
	}

	/* Deassert CS and reset FIFO engine between messages (mirroring set_cs(true)) */
	wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_BASE_CMD);
	wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_BASE_CMD | MTK_SPI_CMD_RESET);
	wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_BASE_CMD);
	fts_delay_us(150u, spin);

	return (status != 0u) ? 0 : ETIMEDOUT;
}

static int
fts_read_reg(uint8_t reg, uint8_t *out, size_t count, bool spin)
{
	uint8_t tx[MTK_SPI_FIFO_BYTES];
	uint8_t rx[MTK_SPI_FIFO_BYTES];
	size_t frame_len;
	int err;

	frame_len = mtk_ft3683_build_read_frame(reg, count, tx, sizeof(tx));
	if (frame_len == 0u || frame_len > MTK_SPI_FIFO_BYTES) {
		return EINVAL;
	}
	bzero(rx, sizeof(rx));
	err = fts_spi_fifo_once(tx, rx, frame_len, spin);
	if (err != 0) {
		return err;
	}
	if (!mtk_ft3683_parse_read_reply(rx, frame_len, count, out, count)) {
		return EIO;
	}
	return 0;
}

/* Single-register raw-mode toggle (reg 0x9e = 0x00 or 0x41) with verified readback. */
static int
fts_write_raw_mode(uint8_t mode, bool spin)
{
	uint8_t tx[8] = { FTS_REG_RAW_MODE, 0u, 0u, 1u, 0u, 0u, 0u, mode };
	uint8_t rx[8];
	uint8_t actual = 0xffu;
	int err;

	if (mode != 0u && mode != FTS_RAW_MODE_ENABLED) {
		return EINVAL;
	}
	bzero(rx, sizeof(rx));
	err = fts_spi_fifo_once(tx, rx, sizeof(tx), spin);
	if (err != 0 || (rx[3] & FTS_SPI_READ_CRC) != 0u) {
		return err != 0 ? err : EIO;
	}
	fts_delay_us(1000u, spin);
	err = fts_read_reg(FTS_REG_RAW_MODE, &actual, 1u, spin);
	if (err != 0) {
		return err;
	}
	return (actual == mode) ? 0 : EIO;
}

static void
fts_release_all_fingers(void)
{
	for (uint32_t i = 0; i < FTS_MAX_FINGERS; i++) {
		if (fts_slots[i].down) {
			fts_slots[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, fts_slots[i].x, fts_slots[i].y);
		}
	}
}

static bool
fts_any_finger_down(void)
{
	for (uint32_t i = 0; i < FTS_MAX_FINGERS; i++) {
		if (fts_slots[i].down) {
			return true;
		}
	}
	return false;
}

static void
fts_restore_hw(bool spin)
{
	if (fts_restored) {
		return;
	}
	fts_restored = true;

	if (fts_raw_mode_changed && fts_spi_owned) {
		(void)fts_write_raw_mode(FTS_RAW_MODE_ENABLED, spin);
		fts_raw_mode_changed = false;
	}
	if (fts_spi_owned) {
		wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_CMD_RESET);
		wr(fts_spi_va + MTK_SPI_CMD, 0u);
		for (size_t i = 0; i < sizeof(fts_saved_spi_offsets) / sizeof(fts_saved_spi_offsets[0]); i++) {
			wr(fts_spi_va + fts_saved_spi_offsets[i], fts_saved_spi[i]);
		}
		wr(fts_spi_va + MTK_SPI_CMD, fts_saved_cmd);
		(void)rd(fts_spi_va + MTK_SPI_CMD);
		fts_spi_owned = false;
	}
	if (fts_clocks_owned) {
		fts_clock_select(fts_saved_mux, fts_saved_gate != 0u);
		fts_clocks_owned = false;
	}
	if (fts_power_owned) {
		(void)fts_gpio_set(MTK_GPIO_DOUT1, MTK_GPIO_BIT_RESET, false);
		fts_delay_us(2100u, spin);
		(void)fts_gpio_set(MTK_GPIO_DOUT2, MTK_GPIO_BIT_AVDD, false);
		fts_delay_us(1000u, spin);
		(void)mtk_pmif_vtp_set_enable((fts_saved_vtp & 1u) != 0u);
		fts_power_owned = false;
	}
}

static int
fts_check_lk_pins(void)
{
	if ((rd(fts_gpio_va + MTK_GPIO_MODE7) & 0x000f0000u) != 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_MODE9) & 0x000000f0u) != 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_DIR1) & MTK_GPIO_BIT_RESET) == 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_DIR2) & MTK_GPIO_BIT_AVDD) == 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_DOUT1) & MTK_GPIO_BIT_RESET) != 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_DOUT2) & MTK_GPIO_BIT_AVDD) != 0u ||
	    (rd(fts_gpio_va + MTK_GPIO_MODE1) & MTK_GPIO_SPI2_MUX_MASK) != MTK_GPIO_SPI2_MUX_VAL) {
		hakios_say("mtk-ft3683: unexpected LK GPIO state (m1=0x%08x m7=0x%08x m9=0x%08x d1=0x%08x d2=0x%08x o1=0x%08x o2=0x%08x)\n",
		    rd(fts_gpio_va + MTK_GPIO_MODE1), rd(fts_gpio_va + MTK_GPIO_MODE7),
		    rd(fts_gpio_va + MTK_GPIO_MODE9), rd(fts_gpio_va + MTK_GPIO_DIR1),
		    rd(fts_gpio_va + MTK_GPIO_DIR2), rd(fts_gpio_va + MTK_GPIO_DOUT1),
		    rd(fts_gpio_va + MTK_GPIO_DOUT2));
		return ENODEV;
	}
	return 0;
}

static int
fts_power_on(void)
{
	uint8_t sel = 0u, trim = 0u;
	int err;

	err = mtk_pmif_init();
	if (err != 0) {
		return err;
	}
	err = mtk_pmif_read_byte(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_SELECTOR, &sel);
	if (err == 0) {
		err = mtk_pmif_read_byte(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_TRIM, &trim);
	}
	if (err != 0) {
		return err;
	}
	/* Never touch selector/trim; verify LK left VTP at 1.8V (selector 4, trim 0). */
	if ((sel & 0x0fu) != 4u || (trim & 0x0fu) != 0u) {
		hakios_say("mtk-ft3683: unexpected MT6368 VTP setup sel=0x%02x trim=0x%02x\n", sel, trim);
		return ENODEV;
	}
	err = mtk_pmif_read_byte(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, &fts_saved_vtp);
	if (err != 0) {
		return err;
	}

	fts_power_owned = true;
	sleep_us(2100u);
	err = mtk_pmif_vtp_set_enable(true);
	if (err != 0) {
		return err;
	}
	sleep_us(1000u);
	err = fts_gpio_set(MTK_GPIO_DOUT2, MTK_GPIO_BIT_AVDD, true);
	if (err != 0) {
		return err;
	}
	sleep_us(510u);
	err = fts_gpio_set(MTK_GPIO_DOUT1, MTK_GPIO_BIT_RESET, true);
	if (err != 0) {
		return err;
	}
	sleep_ms(100u);
	return 0;
}

static int
fts_spi_on(void)
{
	fts_saved_mux  = rd(fts_topck_va + MTK_TOPCK_CLK_CFG15) & MTK_CLK_SPI2_FIELD;
	fts_saved_gate = rd(fts_peri_va + MTK_PERI_CG_STA) & MTK_CLK_SPI2_GATE;
	fts_clocks_owned = true;

	fts_clock_select(0u, false);
	if ((rd(fts_topck_va + MTK_TOPCK_CLK_CFG15) & MTK_CLK_SPI2_FIELD) != 0u ||
	    (rd(fts_peri_va + MTK_PERI_CG_STA) & MTK_CLK_SPI2_GATE) != 0u) {
		hakios_say("mtk-ft3683: SPI2 clock enable readback failed\n");
		return EIO;
	}

	fts_saved_cmd = rd(fts_spi_va + MTK_SPI_CMD);
	/* Never reset a DMA-enabled or already active SPI host */
	if ((fts_saved_cmd & (MTK_SPI_CMD_DMA_MASK | MTK_SPI_CMD_ACT |
	    MTK_SPI_CMD_RESUME | MTK_SPI_CMD_RESET)) != 0u) {
		hakios_say("mtk-ft3683: SPI2 controller busy/DMA active (cmd=0x%08x)\n", fts_saved_cmd);
		return EBUSY;
	}
	for (size_t i = 0; i < sizeof(fts_saved_spi_offsets) / sizeof(fts_saved_spi_offsets[0]); i++) {
		fts_saved_spi[i] = rd(fts_spi_va + fts_saved_spi_offsets[i]);
	}
	fts_spi_owned = true;

	wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_CMD_RESET);
	wr(fts_spi_va + MTK_SPI_CMD, 0u);
	/* 26 MHz / (13 + 13) = 1 MHz SCK, single-packet FIFO mode 0 */
	wr(fts_spi_va + MTK_SPI_CFG0, 0x000c000cu);
	wr(fts_spi_va + MTK_SPI_CFG1, 12u);
	wr(fts_spi_va + MTK_SPI_PAD_SEL, 0u);
	wr(fts_spi_va + MTK_SPI_CFG2, 0x000c000cu);
	wr(fts_spi_va + MTK_SPI_CFG3, 0u);
	wr(fts_spi_va + MTK_SPI_CMD, MTK_SPI_BASE_CMD);
	(void)rd(fts_spi_va + MTK_SPI_STATUS0);
	return 0;
}

static int
fts_read_id_retry(uint8_t reg, uint8_t *val)
{
	int err = EIO;

	for (unsigned attempt = 0; attempt < 5u; attempt++) {
		err = fts_read_reg(reg, val, 1u, false);
		if (err == 0 || err == ETIMEDOUT) {
			return err;
		}
		sleep_ms(200u);
	}
	return err;
}

static void
fts_dispatch_report(const struct mtk_ft3683_report *rep)
{
	static uint32_t logged_events;
	bool saw_active = false;

	for (uint32_t i = 0; i < FTS_MAX_FINGERS; i++) {
		fts_slots[i].seen = false;
	}

	for (uint8_t i = 0; i < rep->count; i++) {
		const struct mtk_ft3683_contact *c = &rep->contacts[i];
		struct fts_slot_state *slot = &fts_slots[c->id];
		uint32_t nx = mtk_ft3683_norm_x(c->x);
		uint32_t ny = mtk_ft3683_norm_y(c->y);

		slot->seen = true;
		if (c->event == FTS_EVENT_UP) {
			if (slot->down) {
				slot->down = false;
				hakios_touch_post(HAKIOS_TOUCH_UP, c->id, slot->x, slot->y);
			}
		} else {
			saw_active = true;
			if (!slot->down) {
				slot->down = true;
				slot->x = nx;
				slot->y = ny;
				hakios_touch_post(HAKIOS_TOUCH_DOWN, c->id, nx, ny);
				if (logged_events < 5u) {
					logged_events++;
					hakios_say("mtk-ft3683: finger %u down raw=(%u,%u) norm=(%u,%u)\n",
					    c->id, c->x, c->y, nx, ny);
				}
			} else if (slot->x != nx || slot->y != ny) {
				slot->x = nx;
				slot->y = ny;
				hakios_touch_post(HAKIOS_TOUCH_MOVE, c->id, nx, ny);
			}
		}
	}

	if (!rep->truncated) {
		for (uint32_t i = 0; i < FTS_MAX_FINGERS; i++) {
			if (fts_slots[i].down && !fts_slots[i].seen) {
				fts_slots[i].down = false;
				hakios_touch_post(HAKIOS_TOUCH_UP, i, fts_slots[i].x, fts_slots[i].y);
			}
		}
	}

	if (saw_active) {
		fts_last_contact_us = now_us();
	}
}

static void
fts_poll_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint8_t id_h = 0u, id_l = 0u, raw_mode = 0xffu;
	uint8_t payload[FTS_REPORT_PAYLOAD_BYTES];
	struct mtk_ft3683_report rep;
	int err;

	thread_set_thread_name(current_thread(), "mtk-ft3683");

	err = fts_check_lk_pins();
	if (err != 0) {
		goto fail;
	}
	err = fts_power_on();
	if (err != 0) {
		hakios_say("mtk-ft3683: power-on failed (err=%d)\n", err);
		goto fail;
	}
	err = fts_spi_on();
	if (err != 0) {
		hakios_say("mtk-ft3683: SPI2 setup failed (err=%d)\n", err);
		goto fail;
	}

	err = fts_read_id_retry(FTS_REG_CHIP_ID_H, &id_h);
	if (err == 0) {
		err = fts_read_id_retry(FTS_REG_CHIP_ID_L, &id_l);
	}
	if (err != 0 || id_h != FTS_CHIP_ID_H_EXPECTED || id_l != FTS_CHIP_ID_L_EXPECTED) {
		hakios_say("mtk-ft3683: chip ID mismatch/read error (id=%02x%02x err=%d)\n",
		    id_h, id_l, err);
		goto fail;
	}

	err = fts_read_reg(FTS_REG_RAW_MODE, &raw_mode, 1u, false);
	if (err != 0 || (raw_mode != 0u && raw_mode != FTS_RAW_MODE_ENABLED)) {
		hakios_say("mtk-ft3683: raw-mode reg 0x9e invalid (val=0x%02x err=%d)\n", raw_mode, err);
		goto fail;
	}
	if (raw_mode == FTS_RAW_MODE_ENABLED) {
		fts_raw_mode_changed = true;
		err = fts_write_raw_mode(0u, false);
		if (err != 0) {
			hakios_say("mtk-ft3683: failed to switch to contact mode (err=%d)\n", err);
			goto fail;
		}
	}

	hakios_say("mtk-ft3683: FT3683 (ID 0x%02x%02x) ready over SPI2 FIFO (1-2 fingers, %uB frame)\n",
	    id_h, id_l, FTS_REPORT_FRAME_BYTES);

	while (!fts_stop) {
		bool irq_low = (rd(fts_gpio_va + MTK_GPIO_DIN0) & MTK_GPIO_BIT_IRQ) == 0u;
		bool active  = fts_any_finger_down();

		if (irq_low || active) {
			if (fts_read_reg(FTS_REG_REPORT, payload, sizeof(payload), false) == 0 &&
			    mtk_ft3683_decode_report2(payload, sizeof(payload), &rep)) {
				fts_dispatch_report(&rep);
			} else if (active && (now_us() - fts_last_contact_us) >= FTS_LIFT_TIMEOUT_US) {
				fts_release_all_fingers();
			}
			sleep_ms(FTS_POLL_ACTIVE_MS);
		} else {
			/* Gentle background poll so pulsed/missed IRQs still deliver touches cleanly */
			if (fts_read_reg(FTS_REG_REPORT, payload, sizeof(payload), false) == 0 &&
			    mtk_ft3683_decode_report2(payload, sizeof(payload), &rep)) {
				fts_dispatch_report(&rep);
			}
			sleep_ms(FTS_POLL_IDLE_MS);
		}
	}

	fts_release_all_fingers();
fail:
	fts_restore_hw(false);
	thread_terminate(current_thread());
}

void
hakios_mtk_ft3683_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enabled = 0u;
	thread_t thread = THREAD_NULL;

	if (!PE_parse_boot_argn("mtk_touch", &enabled, sizeof(enabled)) || enabled == 0u) {
		return;
	}
	if (board == NULL || strcmp(board->name, "degas-mt6897") != 0) {
		return;
	}

	fts_topck_va = ml_io_map((vm_offset_t)MTK_FT3683_TOPCK_PA, (vm_size_t)MTK_FT3683_MMIO_SIZE);
	fts_gpio_va  = ml_io_map((vm_offset_t)MTK_FT3683_GPIO_PA,  (vm_size_t)MTK_FT3683_MMIO_SIZE);
	fts_spi_va   = ml_io_map((vm_offset_t)MTK_FT3683_SPI2_PA,  (vm_size_t)MTK_FT3683_MMIO_SIZE);
	fts_peri_va  = ml_io_map((vm_offset_t)MTK_FT3683_PERI_PA,  (vm_size_t)MTK_FT3683_MMIO_SIZE);
	if (fts_topck_va == 0 || fts_gpio_va == 0 || fts_spi_va == 0 || fts_peri_va == 0) {
		hakios_say("mtk-ft3683: ml_io_map failed\n");
		return;
	}

	fts_stop     = false;
	fts_restored = false;
	if (kernel_thread_start(fts_poll_thread, NULL, &thread) != KERN_SUCCESS) {
		hakios_say("mtk-ft3683: kernel_thread_start failed\n");
		return;
	}
	thread_deallocate(thread);
	fts_started = true;
}

void
hakios_mtk_ft3683_quiesce(void)
{
	bool spin;

	if (!fts_started) {
		return;
	}
	fts_stop = true;
	spin = !ml_get_interrupts_enabled();
	fts_restore_hw(spin);
}
