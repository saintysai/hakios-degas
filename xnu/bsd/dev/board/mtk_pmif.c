/*
 * MT6897 PMIF SWINF2 SPMI shared helper for HakiOS (Xiaomi 14T / degas).
 *
 * Maps 0x1cc04000 (SWINF2 offsets +0x000, +0x880..+0x8a8) and serializes all
 * SPMI extended-register 1-byte transactions under an XNU mutex so that
 * mtk_buttons.c (MT6363 SID 4) and mtk_ft3683.c (MT6368 SID 5 VTP) never
 * collide on SWINF2.
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>

#define HAKIOS_MMIO_SYNC
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_pmif.h"
#include "time.h"

#define PMIF_POLL_ITERS         1000u
#define PMIF_POLL_STEP_US       10u

static LCK_GRP_DECLARE(mtk_pmif_lck_grp, "hakios-mtk-pmif");
static LCK_MTX_DECLARE(mtk_pmif_lock, &mtk_pmif_lck_grp);

static vm_offset_t pmif_va;
static bool pmif_ready;

static inline uint32_t
pmif_rd(uint32_t off)
{
	return rd(pmif_va + off);
}

static inline void
pmif_wr(uint32_t off, uint32_t val)
{
	wr(pmif_va + off, val);
}

static inline uint32_t
pmif_fsm(void)
{
	return (pmif_rd(MTK_PMIF_SWINF_2_STA) >> MTK_PMIF_SWINF_FSM_SHIFT) & MTK_PMIF_SWINF_FSM_MASK;
}

static bool
pmif_wait_fsm(uint32_t want)
{
	for (uint32_t i = 0; i < PMIF_POLL_ITERS; i++) {
		if (pmif_fsm() == want) {
			return true;
		}
		spin_us(PMIF_POLL_STEP_US);
	}
	return false;
}

/* Caller holds mtk_pmif_lock (or runs in single-CPU interrupt-off quiesce). */
static int
pmif_read_byte_locked(uint8_t sid, uint16_t addr, uint8_t *val)
{
	uint32_t data;

	if (val == NULL || sid > 15u) {
		return EINVAL;
	}
	if (!pmif_ready || pmif_va == 0) {
		return ENODEV;
	}
	if ((pmif_rd(MTK_PMIF_INIT_DONE) & MTK_PMIF_INIT_DONE_BIT) == 0) {
		return EIO;
	}
	/* Never clear or overwrite an in-flight transaction belonging to another agent. */
	if (!pmif_wait_fsm(MTK_PMIF_SWINF_FSM_IDLE)) {
		return ETIMEDOUT;
	}
	pmif_wr(MTK_PMIF_SWINF_2_ACC,
	    MTK_PMIF_CMD_EXT_READL | ((uint32_t)sid << 24) | (uint32_t)addr);
	if (!pmif_wait_fsm(MTK_PMIF_SWINF_FSM_WFVLDCLR)) {
		return ETIMEDOUT;
	}
	data = pmif_rd(MTK_PMIF_SWINF_2_RDATA_31_0) & 0xffu;
	pmif_wr(MTK_PMIF_SWINF_2_VLD_CLR, 1u);
	if (!pmif_wait_fsm(MTK_PMIF_SWINF_FSM_IDLE)) {
		return ETIMEDOUT;
	}
	*val = (uint8_t)data;
	return 0;
}

/* Caller holds mtk_pmif_lock (or runs in single-CPU interrupt-off quiesce). */
static int
pmif_write_byte_locked(uint8_t sid, uint16_t addr, uint8_t val)
{
	if (sid > 15u) {
		return EINVAL;
	}
	if (!pmif_ready || pmif_va == 0) {
		return ENODEV;
	}
	if ((pmif_rd(MTK_PMIF_INIT_DONE) & MTK_PMIF_INIT_DONE_BIT) == 0) {
		return EIO;
	}
	if (!pmif_wait_fsm(MTK_PMIF_SWINF_FSM_IDLE)) {
		return ETIMEDOUT;
	}
	pmif_wr(MTK_PMIF_SWINF_2_WDATA_31_0, (uint32_t)val);
	pmif_wr(MTK_PMIF_SWINF_2_ACC,
	    MTK_PMIF_CMD_EXT_WRITEL | ((uint32_t)sid << 24) | (uint32_t)addr);
	if (!pmif_wait_fsm(MTK_PMIF_SWINF_FSM_IDLE)) {
		return ETIMEDOUT;
	}
	return 0;
}

int
mtk_pmif_init(void)
{
	int err = 0;

	lck_mtx_lock(&mtk_pmif_lock);
	if (pmif_ready) {
		lck_mtx_unlock(&mtk_pmif_lock);
		return 0;
	}
	if (pmif_va == 0) {
		pmif_va = ml_io_map((vm_offset_t)MTK_PMIF_PA, (vm_size_t)MTK_PMIF_SIZE);
		if (pmif_va == 0) {
			hakios_say("mtk-pmif: ml_io_map(0x%llx, 0x%x) failed\n",
			    MTK_PMIF_PA, MTK_PMIF_SIZE);
			lck_mtx_unlock(&mtk_pmif_lock);
			return ENOMEM;
		}
	}
	if ((pmif_rd(MTK_PMIF_INIT_DONE) & MTK_PMIF_INIT_DONE_BIT) == 0) {
		hakios_say("mtk-pmif: INIT_DONE not set (0x%08x)\n", pmif_rd(MTK_PMIF_INIT_DONE));
		err = ENODEV;
	} else {
		pmif_ready = true;
		hakios_say("mtk-pmif: SWINF2 ready at PA 0x%llx (sta=0x%08x)\n",
		    MTK_PMIF_PA, pmif_rd(MTK_PMIF_SWINF_2_STA));
	}
	lck_mtx_unlock(&mtk_pmif_lock);
	return err;
}

int
mtk_pmif_read_byte(uint8_t sid, uint16_t addr, uint8_t *val)
{
	int err;

	if (!pmif_ready) {
		err = mtk_pmif_init();
		if (err != 0) {
			return err;
		}
	}
	if (!ml_get_interrupts_enabled()) {
		return pmif_read_byte_locked(sid, addr, val);
	}
	lck_mtx_lock(&mtk_pmif_lock);
	err = pmif_read_byte_locked(sid, addr, val);
	lck_mtx_unlock(&mtk_pmif_lock);
	return err;
}

int
mtk_pmif_write_byte(uint8_t sid, uint16_t addr, uint8_t val)
{
	int err;

	if (!pmif_ready) {
		err = mtk_pmif_init();
		if (err != 0) {
			return err;
		}
	}
	if (!ml_get_interrupts_enabled()) {
		return pmif_write_byte_locked(sid, addr, val);
	}
	lck_mtx_lock(&mtk_pmif_lock);
	err = pmif_write_byte_locked(sid, addr, val);
	lck_mtx_unlock(&mtk_pmif_lock);
	return err;
}

int
mtk_pmif_write_byte_verified(uint8_t sid, uint16_t addr, uint8_t val)
{
	uint8_t after = 0;
	int err;

	if (!pmif_ready) {
		err = mtk_pmif_init();
		if (err != 0) {
			return err;
		}
	}
	if (!ml_get_interrupts_enabled()) {
		err = pmif_write_byte_locked(sid, addr, val);
		if (err == 0) {
			err = pmif_read_byte_locked(sid, addr, &after);
		}
		if (err == 0 && after != val) {
			err = EIO;
		}
		return err;
	}
	lck_mtx_lock(&mtk_pmif_lock);
	err = pmif_write_byte_locked(sid, addr, val);
	if (err == 0) {
		err = pmif_read_byte_locked(sid, addr, &after);
	}
	if (err == 0 && after != val) {
		err = EIO;
	}
	lck_mtx_unlock(&mtk_pmif_lock);
	return err;
}

int
mtk_pmif_vtp_set_enable(bool enable)
{
	uint8_t before = 0, target, after = 0;
	int err;

	if (!pmif_ready) {
		err = mtk_pmif_init();
		if (err != 0) {
			return err;
		}
	}
	if (!ml_get_interrupts_enabled()) {
		err = pmif_read_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, &before);
		if (err != 0) {
			return err;
		}
		target = (uint8_t)((before & ~1u) | (enable ? 1u : 0u));
		if (before == target) {
			return 0;
		}
		err = pmif_write_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, target);
		if (err == 0) {
			err = pmif_read_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, &after);
		}
		if (err == 0 && after != target) {
			err = EIO;
		}
		return err;
	}

	lck_mtx_lock(&mtk_pmif_lock);
	err = pmif_read_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, &before);
	if (err != 0) {
		lck_mtx_unlock(&mtk_pmif_lock);
		return err;
	}
	target = (uint8_t)((before & ~1u) | (enable ? 1u : 0u));
	if (before == target) {
		lck_mtx_unlock(&mtk_pmif_lock);
		return 0;
	}
	err = pmif_write_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, target);
	if (err == 0) {
		err = pmif_read_byte_locked(MTK_PMIF_SID_MT6368, MT6368_REG_VTP_ENABLE, &after);
	}
	if (err == 0 && after != target) {
		err = EIO;
	}
	lck_mtx_unlock(&mtk_pmif_lock);
	return err;
}
