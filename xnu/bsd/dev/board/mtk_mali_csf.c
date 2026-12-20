/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 1 bring-up driver
 * for HakiOS (Xiaomi 14T / degas).
 *
 * 6-Gate Crash-Safe Bring-Up Sequence (print-before-touch + dsb sy at every boundary):
 *   Gate 1: GPUEB GPR_IPI_MAGIC (0x13c2fd50) liveness check (QEMU-safe abort on 0 / 0xFFFFFFFF),
 *           stale channel-1 RX clear (0x13c62074), and magic echo (preserves warm re-probe).
 *   Gate 2: Map 0x7fe70000 (16 KiB ONLY via ml_io_map Device-nGnRnE; never touches mtk_ufs
 *           hakios_normal_nc_lo/hi), zero 4096 aligned dwords, CMD_INIT_SHARED_MEM(0x7fe70000,
 *           0x4000), validate PWR_CTL (+0x00c4), SHADER_PRESENT (+0x00d0), and 1..70 OPPs.
 *   Gate 3: CMD_POWER_CONTROL(1), lock lowest safe OPP via CMD_COMMIT(target=1, num_opps-1),
 *           verify cur_khz (+0x0044), and check optional thermal SRAM (0x00114180 < 80000 mC).
 *   Gate 4: Map Mali MMIO 0x13000000 (0x20000), read & log all ID/feature/core/MMU/CSF regs,
 *           verify ARCH_MAJOR == 11 (Mali-G615).
 *   Gate 5: Mask & clear GPU/JOB/MMU IRQs, GPU_SOFT_RESET (0x0101), poll RESET_COMPLETED
 *           (BIT(8)) <= 100 ms, GPU_COHERENCY_PROTOCOL = 31 (NONE), L2_PWRON = 1 (<= 20 ms),
 *           L2_PWROFF = 1 (<= 20 ms).
 *   Gate 6: Mandatory dsb sy + CMD_POWER_CONTROL(0) unwind on EVERY exit path after Gate 3.
 *
 * Gated on board "degas-mt6897" and boot-arg mtk_mali (default 0; 1=Phase 1 safe probe;
 * 2=Phase 1 probe + log "Phase 2 MCU boot not enabled yet").
 */

#ifdef MTK_MALI_CSF_HOST_TEST

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mtk_mali_csf.h"

typedef uintptr_t mali_va_t;

static const struct mtk_mali_host_ops *mali_host_ops;

static inline uint32_t
mali_rd32(mali_va_t va)
{
	return mali_host_ops->rd32(va);
}

static inline void
mali_wr32(mali_va_t va, uint32_t val)
{
	mali_host_ops->wr32(va, val);
}

static inline void
mali_dsb(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void
mali_isb(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline mali_va_t
mali_map_io(uint64_t pa, size_t size)
{
	return mali_host_ops->map_io(pa, size);
}

static inline void
mali_delay_us(uint32_t us, bool spin)
{
	if (mali_host_ops->delay_us != NULL) {
		mali_host_ops->delay_us(us, spin);
	}
}

static inline uint64_t
mali_now_us(void)
{
	return mali_host_ops->now_us();
}

static void __attribute__((format(printf, 1, 2)))
mali_log(const char *fmt, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);

	if (mali_host_ops != NULL && mali_host_ops->log_line != NULL) {
		mali_host_ops->log_line(line);
	}
	mali_dsb();
}

static bool
mali_is_degas_board(void)
{
	return mali_host_ops != NULL &&
	       mali_host_ops->board_name != NULL &&
	       strcmp(mali_host_ops->board_name, "degas-mt6897") == 0;
}

static bool
mali_parse_boot_arg(uint32_t *mode_out)
{
	if (mali_host_ops == NULL || !mali_host_ops->boot_arg_present) {
		return false;
	}
	*mode_out = mali_host_ops->boot_arg_mtk_mali;
	return true;
}

#else /* Real XNU kernel mode */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>

#define HAKIOS_MMIO_SYNC
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_buttons.h"
#include "mtk_mali_csf.h"
#include "mtk_mali_csf_selftest.h"
#include "mtk_mali_csffw_blob.h"
#include "mtk_mali_sched.h"
#include "BoardPanthor.h"
#include "time.h"

extern void hakios_accelerator_publish_metal(const char *plugin_name, const char *class_name);
extern void ramoops_console_line(const char *s);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

typedef vm_offset_t mali_va_t;

static inline uint32_t
mali_rd32(mali_va_t va)
{
	return rd(va);
}

static inline void
mali_wr32(mali_va_t va, uint32_t val)
{
	wr(va, val);
}

static inline void
mali_dsb(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
mali_isb(void)
{
	__asm__ volatile ("isb" ::: "memory");
}

static inline mali_va_t
mali_map_io(uint64_t pa, size_t size)
{
	return ml_io_map((vm_offset_t)pa, (vm_size_t)size);
}

static inline void
mali_delay_us(uint32_t us, bool spin)
{
	if (spin || us <= 100u || !ml_get_interrupts_enabled()) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

static inline uint64_t
mali_now_us(void)
{
	return now_us();
}

static void __printflike(1, 2)
mali_log(const char *fmt, ...)
{
	char line[320];
	va_list list;
	bool irq_en = ml_get_interrupts_enabled();

	va_start(list, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, list);
	va_end(list);

	loader_log_line(line);
	if (irq_en) {
		printf("%s", line);
	} else {
		/* Interrupts disabled (panic/quiesce): write directly to WC ramoops buffer. */
		ramoops_console_line(line);
	}
	mali_dsb();
}

static bool
mali_is_degas_board(void)
{
	const struct hakios_board *board = hakios_board();

	return board != NULL && strcmp(board->name, "degas-mt6897") == 0;
}

static bool
mali_parse_boot_arg(uint32_t *mode_out)
{
	return PE_parse_boot_argn("mtk_mali", mode_out, sizeof(*mode_out)) != 0;
}

#endif /* MTK_MALI_CSF_HOST_TEST */

/* --------------------------------------------------------------------------
 * Driver Global State & Read-Only Sysctl Telemetry
 * -------------------------------------------------------------------------- */
static int32_t mali_csf_status = MTK_MALI_STATUS_DISABLED;
static uint32_t mali_csf_gpu_id = 0u;
static struct mtk_mali_csf_info mali_info;

static mali_va_t mali_gpueb_page_va;
static mali_va_t mali_gpr_va;
static mali_va_t mali_mbox_data_va;
static mali_va_t mali_mbox_ctl_va;
static mali_va_t mali_shmem_va;
static mali_va_t mali_therm_va;
static mali_va_t mali_mmio_va;

static uint32_t mali_ipi_magic;
static bool mali_mbox_failed;
static volatile bool mali_mfg_powered_on;
static volatile bool mali_l2_powered_on;
static volatile bool mali_quiesce_requested;
static volatile bool mali_quiesce_summary_emitted;
static uint32_t mali_requested_mode;

#ifndef MTK_MALI_CSF_HOST_TEST
static LCK_GRP_DECLARE(mali_csf_lck_grp, "mtk-mali-csf");
static LCK_SPIN_DECLARE(mali_csf_state_lock, &mali_csf_lck_grp);
static LCK_MTX_DECLARE(mali_gpueb_ipi_lock, &mali_csf_lck_grp);
static struct mtk_mali_sched *mali_active_sched;
static struct mtk_mali_p2_ops mali_p3_p2_ops;
static struct mtk_panthor_backend_ops mali_p3_panthor_ops;

static void
mali_set_active_sched(struct mtk_mali_sched *sched)
{
	lck_spin_lock(&mali_csf_state_lock);
	mali_active_sched = sched;
	lck_spin_unlock(&mali_csf_state_lock);
	mali_dsb();
}

static struct mtk_mali_sched *
mali_claim_active_sched(void)
{
	struct mtk_mali_sched *sched;

	if (!ml_get_interrupts_enabled()) {
		sched = mali_active_sched;
		mali_active_sched = NULL;
		mali_dsb();
		return sched;
	}
	lck_spin_lock(&mali_csf_state_lock);
	sched = mali_active_sched;
	mali_active_sched = NULL;
	lck_spin_unlock(&mali_csf_state_lock);
	mali_dsb();
	return sched;
}

static void
mali_set_mfg_powered_on(bool on)
{
	if (!ml_get_interrupts_enabled()) {
		mali_mfg_powered_on = on;
		mali_dsb();
		return;
	}
	lck_spin_lock(&mali_csf_state_lock);
	mali_mfg_powered_on = on;
	lck_spin_unlock(&mali_csf_state_lock);
	mali_dsb();
}

static bool
mali_claim_mfg_powered_on(void)
{
	bool was_on;

	if (!ml_get_interrupts_enabled()) {
		was_on = mali_mfg_powered_on;
		mali_mfg_powered_on = false;
		mali_dsb();
		return was_on;
	}
	lck_spin_lock(&mali_csf_state_lock);
	was_on = mali_mfg_powered_on;
	mali_mfg_powered_on = false;
	lck_spin_unlock(&mali_csf_state_lock);
	mali_dsb();
	return was_on;
}

static bool
mali_is_mfg_powered_on(void)
{
	bool on;

	if (!ml_get_interrupts_enabled()) {
		return mali_mfg_powered_on;
	}
	lck_spin_lock(&mali_csf_state_lock);
	on = mali_mfg_powered_on;
	lck_spin_unlock(&mali_csf_state_lock);
	return on;
}

static inline bool
mali_is_quiesce_requested(void)
{
	return mali_quiesce_requested;
}

static inline void
mali_set_quiesce_requested(bool v)
{
	mali_quiesce_requested = v;
	mali_dsb();
}

static uint32_t
mali_read_cntfrq_hz(void)
{
#if defined(__aarch64__)
	uint64_t frq = 0;

	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frq));
	if (frq >= 1000000ULL && frq <= 0xFFFFFFFFULL) {
		return (uint32_t)frq;
	}
#endif
	return MALI_CSF_DEFAULT_CNTFRQ_HZ;
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, mali_csf, CTLFLAG_RD | CTLFLAG_LOCKED,
    &mali_csf_status, 0,
    "MT6897 Mali-G615 CSF bring-up status (6=Phase3 READY, 5=Phase2 PASS, 4=Phase1 PASS, 0=off, <0=error)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_id, CTLFLAG_RD | CTLFLAG_LOCKED,
    &mali_csf_gpu_id, 0,
    "MT6897 Mali-G615 raw GPU_ID register (0x13000000+0x0000)");
#else
static void
mali_set_mfg_powered_on(bool on)
{
	mali_mfg_powered_on = on;
}

static bool
mali_claim_mfg_powered_on(void)
{
	bool was_on = mali_mfg_powered_on;

	mali_mfg_powered_on = false;
	return was_on;
}

static bool
mali_is_mfg_powered_on(void)
{
	return mali_mfg_powered_on;
}

static inline bool
mali_is_quiesce_requested(void)
{
	return mali_quiesce_requested;
}

static inline void
mali_set_quiesce_requested(bool v)
{
	mali_quiesce_requested = v;
}
#endif

/* --------------------------------------------------------------------------
 * Aligned MMIO & Shared-Memory Helpers
 * -------------------------------------------------------------------------- */
static inline uint32_t
mali_reg_rd32(uint32_t off)
{
	return mali_rd32(mali_mmio_va + off);
}

static inline void
mali_reg_wr32(uint32_t off, uint32_t val)
{
	mali_wr32(mali_mmio_va + off, val);
}

/* Verbatim lo-then-hi ordering from panthor_device.h:653-662 */
static inline uint64_t
mali_reg_rd64(uint32_t off)
{
	uint32_t lo = mali_rd32(mali_mmio_va + off);
	uint32_t hi = mali_rd32(mali_mmio_va + off + 4u);

	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void
mali_reg_wr64(uint32_t off, uint64_t val)
{
	mali_wr32(mali_mmio_va + off, (uint32_t)(val & 0xffffffffULL));
	mali_wr32(mali_mmio_va + off + 4u, (uint32_t)(val >> 32));
}

/*
 * Device-nGnRnE strict 32-bit aligned accessors for GPUEB shared memory
 * (0x7fe70000..0x7fe73fff ONLY). Hard bounds check ensures GPUEB log memory
 * at 0x7fe74000+ can never be touched.
 */
static inline uint32_t
mtk_shmem_rd32(uint32_t off)
{
	if (mali_shmem_va == 0 || (off & 3u) != 0u ||
	    off > MTK_GPUEB_SHMEM_GPUFREQ_SIZE - 4u) {
		return 0u;
	}
	return mali_rd32(mali_shmem_va + off);
}

static inline void
mtk_shmem_wr32(uint32_t off, uint32_t val)
{
	if (mali_shmem_va == 0 || (off & 3u) != 0u ||
	    off > MTK_GPUEB_SHMEM_GPUFREQ_SIZE - 4u) {
		return;
	}
	mali_wr32(mali_shmem_va + off, val);
}

static bool
mtk_shmem_read_opp(uint32_t idx, struct mt6897_mfg_opp_entry *out)
{
	uint32_t off;

	if (out == NULL || idx >= MTK_GF_MAX_OPP_NUM) {
		return false;
	}
	off = MTK_GF_REG_OPP_TABLE_GPU + idx * (uint32_t)sizeof(*out);
	if (off > MTK_GPUEB_SHMEM_GPUFREQ_SIZE - (uint32_t)sizeof(*out)) {
		return false;
	}
	out->freq_khz       = mtk_shmem_rd32(off + 0u);
	out->voltage_core   = mtk_shmem_rd32(off + 4u);
	out->voltage_sram   = mtk_shmem_rd32(off + 8u);
	out->posdiv         = mtk_shmem_rd32(off + 12u);
	out->voltage_margin = mtk_shmem_rd32(off + 16u);
	out->power_mw       = mtk_shmem_rd32(off + 20u);
	return true;
}

/* --------------------------------------------------------------------------
 * GPUEB Channel 1 ("gpufreq") Polled Mailbox Transport
 * Verified: mtk-gpueb-mailbox.c:118-149, 200-205, 292; mtk-mfg-pmdomain.c:448-487
 * -------------------------------------------------------------------------- */
static bool
mtk_gpueb_poll_tx_idle(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_GPUEB_TX_TIMEOUT_US / MTK_GPUEB_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if ((mali_rd32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_TX_STS) &
		    MTK_GPUEB_MBOX_GPUFREQ_BIT) == 0u) {
			return true;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_GPUEB_TX_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_GPUEB_POLL_STEP_US, spin);
		iter++;
	}
}

static bool
mtk_gpueb_poll_rx_ready(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_GPUEB_RX_TIMEOUT_US / MTK_GPUEB_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if ((mali_rd32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_RX_STS) &
		    MTK_GPUEB_MBOX_GPUFREQ_BIT) != 0u) {
			return true;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_GPUEB_RX_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_GPUEB_POLL_STEP_US, spin);
		iter++;
	}
}

static enum mtk_mali_csf_error
mtk_gpueb_send_ipi_locked(const struct mt6897_gpueb_ipi_msg *tx,
    struct mt6897_gpueb_ipi_msg *rx, bool spin, bool force_unwind)
{
	struct mt6897_gpueb_ipi_msg msg;
	uint32_t tx_words[MTK_GPUEB_MBOX_MSG_DWORDS];
	uint32_t rx_words[MTK_GPUEB_MBOX_MSG_DWORDS];
	int32_t status;

	if (tx == NULL || rx == NULL || mali_ipi_magic == 0u ||
	    mali_mbox_data_va == 0 || mali_mbox_ctl_va == 0) {
		return MTK_MALI_ERR_MBOX_FAILED;
	}
	if (mali_mbox_failed) {
		if (!force_unwind) {
			return MTK_MALI_ERR_MBOX_FAILED;
		}
		/* Best-effort recovery for mandatory CMD_POWER_CONTROL(0) unwind */
		mali_wr32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_IRQ_CLR,
		    MTK_GPUEB_MBOX_GPUFREQ_BIT);
		mali_dsb();
	}

	msg = *tx;
	msg.magic = mali_ipi_magic;
	msg.reserved = 0u;
	memcpy(tx_words, &msg, sizeof(tx_words));

	/* 1. Wait for AP->GPUEB channel 1 TX idle (<= 10 ms) */
	if (!mtk_gpueb_poll_tx_idle(spin)) {
		uint32_t tx_sts = mali_rd32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_TX_STS);

		mali_mbox_failed = true;
		mali_log("mtk-mali: GPUEB IPI cmd=%u TX busy timeout (TX_STS=0x%08x)\n",
		    (unsigned int)msg.cmd, (unsigned int)tx_sts);
		return MTK_MALI_ERR_TX_TIMEOUT;
	}

	/* 2. Ordered 8 x 32-bit writes to ch1 TX SRAM (0x13c2fd90..0x13c2fdaf) */
	for (uint32_t i = 0u; i < MTK_GPUEB_MBOX_MSG_DWORDS; i++) {
		mali_wr32(mali_mbox_data_va + MTK_GPUEB_MBOX_CH1_TX_OFF + i * 4u, tx_words[i]);
	}
	mali_dsb();

	/* 3. Ring GPUEB doorbell for channel 1 (0x13c62004 = BIT(1)) */
	mali_wr32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_IRQ_SET, MTK_GPUEB_MBOX_GPUFREQ_BIT);
	mali_dsb();

	/* 4. Wait for GPUEB to consume TX (TX_STS bit 1 clears, <= 10 ms) */
	if (!mtk_gpueb_poll_tx_idle(spin)) {
		uint32_t tx_sts = mali_rd32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_TX_STS);

		mali_mbox_failed = true;
		mali_log("mtk-mali: GPUEB IPI cmd=%u TX ack timeout (TX_STS=0x%08x)\n",
		    (unsigned int)msg.cmd, (unsigned int)tx_sts);
		return MTK_MALI_ERR_TX_TIMEOUT;
	}

	/* 5. Wait for GPUEB->AP reply on channel 1 (RX_STS bit 1 set, <= 500 ms) */
	if (!mtk_gpueb_poll_rx_ready(spin)) {
		uint32_t rx_sts = mali_rd32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_RX_STS);

		mali_mbox_failed = true;
		mali_log("mtk-mali: GPUEB IPI cmd=%u RX reply timeout (RX_STS=0x%08x)\n",
		    (unsigned int)msg.cmd, (unsigned int)rx_sts);
		return MTK_MALI_ERR_RX_TIMEOUT;
	}

	/* 6. Read 8 x 32-bit reply from ch1 RX SRAM BEFORE clearing IRQ_CLR */
	for (uint32_t i = 0u; i < MTK_GPUEB_MBOX_MSG_DWORDS; i++) {
		rx_words[i] = mali_rd32(mali_mbox_data_va + MTK_GPUEB_MBOX_CH1_RX_OFF + i * 4u);
	}
	mali_dsb();
	mali_wr32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_IRQ_CLR, MTK_GPUEB_MBOX_GPUFREQ_BIT);
	mali_dsb();

	memcpy(rx, rx_words, sizeof(rx_words));
	status = rx->u.return_value;
	if (status < 0) {
		mali_log("mtk-mali: GPUEB IPI cmd=%u firmware error %d\n",
		    (unsigned int)msg.cmd, (int)status);
		return MTK_MALI_ERR_IPI_PROTO;
	}
	return MTK_MALI_ERR_NONE;
}

static enum mtk_mali_csf_error
mtk_gpueb_send_ipi(const struct mt6897_gpueb_ipi_msg *tx,
    struct mt6897_gpueb_ipi_msg *rx, bool spin, bool force_unwind)
{
#ifndef MTK_MALI_CSF_HOST_TEST
	bool locked = (!spin && ml_get_interrupts_enabled());
	enum mtk_mali_csf_error err;

	if (locked) {
		lck_mtx_lock(&mali_gpueb_ipi_lock);
	}
	err = mtk_gpueb_send_ipi_locked(tx, rx, spin, force_unwind);
	if (locked) {
		lck_mtx_unlock(&mali_gpueb_ipi_lock);
	}
	return err;
#else
	return mtk_gpueb_send_ipi_locked(tx, rx, spin, force_unwind);
#endif
}

/* --------------------------------------------------------------------------
 * Mali-G615 Reset & L2 Power Helpers (panthor_gpu.c:212-321, 377-411)
 * -------------------------------------------------------------------------- */
static bool
mali_poll_reset_completed(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_MALI_RESET_TIMEOUT_US / MTK_MALI_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_reg_rd32(MALI_GPU_INT_RAWSTAT) & MALI_GPU_IRQ_RESET_COMPLETED) != 0u) {
			return true;
		}
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_MALI_RESET_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_MALI_POLL_STEP_US, spin);
		iter++;
	}
}

static bool
mali_poll_l2_trans_idle(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_MALI_L2_TIMEOUT_US / MTK_MALI_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_reg_rd64(MALI_L2_PWRTRANS) & 1ULL) == 0ULL) {
			return true;
		}
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_MALI_L2_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_MALI_POLL_STEP_US, spin);
		iter++;
	}
}

static bool
mali_poll_l2_ready_on(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_MALI_L2_TIMEOUT_US / MTK_MALI_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_reg_rd64(MALI_L2_READY) & 1ULL) == 1ULL) {
			return true;
		}
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_MALI_L2_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_MALI_POLL_STEP_US, spin);
		iter++;
	}
}

static bool
mali_poll_l2_off(bool spin)
{
	uint64_t start = mali_now_us();
	uint32_t max_iters = (MTK_MALI_L2_TIMEOUT_US / MTK_MALI_POLL_STEP_US) + 2u;
	uint32_t iter = 0u;

	for (;;) {
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if (mali_reg_rd64(MALI_L2_PWRTRANS) == 0ULL &&
		    mali_reg_rd64(MALI_L2_READY) == 0ULL) {
			return true;
		}
		if (!spin && mali_is_quiesce_requested()) {
			return false;
		}
		if ((mali_now_us() - start) >= (uint64_t)MTK_MALI_L2_TIMEOUT_US ||
		    iter >= max_iters) {
			return false;
		}
		mali_delay_us(MTK_MALI_POLL_STEP_US, spin);
		iter++;
	}
}

static void
mali_quiesce_block_l2(bool spin)
{
	if (mali_mmio_va == 0 || mali_info.reached_gate < 4u) {
		return;
	}
	mali_reg_wr32(MALI_GPU_INT_MASK, 0u);
	mali_reg_wr32(MALI_JOB_INT_MASK, 0u);
	mali_reg_wr32(MALI_MMU_INT_MASK, 0u);
	mali_reg_wr32(MALI_MCU_CONTROL, MALI_MCU_CONTROL_DISABLE);
	mali_dsb();
	if (mali_l2_powered_on &&
	    (mali_reg_rd64(MALI_L2_READY) != 0ULL || mali_reg_rd64(MALI_L2_PWRTRANS) != 0ULL)) {
		(void)mali_poll_l2_trans_idle(spin);
		mali_reg_wr64(MALI_L2_PWROFF, 1ULL);
		mali_dsb();
		(void)mali_poll_l2_off(spin);
	}
	mali_l2_powered_on = false;
}

/*
 * Mandatory Gate 6 power-off unwind. Atomically claims mali_mfg_powered_on so
 * probe teardown and hakios_mtk_mali_csf_quiesce() can never double-issue
 * CMD_POWER_CONTROL(0).
 */
static enum mtk_mali_csf_error
mtk_mali_power_off_unwind(bool spin, bool quiesce_mali)
{
	struct mt6897_gpueb_ipi_msg tx = { 0 };
	struct mt6897_gpueb_ipi_msg rx = { 0 };
	enum mtk_mali_csf_error err;

	if (!mali_claim_mfg_powered_on()) {
		return MTK_MALI_ERR_NONE;
	}

	if (quiesce_mali) {
		mali_quiesce_block_l2(spin);
	}
	mali_dsb();

	mali_log("mtk-mali: [Gate 6] unwinding MFG power via CMD_POWER_CONTROL(0)\n");
	tx.cmd = MTK_GPUEB_CMD_POWER_CONTROL;
	tx.target = MTK_GPUEB_TARGET_DEFAULT;
	tx.u.power_state = 0u;
	err = mtk_gpueb_send_ipi(&tx, &rx, spin, true);

	mali_info.unwind_attempted = true;
	mali_info.unwind_ok = (err == MTK_MALI_ERR_NONE);
	return err;
}

#ifndef MTK_MALI_CSF_HOST_TEST
static uint32_t
mali_p2_mmio_rd32(__unused void *ctx, uint32_t offset)
{
	return mali_reg_rd32(offset);
}

static void
mali_p2_mmio_wr32(__unused void *ctx, uint32_t offset, uint32_t val)
{
	mali_reg_wr32(offset, val);
	mali_dsb();
}

static void
mali_p2_delay_us(__unused void *ctx, uint32_t us)
{
	mali_delay_us(us, us <= 100u);
}

static uint64_t
mali_p2_now_us(__unused void *ctx)
{
	return mali_now_us();
}

static void
mali_p2_log_line(__unused void *ctx, const char *msg)
{
	if (msg != NULL) {
		mali_log("%s\n", msg);
	}
}

static int
mali_p2_gpueb_power_off(__unused void *ctx)
{
	mali_l2_powered_on = false;
	mali_dsb();
	return (mtk_mali_power_off_unwind(false, false) == MTK_MALI_ERR_NONE) ? 0 : -1;
}

static int
mali_p3_set_opp_cb(__unused void *ctx, uint32_t opp_idx)
{
	static bool opp_logged_once;
	struct mt6897_gpueb_ipi_msg tx;
	struct mt6897_gpueb_ipi_msg rx;
	enum mtk_mali_csf_error err;

	if (!mali_is_mfg_powered_on() || mali_is_quiesce_requested()) {
		return -1;
	}
	if (mali_info.num_opps == 0u || opp_idx >= mali_info.num_opps) {
		return -1;
	}
	memset(&tx, 0, sizeof(tx));
	memset(&rx, 0, sizeof(rx));
	tx.cmd = MTK_GPUEB_CMD_COMMIT;
	tx.target = MTK_GPUEB_TARGET_GPU;
	tx.u.value = opp_idx;
	err = mtk_gpueb_send_ipi(&tx, &rx, false, false);
	if (err != MTK_MALI_ERR_NONE) {
		mali_log("mtk-mali: [Phase 3] CMD_COMMIT(opp=%u) failed err=%d\n",
		    (unsigned int)opp_idx, (int)err);
		return -1;
	}
	mali_info.safe_opp_idx = opp_idx;
	mali_info.cur_khz = mtk_shmem_rd32(MTK_GF_REG_FREQ_CUR_GPU);
	if (!opp_logged_once) {
		opp_logged_once = true;
		mali_log("mtk-mali: [Phase 3] initial OPP committed idx=%u cur_khz=%u\n",
		    (unsigned int)opp_idx, (unsigned int)mali_info.cur_khz);
	}
	return (mali_info.cur_khz != 0u) ? 0 : -1;
}

static int
mali_p3_read_temp_mc_cb(__unused void *ctx, int32_t *out_temp_mc)
{
	uint32_t raw_temp;
	int32_t temp_mc;

	if (mali_therm_va == 0 || out_temp_mc == NULL) {
		return -1;
	}
	raw_temp = mali_rd32(mali_therm_va + MTK_THERM_GPU_TEMP_OFF);
	temp_mc = (int32_t)raw_temp;
	if (raw_temp == 0u || raw_temp == 0xffffffffu ||
	    raw_temp == MTK_THERM_CSRAM_INIT_VAL ||
	    temp_mc < MTK_THERM_MIN_VALID_MC ||
	    temp_mc > MTK_THERM_MAX_VALID_MC) {
		return -1;
	}
	mali_info.gpu_temp_mc = temp_mc;
	mali_info.gpu_temp_valid = true;
	*out_temp_mc = temp_mc;
	return 0;
}

static void
mali_p3_completion_cb(__unused void *ctx, uint64_t seq, int status)
{
	HakiosPanthorOnSeqComplete(seq, status);
}
#endif

/* --------------------------------------------------------------------------
 * Phase 1 / Phase 2 Crash-Safe Hardware Bring-Up
 * -------------------------------------------------------------------------- */
static void
mtk_mali_csf_run_phase1(uint32_t mode)
{
	struct mt6897_gpueb_ipi_msg tx;
	struct mt6897_gpueb_ipi_msg rx;
	enum mtk_mali_csf_error err;
	enum mtk_mali_csf_error unwind_err;
	uint32_t arch_major, arch_minor, arch_rev, prod_major, ver_major, ver_minor, ver_status;
	const char *model_name;
	bool gates1_to_5_ok = false;

	mali_info.mode = mode;

	{
		uint32_t phase_num = (mode >= 3u) ? 3u : ((mode == 2u) ? 2u : 1u);

		mali_log("mtk-mali: starting Phase %u %s (mtk_mali=%u, target=MT6897 Mali-G615 @ 0x%08llx)\n",
		    (unsigned int)phase_num,
		    (mode >= 3u) ? "Panthor bring-up" : "probe",
		    (unsigned int)mode, (unsigned long long)MTK_MALI_PA);
	}

	/* ======================== GATE 1: GPUEB Liveness ======================== */
	mali_log("mtk-mali: [Gate 1] mapping GPUEB GPR/mbox (0x%08llx, 0x%08llx)\n",
	    (unsigned long long)MTK_GPUEB_PAGE_PA, (unsigned long long)MTK_GPUEB_MBOX_CTL_PA);

	mali_gpueb_page_va = mali_map_io(MTK_GPUEB_PAGE_PA, MTK_GPUEB_PAGE_SIZE);
	mali_mbox_ctl_va = mali_map_io(MTK_GPUEB_MBOX_CTL_PA, MTK_GPUEB_MBOX_CTL_SIZE);
	if (mali_gpueb_page_va == 0 || mali_mbox_ctl_va == 0) {
		mali_log("mtk-mali: [Gate 1] FAIL: ml_io_map(GPUEB) failed\n");
		mali_info.last_error = MTK_MALI_ERR_MAP_FAILED;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE1;
		mali_info.status = mali_csf_status;
		return;
	}
	mali_gpr_va = mali_gpueb_page_va + MTK_GPUEB_GPR_PAGE_OFF;
	mali_mbox_data_va = mali_gpueb_page_va + MTK_GPUEB_MBOX_DATA_PAGE_OFF;

	mali_info.ipi_magic = mali_rd32(mali_gpr_va + MTK_GPUEB_GPR_IPI_MAGIC);
	mali_info.lp_state = mali_rd32(mali_gpr_va + MTK_GPUEB_GPR_LP_STATE);

	if (mali_info.ipi_magic == 0u || mali_info.ipi_magic == 0xffffffffu) {
		mali_log("mtk-mali: [Gate 1] GPUEB absent/not running (GPR_IPI_MAGIC=0x%08x, LP_STATE=0x%08x); aborting safely\n",
		    (unsigned int)mali_info.ipi_magic, (unsigned int)mali_info.lp_state);
		mali_info.last_error = MTK_MALI_ERR_GPUEB_ABSENT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE1;
		mali_info.status = mali_csf_status;
		return;
	}

	/* Clear any stale channel-1 RX pending bit and echo magic back (mtk-mfg-pmdomain.c:1014) */
	mali_wr32(mali_mbox_ctl_va + MTK_GPUEB_MBOX_CTL_IRQ_CLR, MTK_GPUEB_MBOX_GPUFREQ_BIT);
	mali_dsb();
	mali_wr32(mali_gpr_va + MTK_GPUEB_GPR_IPI_MAGIC, mali_info.ipi_magic);
	mali_dsb();

	mali_ipi_magic = mali_info.ipi_magic;
	mali_info.reached_gate = 1u;
	mali_log("mtk-mali: [Gate 1] OK (GPUEB alive, ipi_magic=0x%08x, lp_state=0x%08x)\n",
	    (unsigned int)mali_info.ipi_magic, (unsigned int)mali_info.lp_state);

	/* ======================== GATE 2: Shared Memory & OPPs ======================== */
	mali_log("mtk-mali: [Gate 2] mapping & zeroing GPUEB shmem 0x%08llx (0x%x B ONLY)\n",
	    (unsigned long long)MTK_GPUEB_SHMEM_PA, (unsigned int)MTK_GPUEB_SHMEM_GPUFREQ_SIZE);

	mali_shmem_va = mali_map_io(MTK_GPUEB_SHMEM_PA, MTK_GPUEB_SHMEM_GPUFREQ_SIZE);
	if (mali_shmem_va == 0) {
		mali_log("mtk-mali: [Gate 2] FAIL: ml_io_map(0x%08llx, 0x%x) failed\n",
		    (unsigned long long)MTK_GPUEB_SHMEM_PA,
		    (unsigned int)MTK_GPUEB_SHMEM_GPUFREQ_SIZE);
		mali_info.last_error = MTK_MALI_ERR_MAP_FAILED;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
		mali_info.status = mali_csf_status;
		return;
	}

	/* Strictly 4096 aligned 32-bit writes (0x0000..0x3ffc); never touch 0x7fe74000+ */
	for (uint32_t off = 0u; off < MTK_GPUEB_SHMEM_GPUFREQ_SIZE; off += 4u) {
		mtk_shmem_wr32(off, 0u);
	}
	mali_dsb();

	mali_log("mtk-mali: [Gate 2] sending CMD_INIT_SHARED_MEM (base=0x%08llx size=0x%x)\n",
	    (unsigned long long)MTK_GPUEB_SHMEM_PA, (unsigned int)MTK_GPUEB_SHMEM_GPUFREQ_SIZE);

	memset(&tx, 0, sizeof(tx));
	memset(&rx, 0, sizeof(rx));
	tx.cmd = MTK_GPUEB_CMD_INIT_SHARED_MEM;
	tx.target = MTK_GPUEB_TARGET_DEFAULT;
	tx.u.shared_mem.base = MTK_GPUEB_SHMEM_PA;
	tx.u.shared_mem.size = MTK_GPUEB_SHMEM_GPUFREQ_SIZE;

	err = mtk_gpueb_send_ipi(&tx, &rx, false, false);
	if (err != MTK_MALI_ERR_NONE) {
		mali_log("mtk-mali: [Gate 2] FAIL: CMD_INIT_SHARED_MEM err=%d\n", (int)err);
		mali_info.last_error = err;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
		mali_info.status = mali_csf_status;
		return;
	}

	mali_info.pwr_ctl = mtk_shmem_rd32(MTK_GF_REG_PWR_CTL);
	mali_info.gpueb_shader_present = mtk_shmem_rd32(MTK_GF_REG_SHADER_PRESENT);
	mali_info.num_opps = mtk_shmem_rd32(MTK_GF_REG_GPU_OPP_NUM);

	if (mali_info.pwr_ctl == 0u) {
		mali_log("mtk-mali: [Gate 2] FAIL: MT6897_GF_REG_PWR_CTL (+0x00c4) == 0\n");
		mali_info.last_error = MTK_MALI_ERR_SHMEM_NO_PWR_CTL;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
		mali_info.status = mali_csf_status;
		return;
	}
	if (mali_info.gpueb_shader_present == 0u) {
		mali_log("mtk-mali: [Gate 2] FAIL: MT6897_GF_REG_SHADER_PRESENT (+0x00d0) == 0\n");
		mali_info.last_error = MTK_MALI_ERR_SHMEM_NO_SHADER;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
		mali_info.status = mali_csf_status;
		return;
	}
	if (mali_info.num_opps == 0u || mali_info.num_opps > MTK_GF_MAX_OPP_NUM) {
		mali_log("mtk-mali: [Gate 2] FAIL: GPU OPP count %u out of range [1..%u]\n",
		    (unsigned int)mali_info.num_opps, (unsigned int)MTK_GF_MAX_OPP_NUM);
		mali_info.last_error = MTK_MALI_ERR_BAD_OPP_COUNT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
		mali_info.status = mali_csf_status;
		return;
	}

	for (uint32_t i = 0u; i < mali_info.num_opps; i++) {
		struct mt6897_mfg_opp_entry e;

		if (!mtk_shmem_read_opp(i, &e) || e.freq_khz == 0u || e.voltage_core == 0u) {
			mali_log("mtk-mali: [Gate 2] FAIL: empty/invalid GPU OPP[%u] (freq=%u volt=%u)\n",
			    (unsigned int)i, (unsigned int)e.freq_khz, (unsigned int)e.voltage_core);
			mali_info.last_error = MTK_MALI_ERR_EMPTY_OPP;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE2;
			mali_info.status = mali_csf_status;
			return;
		}
		if (i == 0u) {
			mali_info.opp_max = e;
		}
		if (i == mali_info.num_opps - 1u) {
			mali_info.opp_min = e;
		}
	}

	mali_info.safe_opp_idx = mali_info.num_opps - 1u;
	mali_info.reached_gate = 2u;
	mali_log("mtk-mali: [Gate 2] OK (pwr_ctl=0x%x shader=0x%08x opps=%u OPP[0]=%u kHz/%u uV OPP[%u]=%u kHz/%u uV)\n",
	    (unsigned int)mali_info.pwr_ctl,
	    (unsigned int)mali_info.gpueb_shader_present,
	    (unsigned int)mali_info.num_opps,
	    (unsigned int)mali_info.opp_max.freq_khz,
	    (unsigned int)(mali_info.opp_max.voltage_core * 10u),
	    (unsigned int)mali_info.safe_opp_idx,
	    (unsigned int)mali_info.opp_min.freq_khz,
	    (unsigned int)(mali_info.opp_min.voltage_core * 10u));

	/* ======================== GATE 3: Power ON, Safe OPP, Thermal ======================== */
	mali_log("mtk-mali: [Gate 3] powering ON MFG via CMD_POWER_CONTROL(1)\n");
	memset(&tx, 0, sizeof(tx));
	memset(&rx, 0, sizeof(rx));
	tx.cmd = MTK_GPUEB_CMD_POWER_CONTROL;
	tx.target = MTK_GPUEB_TARGET_DEFAULT;
	tx.u.power_state = 1u;

	err = mtk_gpueb_send_ipi(&tx, &rx, false, false);
	if (err != MTK_MALI_ERR_NONE) {
		mali_log("mtk-mali: [Gate 3] FAIL: CMD_POWER_CONTROL(1) err=%d\n", (int)err);
		mali_info.last_error = (err == MTK_MALI_ERR_IPI_PROTO) ? MTK_MALI_ERR_POWER_ON : err;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE3;
		mali_info.status = mali_csf_status;
		return;
	}

	/* From this point onward, EVERY exit path MUST run Gate 6 CMD_POWER_CONTROL(0)! */
	mali_set_mfg_powered_on(true);

	mali_log("mtk-mali: [Gate 3] locking lowest safe OPP idx=%u (%u kHz) via CMD_COMMIT\n",
	    (unsigned int)mali_info.safe_opp_idx, (unsigned int)mali_info.opp_min.freq_khz);
	memset(&tx, 0, sizeof(tx));
	memset(&rx, 0, sizeof(rx));
	tx.cmd = MTK_GPUEB_CMD_COMMIT;
	tx.target = MTK_GPUEB_TARGET_GPU;
	tx.u.value = mali_info.safe_opp_idx;

	err = mtk_gpueb_send_ipi(&tx, &rx, false, false);
	if (err != MTK_MALI_ERR_NONE) {
		mali_log("mtk-mali: [Gate 3] FAIL: CMD_COMMIT(idx=%u) err=%d\n",
		    (unsigned int)mali_info.safe_opp_idx, (int)err);
		mali_info.last_error = (err == MTK_MALI_ERR_IPI_PROTO) ? MTK_MALI_ERR_COMMIT : err;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE3;
		goto unwind_power_off;
	}

	mali_info.cur_khz = mtk_shmem_rd32(MTK_GF_REG_FREQ_CUR_GPU);
	if (mali_info.cur_khz == 0u) {
		mali_log("mtk-mali: [Gate 3] FAIL: GF_REG_FREQ_CUR_GPU (+0x0044) == 0\n");
		mali_info.last_error = MTK_MALI_ERR_ZERO_FREQ;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE3;
		goto unwind_power_off;
	}

	/* Optional thermal SRAM safety check (0x00114000 + 0x180) BEFORE touching 0x13000000 */
	mali_log("mtk-mali: [Gate 3] checking optional thermal SRAM @ 0x%08llx+0x%x\n",
	    (unsigned long long)MTK_THERM_SRAM_PA, (unsigned int)MTK_THERM_GPU_TEMP_OFF);
	mali_therm_va = mali_map_io(MTK_THERM_SRAM_PA, MTK_THERM_SRAM_SIZE);
	if (mali_therm_va != 0) {
		uint32_t raw_temp = mali_rd32(mali_therm_va + MTK_THERM_GPU_TEMP_OFF);
		int32_t temp_mc = (int32_t)raw_temp;

		if (raw_temp != 0u && raw_temp != 0xffffffffu &&
		    raw_temp != MTK_THERM_CSRAM_INIT_VAL &&
		    temp_mc >= MTK_THERM_MIN_VALID_MC &&
		    temp_mc <= MTK_THERM_MAX_VALID_MC) {
			mali_info.gpu_temp_mc = temp_mc;
			mali_info.gpu_temp_valid = true;
			mali_log("mtk-mali: [Gate 3] thermal SRAM GPU temp=%d mC\n", (int)temp_mc);
			if (temp_mc >= MTK_THERM_GPU_ABORT_MC) {
				mali_log("mtk-mali: [Gate 3] ABORT: GPU temp %d mC >= %d mC ceiling (unwinding before 0x13000000)\n",
				    (int)temp_mc, (int)MTK_THERM_GPU_ABORT_MC);
				mali_info.last_error = MTK_MALI_ERR_OVERTEMP;
				mali_csf_status = MTK_MALI_STATUS_ERR_GATE3;
				goto unwind_power_off;
			}
		} else {
			mali_log("mtk-mali: [Gate 3] thermal SRAM sentinel/uninit (raw=0x%08x), continuing\n",
			    (unsigned int)raw_temp);
		}
	} else {
		mali_log("mtk-mali: [Gate 3] thermal SRAM unavailable, continuing\n");
	}

	mali_dsb();
	mali_isb();
	mali_info.reached_gate = 3u;
	mali_log("mtk-mali: [Gate 3] OK (MFG ON, safe_opp=%u, cur_khz=%u)\n",
	    (unsigned int)mali_info.safe_opp_idx, (unsigned int)mali_info.cur_khz);

	if (mali_is_quiesce_requested()) {
		mali_info.last_error = MTK_MALI_ERR_QUIESCED;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE3;
		goto unwind_power_off;
	}

	/* ======================== GATE 4: Mali-G615 ID & Features ======================== */
	{
		uint32_t map_size = (mode >= 2u) ? MTK_MALI_FULL_SIZE : MTK_MALI_PHASE1_MAP_SIZE;

		mali_log("mtk-mali: [Gate 4] mapping Mali-G615 MMIO 0x%08llx (size=0x%x)\n",
		    (unsigned long long)MTK_MALI_PA, (unsigned int)map_size);
		mali_mmio_va = mali_map_io(MTK_MALI_PA, map_size);
		if (mali_mmio_va == 0) {
			mali_log("mtk-mali: [Gate 4] FAIL: ml_io_map(0x%08llx, 0x%x) failed\n",
			    (unsigned long long)MTK_MALI_PA, (unsigned int)map_size);
			mali_info.last_error = MTK_MALI_ERR_MAP_FAILED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE4;
			goto unwind_power_off;
		}
	}

	mali_log("mtk-mali: [Gate 4] reading GPU_ID and feature/core/MMU/CSF registers\n");
	mali_info.gpu_id = mali_reg_rd32(MALI_GPU_ID);
	mali_csf_gpu_id = mali_info.gpu_id;

	if (mali_info.gpu_id == 0u || mali_info.gpu_id == 0xffffffffu) {
		mali_log("mtk-mali: [Gate 4] FAIL: invalid GPU_ID=0x%08x\n",
		    (unsigned int)mali_info.gpu_id);
		mali_info.last_error = MTK_MALI_ERR_BAD_GPU_ID;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE4;
		goto unwind_power_off;
	}

	mali_info.gpu_revid            = mali_reg_rd32(MALI_GPU_REVID);
	mali_info.csf_id               = mali_reg_rd32(MALI_GPU_CSF_ID);
	mali_info.l2_features          = mali_reg_rd32(MALI_GPU_L2_FEATURES);
	mali_info.core_features        = mali_reg_rd32(MALI_GPU_CORE_FEATURES);
	mali_info.tiler_features       = mali_reg_rd32(MALI_GPU_TILER_FEATURES);
	mali_info.mem_features         = mali_reg_rd32(MALI_GPU_MEM_FEATURES);
	mali_info.mmu_features         = mali_reg_rd32(MALI_GPU_MMU_FEATURES);
	mali_info.va_bits              = MALI_MMU_VA_BITS(mali_info.mmu_features);
	mali_info.pa_bits              = MALI_MMU_PA_BITS(mali_info.mmu_features);
	mali_info.as_present           = mali_reg_rd32(MALI_GPU_AS_PRESENT);
	mali_info.gpu_features         = mali_reg_rd64(MALI_GPU_FEATURES);
	mali_info.coherency_features   = mali_reg_rd32(MALI_GPU_COHERENCY_FEATURES);
	mali_info.raw_shader_present   = mali_reg_rd64(MALI_GPU_SHADER_PRESENT);
	mali_info.effective_shader_present = (mali_info.gpueb_shader_present != 0u) ?
	    (uint64_t)mali_info.gpueb_shader_present : mali_info.raw_shader_present;
	mali_info.tiler_present        = mali_reg_rd64(MALI_GPU_TILER_PRESENT);
	mali_info.l2_present           = mali_reg_rd64(MALI_GPU_L2_PRESENT);
	mali_info.thread_max_threads   = mali_reg_rd32(MALI_GPU_THREAD_MAX_THREADS);
	mali_info.thread_max_workgroup = mali_reg_rd32(MALI_GPU_THREAD_MAX_WORKGROUP_SIZE);
	mali_info.thread_max_barrier   = mali_reg_rd32(MALI_GPU_THREAD_MAX_BARRIER_SIZE);
	mali_info.thread_features      = mali_reg_rd32(MALI_GPU_THREAD_FEATURES);
	mali_info.mcu_status           = mali_reg_rd32(MALI_MCU_STATUS);
	mali_info.latest_flush_id      = mali_reg_rd32(MALI_CSF_GPU_LATEST_FLUSH_ID);

	arch_major = MALI_GPU_ARCH_MAJOR(mali_info.gpu_id);
	arch_minor = MALI_GPU_ARCH_MINOR(mali_info.gpu_id);
	arch_rev   = MALI_GPU_ARCH_REV(mali_info.gpu_id);
	prod_major = MALI_GPU_PROD_MAJOR(mali_info.gpu_id);
	ver_major  = MALI_GPU_VER_MAJOR(mali_info.gpu_id);
	ver_minor  = MALI_GPU_VER_MINOR(mali_info.gpu_id);
	ver_status = MALI_GPU_VER_STATUS(mali_info.gpu_id);
	model_name = mtk_mali_csf_model_name(mali_info.gpu_id,
	    mali_info.effective_shader_present, mali_info.gpu_features);

	mali_log("mtk-mali: [Gate 4] %s GPU_ID=0x%08x (arch %u.%u.%u prod=0x%x r%up%u status=%u) REVID=0x%08x\n",
	    model_name,
	    (unsigned int)mali_info.gpu_id,
	    (unsigned int)arch_major, (unsigned int)arch_minor, (unsigned int)arch_rev,
	    (unsigned int)prod_major, (unsigned int)ver_major, (unsigned int)ver_minor,
	    (unsigned int)ver_status, (unsigned int)mali_info.gpu_revid);

	mali_log("mtk-mali: [Gate 4] CSF_ID=0x%08x (cshw %u.%u.%u mcu %u.%u.%u) MCU_STATUS=%u LATEST_FLUSH_ID=0x%08x\n",
	    (unsigned int)mali_info.csf_id,
	    (unsigned int)MALI_CSF_CSHW_MAJOR(mali_info.csf_id),
	    (unsigned int)MALI_CSF_CSHW_MINOR(mali_info.csf_id),
	    (unsigned int)MALI_CSF_CSHW_REV(mali_info.csf_id),
	    (unsigned int)MALI_CSF_MCU_MAJOR(mali_info.csf_id),
	    (unsigned int)MALI_CSF_MCU_MINOR(mali_info.csf_id),
	    (unsigned int)MALI_CSF_MCU_REV(mali_info.csf_id),
	    (unsigned int)mali_info.mcu_status,
	    (unsigned int)mali_info.latest_flush_id);

	mali_log("mtk-mali: [Gate 4] L2_FEAT=0x%08x (line=%uB) CORE_FEAT=0x%08x TILER_FEAT=0x%08x MEM_FEAT=0x%08x\n",
	    (unsigned int)mali_info.l2_features,
	    (unsigned int)MALI_L2_LINE_SIZE(mali_info.l2_features),
	    (unsigned int)mali_info.core_features,
	    (unsigned int)mali_info.tiler_features,
	    (unsigned int)mali_info.mem_features);

	mali_log("mtk-mali: [Gate 4] MMU_FEAT=0x%08x (VA=%u PA=%u) AS_PRESENT=0x%08x GPU_FEAT=0x%016llx COH_FEAT=0x%08x\n",
	    (unsigned int)mali_info.mmu_features,
	    (unsigned int)mali_info.va_bits,
	    (unsigned int)mali_info.pa_bits,
	    (unsigned int)mali_info.as_present,
	    (unsigned long long)mali_info.gpu_features,
	    (unsigned int)mali_info.coherency_features);

	mali_log("mtk-mali: [Gate 4] SHADER hw=0x%016llx gpueb=0x%08x eff=0x%016llx (%u cores) TILER=0x%016llx L2=0x%016llx\n",
	    (unsigned long long)mali_info.raw_shader_present,
	    (unsigned int)mali_info.gpueb_shader_present,
	    (unsigned long long)mali_info.effective_shader_present,
	    (unsigned int)mtk_mali_popcount64(mali_info.effective_shader_present),
	    (unsigned long long)mali_info.tiler_present,
	    (unsigned long long)mali_info.l2_present);

	mali_log("mtk-mali: [Gate 4] THREAD max=%u wg=%u barrier=%u feat=0x%08x\n",
	    (unsigned int)mali_info.thread_max_threads,
	    (unsigned int)mali_info.thread_max_workgroup,
	    (unsigned int)mali_info.thread_max_barrier,
	    (unsigned int)mali_info.thread_features);

	if (arch_major != MALI_MT6897_EXPECTED_ARCH_MAJOR) {
		mali_log("mtk-mali: [Gate 4] FAIL: GPU_ID ARCH_MAJOR=%u (expected %u)\n",
		    (unsigned int)arch_major, (unsigned int)MALI_MT6897_EXPECTED_ARCH_MAJOR);
		mali_info.last_error = MTK_MALI_ERR_BAD_GPU_ID;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE4;
		goto unwind_power_off;
	}

	mali_info.reached_gate = 4u;

	if (mali_is_quiesce_requested()) {
		mali_info.last_error = MTK_MALI_ERR_QUIESCED;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE4;
		goto unwind_power_off;
	}

	/* ======================== GATE 5: Soft-Reset & L2 Cycle ======================== */
	mali_log("mtk-mali: [Gate 5] masking IRQs & issuing GPU_SOFT_RESET (0x%08x)\n",
	    (unsigned int)MALI_GPU_CMD_SOFT_RESET);

	mali_reg_wr32(MALI_GPU_INT_MASK, 0u);
	mali_reg_wr32(MALI_JOB_INT_MASK, 0u);
	mali_reg_wr32(MALI_MMU_INT_MASK, 0u);
	mali_reg_wr32(MALI_GPU_INT_CLEAR, 0xffffffffu);
	mali_reg_wr32(MALI_JOB_INT_CLEAR, 0xffffffffu);
	mali_reg_wr32(MALI_MMU_INT_CLEAR, 0xffffffffu);
	mali_dsb();

	mali_reg_wr32(MALI_GPU_CMD, MALI_GPU_CMD_SOFT_RESET);
	mali_dsb();

	if (!mali_poll_reset_completed(false)) {
		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
			goto unwind_power_off;
		}
		uint32_t rawstat = mali_reg_rd32(MALI_GPU_INT_RAWSTAT);

		mali_log("mtk-mali: [Gate 5] FAIL: GPU_SOFT_RESET timeout (RAWSTAT=0x%08x)\n",
		    (unsigned int)rawstat);
		mali_info.last_error = MTK_MALI_ERR_RESET_TIMEOUT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}
	mali_reg_wr32(MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_RESET_COMPLETED);
	mali_dsb();
	mali_info.reset_completed = true;
	mali_log("mtk-mali: [Gate 5] GPU_SOFT_RESET completed; setting coherency=NONE (%u) and L2_PWRON=1\n",
	    (unsigned int)MALI_GPU_COHERENCY_NONE);

	mali_reg_wr32(MALI_GPU_COHERENCY_PROTOCOL, MALI_GPU_COHERENCY_NONE);
	mali_dsb();

	if (!mali_poll_l2_trans_idle(false)) {
		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
			goto unwind_power_off;
		}
		mali_log("mtk-mali: [Gate 5] FAIL: L2_PWRTRANS busy before L2_PWRON (0x%016llx)\n",
		    (unsigned long long)mali_reg_rd64(MALI_L2_PWRTRANS));
		mali_info.last_error = MTK_MALI_ERR_L2_ON_TIMEOUT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}

	mali_l2_powered_on = true;
	mali_reg_wr64(MALI_L2_PWRON, 1ULL);
	mali_dsb();

	if (!mali_poll_l2_ready_on(false)) {
		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
			goto unwind_power_off;
		}
		mali_log("mtk-mali: [Gate 5] FAIL: L2_PWRON timeout (L2_READY=0x%016llx PWRTRANS=0x%016llx)\n",
		    (unsigned long long)mali_reg_rd64(MALI_L2_READY),
		    (unsigned long long)mali_reg_rd64(MALI_L2_PWRTRANS));
		mali_info.last_error = MTK_MALI_ERR_L2_ON_TIMEOUT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}
	if (mali_is_quiesce_requested()) {
		mali_info.last_error = MTK_MALI_ERR_QUIESCED;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}

	mali_info.l2_ready_on = mali_reg_rd64(MALI_L2_READY);
	mali_info.shader_ready_on = mali_reg_rd64(MALI_SHADER_READY);
	mali_info.tiler_ready_on = mali_reg_rd64(MALI_TILER_READY);

#ifndef MTK_MALI_CSF_HOST_TEST
	if (mode >= 3u) {
		struct mtk_mali_sched *sched = NULL;
		struct mtk_mali_sched_config sched_cfg;
		struct mtk_mali_sched_stats sched_stats;
		int s_rc;
		uint32_t metal_arg = 0u;

		mali_info.reached_gate = 5u;
		mali_info.phase3_attempted = true;
		mali_log("mtk-mali: [Gate 5] L2 ON (L2_READY=0x%016llx SHADER_READY=0x%016llx TILER_READY=0x%016llx); keeping L2+GPUEB ON for Phase 3 Panthor MCU+Sched bring-up\n",
		    (unsigned long long)mali_info.l2_ready_on,
		    (unsigned long long)mali_info.shader_ready_on,
		    (unsigned long long)mali_info.tiler_ready_on);

		memset(&mali_p3_p2_ops, 0, sizeof(mali_p3_p2_ops));
		mali_p3_p2_ops.mali_mmio_base  = (uintptr_t)mali_mmio_va;
		mali_p3_p2_ops.mmio_rd32       = mali_p2_mmio_rd32;
		mali_p3_p2_ops.mmio_wr32       = mali_p2_mmio_wr32;
		mali_p3_p2_ops.delay_us        = mali_p2_delay_us;
		mali_p3_p2_ops.now_us          = mali_p2_now_us;
		mali_p3_p2_ops.log_line        = mali_p2_log_line;
		mali_p3_p2_ops.gpueb_power_off = mali_p2_gpueb_power_off;

		memset(&sched_cfg, 0, sizeof(sched_cfg));
		sched_cfg.ops                  = &mali_p3_p2_ops;
		{
			uint64_t fp_size = 0;
			const uint8_t *fp_data = hakios_image_file("fw", "mali_csffw.bin", &fp_size, NULL);
			if (fp_data != NULL && fp_size >= 64ULL) {
				sched_cfg.fw_data = fp_data;
				sched_cfg.fw_size = (size_t)fp_size;
				mali_log("mtk-mali: [Phase 3] using UEFI FirmwarePack mali_csffw.bin (%llu B from Android vendor)\n",
				    (unsigned long long)fp_size);
			} else {
				sched_cfg.fw_data = mtk_mali_csffw_data;
				sched_cfg.fw_size = mtk_mali_csffw_size;
			}
		}
		sched_cfg.gpueb_shader_present = mali_info.effective_shader_present;
		sched_cfg.cntfrq_hz            = mali_read_cntfrq_hz();
		sched_cfg.timeout_us           = 1000000u;
		sched_cfg.num_opps             = mali_info.num_opps;
		{
			uint32_t async_arg = 1u;
			(void)PE_parse_boot_argn("mtk_mali_async", &async_arg, sizeof(async_arg));
			sched_cfg.async_submit = (async_arg != 0u);
		}
		sched_cfg.requested_opp        = -1;
		{
			uint32_t idle_ms = 250u;
			int32_t idle_opp = -1;
			(void)PE_parse_boot_argn("mtk_mali_idle_ms", &idle_ms, sizeof(idle_ms));
			(void)PE_parse_boot_argn("mtk_mali_idle_opp", &idle_opp, sizeof(idle_opp));
			sched_cfg.idle_opp_delay_ns = (uint64_t)idle_ms * 1000000ULL;
			sched_cfg.idle_opp_idx = idle_opp;
		}
		sched_cfg.set_opp_cb           = mali_p3_set_opp_cb;
		sched_cfg.read_temp_mc_cb      = mali_p3_read_temp_mc_cb;
		sched_cfg.completion_cb        = mali_p3_completion_cb;

		mali_log("mtk-mali: [Phase 3] booting CSF MCU (mali_csffw.bin %zu B, shader=0x%016llx, cntfrq=%u Hz) & initializing scheduler\n",
		    mtk_mali_csffw_size,
		    (unsigned long long)sched_cfg.gpueb_shader_present,
		    (unsigned int)sched_cfg.cntfrq_hz);

		/* Arm 20s reset-only TOPRGU watchdog across MCU boot -> IRQ attach -> HakiosPanthorStart() */
		hakios_mtk_toprgu_arm_watchdog(20u, "mtk-mali Phase 3 Panthor bring-up");

		s_rc = mtk_mali_sched_init(&sched, &sched_cfg);
		mali_info.phase3_mcu_status = mali_reg_rd32(MALI_MCU_STATUS);
		if (s_rc != MTK_PANTHOR_OK || sched == NULL) {
			mali_info.phase3_err = (int32_t)s_rc;
			mali_info.last_error = MTK_MALI_ERR_PHASE3_FAILED;
			mali_csf_status = MTK_MALI_STATUS_ERR_PHASE3;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Phase 3] FAIL: mtk_mali_sched_init err=%d mcu_status=%u (unwinding cleanly, MetalPluginName NOT published)\n",
			    s_rc, (unsigned int)mali_info.phase3_mcu_status);
			if (mali_is_mfg_powered_on()) {
				(void)mtk_mali_power_off_unwind(false, true);
			}
			hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 3 init failed");
			return;
		}

		mali_log("mtk-mali: [Phase 3] CSF MCU booted (mcu_status=%u) & GLB_PING OK; attaching GICv3 SPIs 584/585/586 (INTIDs 616/617/618)\n",
		    (unsigned int)mali_info.phase3_mcu_status);
		s_rc = mtk_mali_sched_attach_irqs(sched);
		if (s_rc != MTK_PANTHOR_OK) {
			mali_info.phase3_err = (int32_t)s_rc;
			mali_info.last_error = MTK_MALI_ERR_PHASE3_FAILED;
			mali_csf_status = MTK_MALI_STATUS_ERR_PHASE3;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Phase 3] FAIL: mtk_mali_sched_attach_irqs err=%d (unwinding cleanly, MetalPluginName NOT published)\n",
			    s_rc);
			(void)mtk_mali_sched_quiesce(sched);
			mtk_mali_sched_destroy(sched);
			if (mali_is_mfg_powered_on()) {
				(void)mtk_mali_power_off_unwind(false, true);
			}
			hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 3 irq attach failed");
			return;
		}
		mali_info.phase3_irqs_attached = true;

		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_PHASE3;
			mali_info.status = mali_csf_status;
			(void)mtk_mali_sched_quiesce(sched);
			mtk_mali_sched_destroy(sched);
			if (mali_is_mfg_powered_on()) {
				(void)mtk_mali_power_off_unwind(false, true);
			}
			hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 3 quiesced");
			return;
		}

		mali_set_active_sched(sched);
		mtk_mali_sched_get_ops(sched, &mali_p3_panthor_ops);
		HakiosPanthorStart(&mali_p3_panthor_ops);

		if (!HakiosPanthorReady() || mali_is_quiesce_requested()) {
			struct mtk_mali_sched *claimed = mali_claim_active_sched();

			mali_info.phase3_err = MTK_PANTHOR_ERR_IO;
			mali_info.last_error = MTK_MALI_ERR_PHASE3_FAILED;
			mali_csf_status = MTK_MALI_STATUS_ERR_PHASE3;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Phase 3] FAIL: HakiosPanthorReady() == false (unwinding cleanly, MetalPluginName NOT published)\n");
			HakiosPanthorStop();
			if (claimed != NULL) {
				(void)mtk_mali_sched_quiesce(claimed);
				mtk_mali_sched_destroy(claimed);
			}
			if (mali_is_mfg_powered_on()) {
				(void)mtk_mali_power_off_unwind(false, true);
			}
			hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 3 panthor start failed");
			return;
		}

		memset(&sched_stats, 0, sizeof(sched_stats));
		mtk_mali_sched_get_stats(sched, &sched_stats);
		mali_info.reached_gate = 6u;
		mali_info.phase3_ready = true;
		mali_info.phase3_err = 0;
		mali_info.phase3_jobs_submitted = sched_stats.jobs_submitted;
		mali_info.phase3_jobs_completed = sched_stats.jobs_completed;
		mali_info.phase3_irqs_handled = sched_stats.job_irqs + sched_stats.mmu_irqs + sched_stats.gpu_irqs;
		mali_info.phase3_mmu_faults = sched_stats.mmu_faults;
		mali_info.last_error = MTK_MALI_ERR_NONE;
		mali_csf_status = MTK_MALI_STATUS_PHASE3_READY;
		mali_info.status = mali_csf_status;

		mali_log("mtk-mali: [Phase 3] READY (status=%d gpu_id=0x%08x opp=%u async=%u irqs=%u mcu=%u HakiosPanthor=UP)\n",
		    (int)mali_csf_status, (unsigned int)mali_csf_gpu_id,
		    (unsigned int)sched_stats.active_opp_idx,
		    (unsigned int)(sched_cfg.async_submit ? 1u : 0u),
		    (unsigned int)sched_stats.irqs_attached,
		    (unsigned int)mali_info.phase3_mcu_status);

		if (PE_parse_boot_argn("metal", &metal_arg, sizeof(metal_arg)) && metal_arg != 0u &&
		    !mali_is_quiesce_requested()) {
			hakios_accelerator_publish_metal("HakiosMetal", "HakiosMetalDevice");
			mali_info.phase3_metal_published = true;
			mali_log("mtk-mali: [Phase 3] metal=%u -> published HakiosMetal / HakiosMetalDevice on IOAcceleratorES\n",
			    (unsigned int)metal_arg);
		} else {
			mali_log("mtk-mali: [Phase 3] metal=%u -> leaving IOAcceleratorES MetalPluginName unpublished\n",
			    (unsigned int)metal_arg);
		}
		hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 3 Panthor ready");
		return;
	}
	if (mode == 2u) {
		struct mtk_mali_p2_ops p2_ops;
		struct mtk_mali_csf_selftest_cfg p2_cfg;
		struct mtk_mali_csf_selftest_result p2_res;
		int p2_rc;

		mali_info.reached_gate = 5u;
		mali_log("mtk-mali: [Gate 5] L2 ON (L2_READY=0x%016llx SHADER_READY=0x%016llx TILER_READY=0x%016llx); keeping L2+GPUEB ON for Phase 2 CSF MCU + SYNC_ADD64 self-test\n",
		    (unsigned long long)mali_info.l2_ready_on,
		    (unsigned long long)mali_info.shader_ready_on,
		    (unsigned long long)mali_info.tiler_ready_on);

		memset(&p2_ops, 0, sizeof(p2_ops));
		p2_ops.mali_mmio_base  = (uintptr_t)mali_mmio_va;
		p2_ops.mmio_rd32       = mali_p2_mmio_rd32;
		p2_ops.mmio_wr32       = mali_p2_mmio_wr32;
		p2_ops.delay_us        = mali_p2_delay_us;
		p2_ops.now_us          = mali_p2_now_us;
		p2_ops.log_line        = mali_p2_log_line;
		p2_ops.gpueb_power_off = mali_p2_gpueb_power_off;

		memset(&p2_cfg, 0, sizeof(p2_cfg));
		p2_cfg.ops                   = &p2_ops;
		p2_cfg.fw_data               = mtk_mali_csffw_data;
		p2_cfg.fw_size               = mtk_mali_csffw_size;
		p2_cfg.gpu_id                = mali_info.gpu_id;
		p2_cfg.mmu_features          = mali_info.mmu_features;
		p2_cfg.as_present            = mali_info.as_present;
		p2_cfg.shader_present        = mali_info.effective_shader_present;
		p2_cfg.tiler_present         = mali_info.tiler_present;
		p2_cfg.cntfrq_hz             = mali_read_cntfrq_hz();
		p2_cfg.timeout_us            = 1000000u;
		p2_cfg.teardown_l2_and_gpueb = true;

		memset(&p2_res, 0, sizeof(p2_res));
		mali_info.phase2_attempted = true;
		hakios_mtk_toprgu_arm_watchdog(20u, "mtk-mali Phase 2 selftest");
		p2_rc = mtk_mali_csf_selftest_run(&p2_cfg, &p2_res);

		/* Safety net: guarantee L2 + GPUEB MFG are powered OFF on every exit path */
		if (mali_is_mfg_powered_on()) {
			(void)mtk_mali_power_off_unwind(false, true);
		}
		hakios_mtk_toprgu_disarm_watchdog("mtk-mali Phase 2 selftest done");

		mali_info.phase2_err        = (int32_t)p2_rc;
		mali_info.phase2_sub_err    = (int32_t)p2_res.sub_err;
		mali_info.phase2_stage      = (uint32_t)p2_res.reached_stage;
		mali_info.fw_iface_version  = p2_res.iface_version;
		mali_info.fw_group_num      = p2_res.group_num;
		mali_info.fw_stream_num     = p2_res.stream_num;
		mali_info.fence_before      = p2_res.fence_before;
		mali_info.fence_after       = p2_res.fence_after;
		mali_info.cs_insert         = p2_res.cs_insert;
		mali_info.cs_extract        = p2_res.cs_extract;
		mali_info.cs_fault          = p2_res.cs_fault;
		mali_info.cs_fatal          = p2_res.cs_fatal;
		mali_info.phase2_mcu_status = p2_res.mcu_status;
		mali_info.l2_ready_off      = p2_res.l2_powered_off ? 0ULL : mali_info.l2_ready_on;

		if (p2_rc == MTK_MALI_ST_OK &&
		    p2_res.reached_stage == MTK_MALI_ST_STAGE_PASS &&
		    p2_res.fence_after == 1ULL &&
		    p2_res.l2_powered_off &&
		    p2_res.gpueb_powered_off) {
			mali_info.reached_gate = 6u;
			mali_info.phase2_pass = true;
			mali_csf_status = MTK_MALI_STATUS_PHASE2_PASS;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Phase 2] PASS -> kern.hakios.mali_csf=%d (gpu_id=0x%08x fw=%u.%u.%u groups=%u streams=%u extract=%llu/%llu fence=%llu->%llu)\n",
			    (int)mali_csf_status,
			    (unsigned int)mali_csf_gpu_id,
			    (unsigned int)MALI_CSF_IFACE_VER_MAJOR(p2_res.iface_version),
			    (unsigned int)MALI_CSF_IFACE_VER_MINOR(p2_res.iface_version),
			    (unsigned int)MALI_CSF_IFACE_VER_PATCH(p2_res.iface_version),
			    (unsigned int)p2_res.group_num,
			    (unsigned int)p2_res.stream_num,
			    (unsigned long long)p2_res.cs_extract,
			    (unsigned long long)p2_res.cs_insert,
			    (unsigned long long)p2_res.fence_before,
			    (unsigned long long)p2_res.fence_after);
		} else {
			mali_info.last_error = MTK_MALI_ERR_PHASE2_FAILED;
			mali_csf_status = MTK_MALI_STATUS_ERR_PHASE2;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Phase 2] FAIL (rc=%d stage=%u sub_err=%d fault=0x%x fatal=0x%x extract=%llu/%llu fence=%llu->%llu td_csg=%u td_as1=%u td_mcu=%u td_l2=%u td_gpueb=%u)\n",
			    p2_rc, (unsigned int)p2_res.reached_stage, p2_res.sub_err,
			    (unsigned int)p2_res.cs_fault, (unsigned int)p2_res.cs_fatal,
			    (unsigned long long)p2_res.cs_extract, (unsigned long long)p2_res.cs_insert,
			    (unsigned long long)p2_res.fence_before, (unsigned long long)p2_res.fence_after,
			    (unsigned int)p2_res.csg_terminated, (unsigned int)p2_res.as1_disabled,
			    (unsigned int)p2_res.mcu_halted, (unsigned int)p2_res.l2_powered_off,
			    (unsigned int)p2_res.gpueb_powered_off);
		}
		return;
	}
#endif

	mali_log("mtk-mali: [Gate 5] L2 ON (L2_READY=0x%016llx SHADER_READY=0x%016llx TILER_READY=0x%016llx); powering OFF L2\n",
	    (unsigned long long)mali_info.l2_ready_on,
	    (unsigned long long)mali_info.shader_ready_on,
	    (unsigned long long)mali_info.tiler_ready_on);

	if (!mali_poll_l2_trans_idle(false)) {
		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
			goto unwind_power_off;
		}
		mali_log("mtk-mali: [Gate 5] FAIL: L2_PWRTRANS busy before L2_PWROFF (0x%016llx)\n",
		    (unsigned long long)mali_reg_rd64(MALI_L2_PWRTRANS));
		mali_info.last_error = MTK_MALI_ERR_L2_OFF_TIMEOUT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}

	mali_reg_wr64(MALI_L2_PWROFF, 1ULL);
	mali_dsb();

	if (!mali_poll_l2_off(false)) {
		if (mali_is_quiesce_requested()) {
			mali_info.last_error = MTK_MALI_ERR_QUIESCED;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
			goto unwind_power_off;
		}
		mali_log("mtk-mali: [Gate 5] FAIL: L2_PWROFF timeout (L2_READY=0x%016llx PWRTRANS=0x%016llx)\n",
		    (unsigned long long)mali_reg_rd64(MALI_L2_READY),
		    (unsigned long long)mali_reg_rd64(MALI_L2_PWRTRANS));
		mali_info.last_error = MTK_MALI_ERR_L2_OFF_TIMEOUT;
		mali_csf_status = MTK_MALI_STATUS_ERR_GATE5;
		goto unwind_power_off;
	}

	mali_l2_powered_on = false;
	mali_info.l2_ready_off = mali_reg_rd64(MALI_L2_READY);
	mali_info.reached_gate = 5u;
	gates1_to_5_ok = true;
	mali_log("mtk-mali: [Gate 5] OK (L2 powered OFF cleanly, L2_READY=0x%016llx)\n",
	    (unsigned long long)mali_info.l2_ready_off);

	/* ======================== GATE 6: Mandatory Clean Unwind ======================== */
unwind_power_off:
	unwind_err = mtk_mali_power_off_unwind(false, !gates1_to_5_ok);
	if (gates1_to_5_ok) {
		if (unwind_err == MTK_MALI_ERR_NONE) {
			mali_info.reached_gate = 6u;
			mali_csf_status = MTK_MALI_STATUS_PHASE1_PASS;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Gate 6] OK -> Phase 1 PASS (status=%d, gpu_id=0x%08x)\n",
			    (int)mali_csf_status, (unsigned int)mali_csf_gpu_id);
			if (mode >= 2u) {
				mali_log("mtk-mali: Phase 2 MCU boot not enabled yet\n");
			}
		} else {
			mali_info.last_error = MTK_MALI_ERR_POWER_OFF;
			mali_csf_status = MTK_MALI_STATUS_ERR_GATE6;
			mali_info.status = mali_csf_status;
			mali_log("mtk-mali: [Gate 6] FAIL: CMD_POWER_CONTROL(0) err=%d\n",
			    (int)unwind_err);
		}
	} else {
		mali_info.status = mali_csf_status;
		mali_log("mtk-mali: [Gate 6] unwind CMD_POWER_CONTROL(0) %s (probe status=%d err=%d)\n",
		    (unwind_err == MTK_MALI_ERR_NONE) ? "OK" : "FAILED",
		    (int)mali_csf_status, (int)mali_info.last_error);
	}
}

/* --------------------------------------------------------------------------
 * Public Entry Points & Telemetry Accessors
 * -------------------------------------------------------------------------- */
#ifndef MTK_MALI_CSF_HOST_TEST
static void
mtk_mali_csf_thread(__unused void *arg, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "mtk-mali-csf");
	mtk_mali_csf_run_phase1(mali_requested_mode);
	thread_terminate(current_thread());
}
#endif

void
hakios_mtk_mali_csf_init(void)
{
	uint32_t mode = 0u;

	if (!mali_is_degas_board()) {
		return;
	}
	if (!mali_parse_boot_arg(&mode) || mode == 0u) {
		return;
	}

	mali_requested_mode = mode;
	mali_set_quiesce_requested(false);

#ifdef MTK_MALI_CSF_HOST_TEST
	mtk_mali_csf_run_phase1(mode);
#else
	thread_t thread = THREAD_NULL;

	if (kernel_thread_start(mtk_mali_csf_thread, NULL, &thread) != KERN_SUCCESS) {
		mali_log("mtk-mali: kernel_thread_start failed\n");
		return;
	}
	thread_deallocate(thread);
#endif
}

static void
mali_quiesce_reprint_summary(void)
{
	if (mali_quiesce_summary_emitted) {
		return;
	}
	mali_quiesce_summary_emitted = true;
	mali_dsb();

	mali_log("mtk-mali: [quiesce 1/4] status=%d reached_gate=%u last_error=%d ipi_magic=0x%08x num_opps=%u cur_khz=%u\n",
	    (int)mali_info.status,
	    (unsigned int)mali_info.reached_gate,
	    (int)mali_info.last_error,
	    (unsigned int)mali_info.ipi_magic,
	    (unsigned int)mali_info.num_opps,
	    (unsigned int)mali_info.cur_khz);
	mali_log("mtk-mali: [quiesce 2/4] gpu_id=0x%08x va_bits=%u pa_bits=%u gpueb_shader=0x%08x raw_shader=0x%016llx\n",
	    (unsigned int)mali_info.gpu_id,
	    (unsigned int)mali_info.va_bits,
	    (unsigned int)mali_info.pa_bits,
	    (unsigned int)mali_info.gpueb_shader_present,
	    (unsigned long long)mali_info.raw_shader_present);
	mali_log("mtk-mali: [quiesce 3/4] l2_ready=0x%016llx->0x%016llx mode=%u reset=%u unwind=%u/%u\n",
	    (unsigned long long)mali_info.l2_ready_on,
	    (unsigned long long)mali_info.l2_ready_off,
	    (unsigned int)mali_info.mode,
	    (unsigned int)mali_info.reset_completed,
	    (unsigned int)mali_info.unwind_attempted,
	    (unsigned int)mali_info.unwind_ok);
	if (mali_info.phase3_attempted) {
		mali_log("mtk-mali: [quiesce 4/4] phase3_err=%d mcu=%u panthor_ready=%u metal_published=%u jobs_submitted=%llu jobs_completed=%llu jobs_failed=%llu irqs_handled=%llu mmu_faults=%llu cs_faults=%llu cs_fatals=%llu tiler_oom=%llu resets=%llu opp_drops=%llu opp_boosts=%llu\n",
		    (int)mali_info.phase3_err,
		    (unsigned int)mali_info.phase3_mcu_status,
		    (unsigned int)(mali_info.phase3_ready ? 1u : 0u),
		    (unsigned int)(mali_info.phase3_metal_published ? 1u : 0u),
		    (unsigned long long)mali_info.phase3_jobs_submitted,
		    (unsigned long long)mali_info.phase3_jobs_completed,
		    (unsigned long long)mali_info.phase3_jobs_failed,
		    (unsigned long long)mali_info.phase3_irqs_handled,
		    (unsigned long long)mali_info.phase3_mmu_faults,
		    (unsigned long long)mali_info.phase3_cs_faults,
		    (unsigned long long)mali_info.phase3_cs_fatals,
		    (unsigned long long)mali_info.phase3_tiler_oom_events,
		    (unsigned long long)mali_info.phase3_gpu_resets,
		    (unsigned long long)mali_info.phase3_opp_idle_drops,
		    (unsigned long long)mali_info.phase3_opp_boosts);
	} else {
		mali_log("mtk-mali: [quiesce 4/4] phase2_err=%d sub=%d stage=%u phase2_fence=%llu->%llu phase2_mcu_status=%u\n",
		    (int)mali_info.phase2_err,
		    (int)mali_info.phase2_sub_err,
		    (unsigned int)mali_info.phase2_stage,
		    (unsigned long long)mali_info.fence_before,
		    (unsigned long long)mali_info.fence_after,
		    (unsigned int)mali_info.phase2_mcu_status);
	}
}

void
hakios_mtk_mali_csf_quiesce(void)
{
	mali_set_quiesce_requested(true);
	mali_dsb();
#ifndef MTK_MALI_CSF_HOST_TEST
	{
		struct mtk_mali_sched *sched = mali_claim_active_sched();

		if (sched != NULL) {
			struct mtk_mali_sched_stats st;
			bool irq_en = ml_get_interrupts_enabled();

			memset(&st, 0, sizeof(st));
			if (irq_en) {
				mtk_mali_sched_get_stats(sched, &st);
			} else {
				mtk_mali_sched_get_stats_unlocked(sched, &st);
			}
			mali_info.phase3_jobs_submitted = st.jobs_submitted;
			mali_info.phase3_jobs_completed = st.jobs_completed;
			mali_info.phase3_jobs_failed = st.jobs_failed;
			mali_info.phase3_irqs_handled = st.job_irqs + st.mmu_irqs + st.gpu_irqs;
			mali_info.phase3_mmu_faults = st.mmu_faults;
			mali_info.phase3_cs_faults = st.cs_faults;
			mali_info.phase3_cs_fatals = st.cs_fatals;
			mali_info.phase3_tiler_oom_events = st.tiler_oom_events;
			mali_info.phase3_gpu_resets = st.gpu_resets;
			mali_info.phase3_opp_idle_drops = st.opp_idle_drops;
			mali_info.phase3_opp_boosts = st.opp_boosts;

			if (irq_en) {
				mali_log("mtk-mali: quiescing active Phase 3 Panthor scheduler & IOKit service\n");
				hakios_accelerator_publish_metal(NULL, NULL);
				HakiosPanthorStop();
				(void)mtk_mali_sched_quiesce(sched);
				mtk_mali_sched_get_stats(sched, &st);
				mali_info.phase3_jobs_submitted = st.jobs_submitted;
				mali_info.phase3_jobs_completed = st.jobs_completed;
				mali_info.phase3_jobs_failed = st.jobs_failed;
				mali_info.phase3_irqs_handled = st.job_irqs + st.mmu_irqs + st.gpu_irqs;
				mali_info.phase3_mmu_faults = st.mmu_faults;
				mali_info.phase3_cs_faults = st.cs_faults;
				mali_info.phase3_cs_fatals = st.cs_fatals;
				mali_info.phase3_tiler_oom_events = st.tiler_oom_events;
				mali_info.phase3_gpu_resets = st.gpu_resets;
				mali_info.phase3_opp_idle_drops = st.opp_idle_drops;
				mali_info.phase3_opp_boosts = st.opp_boosts;
				if (st.l2_powered_off) {
					mali_info.l2_ready_off = 0ULL;
				}
			} else {
				mali_log("mtk-mali: emergency IRQ-off quiesce of Phase 3 Panthor scheduler\n");
				mtk_mali_sched_emergency_quiesce_irqoff(sched);
			}
		}
	}
#endif
	if (mali_is_mfg_powered_on()) {
		(void)mtk_mali_power_off_unwind(true, true);
	}
	if (mali_is_degas_board()) {
		mali_quiesce_reprint_summary();
	}
}

void
hakios_mtk_mali_hint_boost(void)
{
#ifndef MTK_MALI_CSF_HOST_TEST
	struct mtk_mali_sched *sched = NULL;

	if (!mali_info.phase3_ready || mali_is_quiesce_requested() || !ml_get_interrupts_enabled()) {
		return;
	}
	lck_spin_lock(&mali_csf_state_lock);
	if (!mali_quiesce_requested) {
		sched = mali_active_sched;
	}
	lck_spin_unlock(&mali_csf_state_lock);
	if (sched != NULL) {
		mtk_mali_sched_hint_boost(sched);
	}
#endif
}

int32_t
hakios_mtk_mali_csf_status(void)
{
	return mali_csf_status;
}

uint32_t
hakios_mtk_mali_csf_gpu_id(void)
{
	return mali_csf_gpu_id;
}

const struct mtk_mali_csf_info *
hakios_mtk_mali_csf_info(void)
{
	return &mali_info;
}

#ifdef MTK_MALI_CSF_HOST_TEST
void
mtk_mali_csf_host_set_ops(const struct mtk_mali_host_ops *ops)
{
	mali_host_ops = ops;
}

void
mtk_mali_csf_host_reset_state(void)
{
	mali_csf_status = MTK_MALI_STATUS_DISABLED;
	mali_csf_gpu_id = 0u;
	memset(&mali_info, 0, sizeof(mali_info));
	mali_gpueb_page_va = 0u;
	mali_gpr_va = 0u;
	mali_mbox_data_va = 0u;
	mali_mbox_ctl_va = 0u;
	mali_shmem_va = 0u;
	mali_therm_va = 0u;
	mali_mmio_va = 0u;
	mali_ipi_magic = 0u;
	mali_mbox_failed = false;
	mali_mfg_powered_on = false;
	mali_l2_powered_on = false;
	mali_quiesce_requested = false;
	mali_quiesce_summary_emitted = false;
	mali_requested_mode = 0u;
}
#endif
