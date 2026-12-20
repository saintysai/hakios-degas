/* SPDX-License-Identifier: MIT */
/*
 * MT6897 On-SoC Connsys (conninfra + MT6637 A-die) Phase 1 Bring-Up Driver
 * for HakiOS (Xiaomi 14T / degas).
 *
 * ARM64 XNU SAFETY:
 *   - Pure 32-bit MMIO reads/writes + explicit dsb sy barriers.
 *   - Strict software address/mask/opcode allowlists for MMIO, PMIC SID4, and SMC 0xc2000534.
 *   - ZERO ARM64 LSE/LDXR/STXR atomics, ZERO FP/NEON registers.
 *   - Compact stack frames via noinline log helper.
 *   - Spin-based microsecond waits (spin_us) matching Run 9I (never sleep_us(10)).
 *   - Mandatory reverse unwind on EVERY exit path + mtk_buttons.c warm-reset quiesce hook.
 */

#include "mtk_conninfra.h"

#ifdef MTK_CONNINFRA_HOST_TEST
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#elif defined(KERNEL)
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <stdarg.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_cpufreq.h"
#include "mtk_pmif.h"
#include "time.h"

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void ramoops_console_line(const char *s);
#endif

#define CONN_POLL_MAX_ITERS     100000u
#define CONN_POLL_STEP_US       10u
#define CONN_IP_POLL_TRIES      11u
#define CONN_IP_POLL_STEP_US    1000u
#define CONN_PWR_ON_DELAY_US    50u
#define CONN_RF_RAMP_DELAY_US   180u

static const uint32_t k_bp_off[4] = {
	MTK_CONN_BUS_SET0_OFF,
	MTK_CONN_BUS_SET1_OFF,
	MTK_CONN_BUS_SET0_OFF,
	MTK_CONN_BUS_SET1_OFF,
};

static const uint32_t k_bp_mask[4] = {
	1u << 25,
	2u,
	1u << 26,
	1u,
};

/* Exact installed consys_set_if_pinmux_mt6897_gen(enable=1) fields */
static const uint64_t k_pin_pa[4] = {
	MTK_CONN_GPIO_MODE_A_PA,
	MTK_CONN_GPIO_MODE_B_PA,
	MTK_CONN_IOCFG_A_PA,
	MTK_CONN_IOCFG_B_PA,
};

static const uint32_t k_pin_mask[4] = {
	0x77777777u,
	0x00000777u,
	0x001ff000u,
	0x0000000au,
};

static const uint32_t k_pin_val[4] = {
	0x11111111u,
	0x00000111u,
	0x00049000u,
	0x00000000u,
};

/* Exact MT6363 (SID 4) writable allowlist for common_power_ctrl */
static const uint16_t k_rf_addr[5] = {
	MTK_PMIC_REG_VRFIO18_SEL,
	MTK_PMIC_REG_VRFIO18_OPCFG,
	MTK_PMIC_REG_VRFIO18_EN,
	MTK_PMIC_REG_VCN13_OPCFG,
	MTK_PMIC_REG_VCN13_EN,
};

static const uint8_t k_rf_mask[5] = {
	0x0fu,
	0x80u,
	0x03u,
	0x80u,
	0x03u,
};

static const char *const k_fwpack_files[] = {
	"wifi.cfg",
	"conninfra.cfg",
	"soc7_0_ram_mcu_1_1_hdr.bin",
	"soc7_0_ram_mcu_1a_1_hdr.bin",
	"soc7_0_ram_mcu_1b_1_hdr.bin",
	"soc7_0_ram_wmmcu_1_1_hdr.bin",
	"soc7_0_ram_wmmcu_1b_t_1_hdr.bin",
};

static const char *const k_wf_rom_candidates[] = {
	"soc7_0_ram_wmmcu_1b_t_1_hdr.bin",
	"soc7_0_ram_wmmcu_1_1_hdr.bin",
};

static struct mtk_conninfra_result g_wifi_res;
static volatile bool g_wifi_active;
static bool g_wifi_initialized;

#ifdef MTK_CONNINFRA_HOST_TEST
static const struct mtk_conninfra_host_ops *g_host_ops;
#elif defined(KERNEL)
struct mtk_conn_page {
	uint64_t    pa;
	vm_offset_t va;
};

static struct mtk_conn_page g_mmio_pages[] = {
	{ MTK_CONN_SPM_PA,         0 },
	{ MTK_CONN_BUS_PA,         0 },
	{ MTK_CONN_INFRACFG_AO_PA, 0 },
	{ MTK_CONN_SRCLKEN_RC_PA,  0 },
	{ MTK_CONN_GPIO_PA,        0 },
	{ MTK_CONN_IOCFG_RT_PA,    0 },
	{ MTK_CONN_INFRA_CFG_PA,   0 },
	{ MTK_CONN_HOST_CSR_PA,    0 },
};

static struct mtk_conn_page g_wf_mmio_pages[] = {
	{ MTK_CONN_RGU_ON_PA,        0 },
	{ MTK_CONN_CFG_ON_PA,        0 },
	{ MTK_CONN_CLKGEN_TOP_PA,    0 },
	{ MTK_WF_WFDMA0_PA,          0 },
	{ MTK_WF_MCU_BUS_CR_PA,      0 },
	{ MTK_WF_TOP_CFG_PA,         0 },
	{ MTK_WF_TOP_CFG_ON_PA,      0 },
	{ MTK_WF_TOP_SLPPROT_ON_PA,  0 },
	{ MTK_WF_MCU_CONFG_LS_PA,    0 },
	{ MTK_WF_AP2WF_REMAP1_PA,    0 },
};

static vm_offset_t g_wf_emi_va;

static bool
conn_map_pages(uint32_t mode)
{
	for (size_t i = 0; i < sizeof(g_mmio_pages) / sizeof(g_mmio_pages[0]); i++) {
		if (g_mmio_pages[i].va == 0) {
			g_mmio_pages[i].va = ml_io_map((vm_offset_t)g_mmio_pages[i].pa, 0x1000u);
			if (g_mmio_pages[i].va == 0) {
				return false;
			}
		}
	}
	if (mode >= 2u && g_wf_emi_va == 0) {
		g_wf_emi_va = ml_io_map((vm_offset_t)MTK_WF_ROM_EMI_PA, (vm_size_t)MTK_WF_ROM_EMI_SIZE);
	}
	if (mode >= 3u) {
		for (size_t i = 0; i < sizeof(g_wf_mmio_pages) / sizeof(g_wf_mmio_pages[0]); i++) {
			if (g_wf_mmio_pages[i].va == 0) {
				g_wf_mmio_pages[i].va = ml_io_map((vm_offset_t)g_wf_mmio_pages[i].pa, 0x1000u);
				if (g_wf_mmio_pages[i].va == 0) {
					return false;
				}
			}
		}
	}
	return true;
}

static vm_offset_t
conn_pa_to_va(uint64_t pa)
{
	uint64_t base = pa & ~0xfffULL;
	uint64_t off = pa & 0xfffULL;
	for (size_t i = 0; i < sizeof(g_mmio_pages) / sizeof(g_mmio_pages[0]); i++) {
		if (g_mmio_pages[i].pa == base && g_mmio_pages[i].va != 0) {
			return g_mmio_pages[i].va + (vm_offset_t)off;
		}
	}
	for (size_t i = 0; i < sizeof(g_wf_mmio_pages) / sizeof(g_wf_mmio_pages[0]); i++) {
		if (g_wf_mmio_pages[i].pa == base && g_wf_mmio_pages[i].va != 0) {
			return g_wf_mmio_pages[i].va + (vm_offset_t)off;
		}
	}
	return 0;
}
#endif

__attribute__((noinline))
static void
wifi_log(const char *fmt, ...)
{
	char buf[224];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops != NULL && g_host_ops->log_line != NULL) {
		g_host_ops->log_line(g_host_ops->ctx, buf);
	}
#elif defined(KERNEL)
	hakios_say("%s", buf);
#endif
}

static inline void
conn_dsb(void)
{
#ifdef MTK_CONNINFRA_HOST_TEST
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#elif defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static void
conn_delay_us(uint32_t us)
{
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops != NULL && g_host_ops->delay_us != NULL) {
		g_host_ops->delay_us(g_host_ops->ctx, us);
	}
#elif defined(KERNEL)
	spin_us(us);
#endif
}

/* Strict software MMIO allowlists */
static bool
conn_mmio_read_allowed(uint64_t pa)
{
	return pa == MTK_CONN_CFG_PA ||
	       pa == MTK_CONN_CTL_PA ||
	       pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_EN0_OFF) ||
	       pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY0_OFF) ||
	       pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_EN1_OFF) ||
	       pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY1_OFF) ||
	       pa == MTK_CONN_MIRROR0_PA ||
	       pa == MTK_CONN_MIRROR1_PA ||
	       pa == MTK_CONN_SRCLKEN_RC_CFG_PA ||
	       pa == MTK_CONN_INFRA_VER_PA ||
	       pa == MTK_CONN_HOST_OWN_PA ||
	       pa == k_pin_pa[0] || pa == k_pin_pa[1] ||
	       pa == k_pin_pa[2] || pa == k_pin_pa[3] ||
	       /* Phase 2 WFSYS registers (only accessed when mode >= 3) */
	       pa == MTK_CONN_RGU_WFSYS_ON_PA ||
	       pa == MTK_CONN_RGU_WF_CPU_RST_PA ||
	       pa == MTK_CONN_RGU_WF_SW_RST_PA ||
	       pa == MTK_CONN_CFG_ON_PWRCTL1_PA ||
	       pa == MTK_CONN_CFG_ON_C2W_SLP_PA ||
	       pa == MTK_CONN_CFG_ON_C2W_RDY_PA ||
	       pa == MTK_CONN_HOST_LPCTL_PA ||
	       pa == MTK_CONN_HOST_WF_FORCE_ON_PA ||
	       pa == MTK_CONN_HOST_WFSYS_PWR_PA ||
	       pa == MTK_CONN_HOST_MON_EN_PA ||
	       pa == MTK_CONN_HOST_MON_SEL_PA ||
	       pa == MTK_CONN_HOST_MON_OUT_PA ||
	       pa == MTK_WF_WFDMA0_INT_STA_PA ||
	       pa == MTK_WF_WFDMA0_INT_ENA_PA ||
	       pa == MTK_WF_WFDMA0_GLO_CFG_PA ||
	       pa == MTK_WF_TOP_CFG_IP_VER_PA ||
	       pa == MTK_WF_TOP_CFG_ON_ROM_IDX_PA ||
	       pa == MTK_WF_TOP_SLPPROT_RDY_PA ||
	       pa == MTK_WF_MCU_CONFG_LS_CTL_PA ||
	       pa == MTK_WF_AP2WF_REMAP1_0_PA ||
	       pa == MTK_WF_AP2WF_REMAP1_C_PA;
}

static bool
conn_mmio_write_allowed(uint64_t pa, uint32_t val)
{
	if (pa == MTK_CONN_CTL_PA) {
		return true;
	}
	if (pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_SET0_OFF) ||
	    pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_CLR0_OFF)) {
		return val == (1u << 25) || val == (1u << 26);
	}
	if (pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_SET1_OFF) ||
	    pa == (MTK_CONN_BUS_PA + MTK_CONN_BUS_CLR1_OFF)) {
		return val == 1u || val == 2u;
	}
	if (pa == k_pin_pa[0] || pa == k_pin_pa[1] ||
	    pa == k_pin_pa[2] || pa == k_pin_pa[3]) {
		return true;
	}
	/* Phase 2 WFSYS write allowlist (only reachable from mode >= 3 / unwind) */
	if (pa == MTK_CONN_RGU_WFSYS_ON_PA) {
		return (val & 0xffff0000u) == MTK_WF_RGU_KEY;
	}
	if (pa == MTK_CONN_RGU_WF_CPU_RST_PA ||
	    pa == MTK_CONN_RGU_WF_SW_RST_PA ||
	    pa == MTK_CONN_CFG_ON_C2W_SLP_PA ||
	    pa == MTK_CONN_CLKGEN_COEX0_PA ||
	    pa == MTK_CONN_CLKGEN_COEX1_PA ||
	    pa == MTK_CONN_HOST_LPCTL_PA ||
	    pa == MTK_CONN_HOST_IRQ_STAT_PA ||
	    pa == MTK_CONN_HOST_WF_FORCE_ON_PA ||
	    pa == MTK_CONN_HOST_MON_EN_PA ||
	    pa == MTK_CONN_HOST_MON_SEL_PA ||
	    pa == MTK_WF_MCU_BUS_REMAP_PA ||
	    pa == MTK_WF_MCU_CONFG_LS_CTL_PA ||
	    pa == MTK_WF_AP2WF_REMAP1_0_PA ||
	    pa == MTK_WF_AP2WF_REMAP1_C_PA) {
		return true;
	}
	return false;
}

static bool
conn_rd32(uint64_t pa, uint32_t *val)
{
	if (val == NULL || !conn_mmio_read_allowed(pa)) {
		return false;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->mmio_rd32 == NULL) {
		return false;
	}
	return g_host_ops->mmio_rd32(g_host_ops->ctx, pa, val) == 0;
#elif defined(KERNEL)
	vm_offset_t va = conn_pa_to_va(pa);
	if (va == 0) {
		return false;
	}
	conn_dsb();
	*val = rd(va);
	conn_dsb();
	return true;
#else
	(void)pa;
	return false;
#endif
}

static bool
conn_wr32(struct mtk_conninfra_result *r, uint64_t pa, uint32_t val)
{
	if (!conn_mmio_write_allowed(pa, val)) {
		return false;
	}
	/* Pinmux safety: refuse any write that alters unowned bits */
	for (unsigned i = 0; i < 4; i++) {
		if (pa == k_pin_pa[i]) {
			uint32_t cur = 0;
			if (!conn_rd32(pa, &cur)) {
				return false;
			}
			if (((cur ^ val) & ~k_pin_mask[i]) != 0u) {
				return false;
			}
		}
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->mmio_wr32 == NULL) {
		return false;
	}
	if (g_host_ops->mmio_wr32(g_host_ops->ctx, pa, val) != 0) {
		return false;
	}
#elif defined(KERNEL)
	vm_offset_t va = conn_pa_to_va(pa);
	if (va == 0) {
		return false;
	}
	conn_dsb();
	wr(va, val);
	conn_dsb();
#else
	(void)val;
	return false;
#endif
	if (r != NULL) {
		r->mmio_writes++;
	}
	return true;
}

static int
conn_pmif_init(void)
{
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->pmif_init == NULL) {
		return -1;
	}
	return g_host_ops->pmif_init(g_host_ops->ctx);
#elif defined(KERNEL)
	return mtk_pmif_init();
#else
	return -1;
#endif
}

static int
conn_pmif_rd8(uint8_t sid, uint16_t reg, uint8_t *val)
{
	if (val == NULL) {
		return -1;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->pmif_rd8 == NULL) {
		return -1;
	}
	return g_host_ops->pmif_rd8(g_host_ops->ctx, sid, reg, val);
#elif defined(KERNEL)
	return mtk_pmif_read_byte(sid, reg, val);
#else
	(void)sid;
	(void)reg;
	return -1;
#endif
}

/* Scoped MT6363 SID4 RF allowlisted update with readback verification */
static int
conn_pmif_rf_update(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t allowed = 0u;
	uint8_t before = 0u;
	uint8_t target;
	int err;

	for (unsigned i = 0; i < 5u; i++) {
		if (k_rf_addr[i] == reg) {
			allowed = k_rf_mask[i];
			break;
		}
	}
	if (allowed == 0u || mask == 0u || (mask & ~allowed) != 0u || (val & ~mask) != 0u) {
		return -1;
	}
	err = conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, reg, &before);
	if (err != 0) {
		return err;
	}
	target = (uint8_t)((before & (uint8_t)~mask) | val);
	if (target == before) {
		return 0;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->pmif_wr8_verified == NULL) {
		return -1;
	}
	return g_host_ops->pmif_wr8_verified(g_host_ops->ctx, MTK_CONN_PMIC_SID_MT6363, reg, target);
#elif defined(KERNEL)
	return mtk_pmif_write_byte_verified(MTK_CONN_PMIC_SID_MT6363, reg, target);
#else
	return -1;
#endif
}

static bool
conn_smc_allowed(uint32_t mode, uint32_t op, uint32_t a, uint32_t b)
{
	switch (op) {
	case MTK_CONNSYS_OP_INIT_ATF_DATA:
		return a == 0u && b == 1u;
	case MTK_CONNSYS_OP_POLL_CHIPID:
	case MTK_CONNSYS_OP_EMI_REMAP:
	case MTK_CONNSYS_OP_DDIE_CFG:
		return a == 0u && b == 0u;
	case MTK_CONNSYS_OP_SPI_MASTER_CFG:
	case MTK_CONNSYS_OP_ADIE_CFG:
		return a == 0u && b == 1u;
	case MTK_CONNSYS_OP_ADIE_TOP_CK_EN:
		return a <= 1u && b == 0u;
	case MTK_CONNSYS_OP_SPI_READ:
		return a == 5u && b == 0x2cu;
	case MTK_CONNSYS_OP_AFE_SW_PATCH:
	case MTK_CONNSYS_OP_AFE_WBG_CAL:
	case MTK_CONNSYS_OP_SUBSYS_PLL_INIT:
	case MTK_CONNSYS_OP_WAKEUP:
	case MTK_CONNSYS_OP_SLEEP:
	case MTK_CONNSYS_OP_THERMAL_QUERY:
		return mode >= 2u && a == 0u && b == 0u;
	case MTK_CONNSYS_OP_LOW_POWER_SET:
		return mode >= 2u && a == 0u && b == 8u;
	default:
		return false;
	}
}

static bool
conn_smc_invoke(uint32_t mode, struct mtk_conninfra_result *r,
    uint32_t op, uint32_t a, uint32_t b, uint64_t out[4])
{
	for (unsigned i = 0; i < 4u; i++) {
		out[i] = 0;
	}
	r->atf_op = op;
	if (!conn_smc_allowed(mode, op, a, b)) {
		r->code = MTK_WIFI_ERR_ATF_CALL;
		return false;
	}
	r->atf_touched = true;

#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->smc_call == NULL) {
		r->code = MTK_WIFI_ERR_ATF_CALL;
		return false;
	}
	if (g_host_ops->smc_call(g_host_ops->ctx, MTK_SIP_KERNEL_CONNSYS_CONTROL, op, a, b, out) != 0) {
		r->code = MTK_WIFI_ERR_ATF_CALL;
		return false;
	}
#elif defined(KERNEL) && (defined(__arm64__) || defined(__aarch64__))
	register uint64_t x0 __asm__("x0") = (uint64_t)MTK_SIP_KERNEL_CONNSYS_CONTROL;
	register uint64_t x1 __asm__("x1") = (uint64_t)op;
	register uint64_t x2 __asm__("x2") = (uint64_t)a;
	register uint64_t x3 __asm__("x3") = (uint64_t)b;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;

	conn_dsb();
	__asm__ volatile (
		"smc #0"
		: "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3),
		  "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7)
		:
		: "memory"
	);
	conn_dsb();
	out[0] = x0;
	out[1] = x1;
	out[2] = x2;
	out[3] = x3;
#else
	r->code = MTK_WIFI_ERR_ATF_CALL;
	return false;
#endif

	r->atf_status = out[0];
	/*
	 * Stock degas ATF (SHA256 ef838aa7...) executes OP0 and OP90 side effects
	 * then unconditionally returns w0 = 0xffffffff (-1). No other opcode does.
	 */
	uint32_t w0 = (uint32_t)out[0];
	if (w0 != 0u &&
	    !((op == MTK_CONNSYS_OP_INIT_ATF_DATA || op == MTK_CONNSYS_OP_ADIE_TOP_CK_EN) &&
	      w0 == 0xffffffffu)) {
		r->code = MTK_WIFI_ERR_ATF_CALL;
		return false;
	}
	return true;
}

static bool
conn_rmw_ctl(struct mtk_conninfra_result *r, uint32_t clear_bits, uint32_t set_bits)
{
	uint32_t v = 0;
	if (!conn_rd32(MTK_CONN_CTL_PA, &v)) {
		return false;
	}
	return conn_wr32(r, MTK_CONN_CTL_PA, (v & ~clear_bits) | set_bits);
}

static bool
conn_poll32(uint64_t pa, uint32_t mask, uint32_t want)
{
	for (uint32_t i = 0; i < CONN_POLL_MAX_ITERS; i++) {
		uint32_t v = 0;
		if (!conn_rd32(pa, &v)) {
			return false;
		}
		if ((v & mask) == want) {
			return true;
		}
		conn_delay_us(CONN_POLL_STEP_US);
	}
	return false;
}

static bool
conn_pins_prepare(struct mtk_conninfra_result *r)
{
	for (unsigned i = 0; i < 4u; i++) {
		if (!conn_rd32(k_pin_pa[i], &r->pins_before[i])) {
			return false;
		}
	}
	r->pins_owned = true;
	r->pins_restored = false;
	for (unsigned i = 0; i < 4u; i++) {
		uint32_t target = (r->pins_before[i] & ~k_pin_mask[i]) | k_pin_val[i];
		uint32_t after = 0;
		if (!conn_wr32(r, k_pin_pa[i], target) ||
		    !conn_rd32(k_pin_pa[i], &after) ||
		    (after & k_pin_mask[i]) != k_pin_val[i]) {
			return false;
		}
	}
	return true;
}

static bool
conn_pins_restore(struct mtk_conninfra_result *r)
{
	if (!r->pins_owned) {
		return true;
	}
	for (unsigned n = 0; n < 4u; n++) {
		unsigned i = 3u - n;
		uint32_t cur = 0, after = 0;
		uint32_t want = r->pins_before[i] & k_pin_mask[i];
		if (!conn_rd32(k_pin_pa[i], &cur)) {
			return false;
		}
		if (!conn_wr32(r, k_pin_pa[i], (cur & ~k_pin_mask[i]) | want)) {
			return false;
		}
		if (!conn_rd32(k_pin_pa[i], &after) || (after & k_pin_mask[i]) != want) {
			return false;
		}
	}
	r->pins_restored = true;
	return true;
}

static bool
conn_bus_protect(struct mtk_conninfra_result *r, bool enable)
{
	/* Linux set: forward 0..3; Linux clear: reverse 3..0 (BUS_PROT_IGN on clear) */
	for (unsigned n = 0; n < 4u; n++) {
		unsigned i = enable ? n : (3u - n);
		uint64_t wr_pa = MTK_CONN_BUS_PA + k_bp_off[i] + (enable ? 0u : 4u);
		uint64_t en_pa = MTK_CONN_BUS_PA + ((i & 1u) ? MTK_CONN_BUS_EN1_OFF : MTK_CONN_BUS_EN0_OFF);
		uint64_t rdy_pa = MTK_CONN_BUS_PA + ((i & 1u) ? MTK_CONN_BUS_RDY1_OFF : MTK_CONN_BUS_RDY0_OFF);
		uint32_t mask = k_bp_mask[i];

		if (!conn_wr32(r, wr_pa, mask)) {
			return false;
		}
		if (!conn_poll32(en_pa, mask, enable ? mask : 0u)) {
			return false;
		}
		if (enable && !conn_poll32(rdy_pa, mask, mask)) {
			return false;
		}
	}
	return true;
}

static bool
conn_domain_restore(struct mtk_conninfra_result *r)
{
	uint32_t en0 = 0, en1 = 0;

	r->stage = 90u;
	if (!conn_bus_protect(r, true)) {
		return false;
	}
	/* Linux SCPSYS power-off order: ISO -> !RST_B -> CLK_DIS -> !PWR_ON -> !PWR_ON_2ND */
	if (!conn_rmw_ctl(r, 0u, 1u << 1) ||
	    !conn_rmw_ctl(r, 1u << 0, 0u) ||
	    !conn_rmw_ctl(r, 0u, 1u << 4) ||
	    !conn_rmw_ctl(r, 1u << 2, 0u) ||
	    !conn_poll32(MTK_CONN_CTL_PA, 1u << 30, 0u) ||
	    !conn_rmw_ctl(r, 1u << 3, 0u) ||
	    !conn_poll32(MTK_CONN_CTL_PA, 1u << 31, 0u)) {
		return false;
	}
	if (!conn_rd32(MTK_CONN_CTL_PA, &r->ctl_after) ||
	    (r->ctl_after & MTK_CONN_CTL_STATE_MASK) != (r->ctl_before & MTK_CONN_CTL_STATE_MASK)) {
		return false;
	}
	if (!conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_EN0_OFF, &en0) ||
	    !conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_EN1_OFF, &en1)) {
		return false;
	}
	return (en0 & MTK_CONN_BUS_I_MASK) == MTK_CONN_BUS_I_MASK &&
	       (en1 & MTK_CONN_BUS_C_MASK) == MTK_CONN_BUS_C_MASK;
}

static bool
conn_rf_check_baseline(struct mtk_conninfra_result *r)
{
	for (unsigned i = 0; i < 5u; i++) {
		if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, k_rf_addr[i], &r->rf_before[i]) != 0) {
			r->code = MTK_WIFI_ERR_IO;
			return false;
		}
	}
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, MTK_PMIC_REG_VCN13_SEL, &r->rf_vcn13_sel) != 0 ||
	    conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, MTK_PMIC_REG_VCN13_CAL, &r->rf_vcn13_cal) != 0 ||
	    conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, MTK_PMIC_REG_VRFIO18_CAL, &r->rf_vrfio18_cal) != 0) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	(void)conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, MTK_PMIC_REG_COCLOCK, &r->pmic_coclock);

	/* Match hardware-verified degas cold baseline; refuse enabled rails or unknown calibration */
	if ((r->rf_before[2] & 0x03u) != 0u ||
	    (r->rf_before[4] & 0x03u) != 0u ||
	    ((r->rf_before[0] & 0x0fu) != 12u && (r->rf_before[0] & 0x0fu) != 11u) ||
	    (r->rf_vcn13_sel & 0x0fu) != 4u ||
	    (r->rf_vcn13_cal & 0x0fu) != 5u ||
	    (r->rf_vrfio18_cal & 0x0fu) != 2u) {
		r->code = MTK_WIFI_ERR_RF_BASELINE;
		return false;
	}
	return true;
}

static bool
conn_rf_prepare(struct mtk_conninfra_result *r)
{
	r->rf_owned = true;
	r->rf_restored = false;

	/* VRFIO18: selector 11 (1.7V nominal), OP_CFG bit7, enable bit0, 180us ramp, NORMAL bit1=0 */
	if (conn_pmif_rf_update(MTK_PMIC_REG_VRFIO18_SEL, 0x0fu, 11u) != 0 ||
	    conn_pmif_rf_update(MTK_PMIC_REG_VRFIO18_OPCFG, 0x80u, 0x80u) != 0 ||
	    conn_pmif_rf_update(MTK_PMIC_REG_VRFIO18_EN, 0x01u, 0x01u) != 0) {
		r->code = MTK_WIFI_ERR_RF_PREPARE;
		return false;
	}
	conn_delay_us(CONN_RF_RAMP_DELAY_US);

	/* VCN13: VRFIO18 NORMAL, VCN13 OP_CFG bit7, enable bit0, 180us ramp, NORMAL bit1=0 */
	if (conn_pmif_rf_update(MTK_PMIC_REG_VRFIO18_EN, 0x02u, 0x00u) != 0 ||
	    conn_pmif_rf_update(MTK_PMIC_REG_VCN13_OPCFG, 0x80u, 0x80u) != 0 ||
	    conn_pmif_rf_update(MTK_PMIC_REG_VCN13_EN, 0x01u, 0x01u) != 0) {
		r->code = MTK_WIFI_ERR_RF_PREPARE;
		return false;
	}
	conn_delay_us(CONN_RF_RAMP_DELAY_US);

	if (conn_pmif_rf_update(MTK_PMIC_REG_VCN13_EN, 0x02u, 0x00u) != 0) {
		r->code = MTK_WIFI_ERR_RF_PREPARE;
		return false;
	}

	for (unsigned i = 0; i < 5u; i++) {
		uint8_t v = 0u;
		uint8_t want = (i == 0u) ? 11u : ((i == 1u || i == 3u) ? 0x80u : 1u);
		if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, k_rf_addr[i], &v) != 0 ||
		    (v & k_rf_mask[i]) != want) {
			r->code = MTK_WIFI_ERR_RF_PREPARE;
			return false;
		}
	}
	return true;
}

static bool
conn_rf_restore(struct mtk_conninfra_result *r)
{
	if (!r->rf_owned) {
		return r->rf_restored;
	}
	/* Reverse order: VCN13 disable -> VCN13 OP_CFG -> VRFIO18 disable -> VRFIO18 OP_CFG -> VRFIO18 SEL */
	for (unsigned n = 0; n < 5u; n++) {
		unsigned i = 4u - n;
		uint8_t want = (uint8_t)(r->rf_before[i] & k_rf_mask[i]);
		uint8_t after = 0u;
		if (conn_pmif_rf_update(k_rf_addr[i], k_rf_mask[i], want) != 0 ||
		    conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6363, k_rf_addr[i], &after) != 0 ||
		    (after & k_rf_mask[i]) != want) {
			r->rf_restored = false;
			return false;
		}
	}
	r->rf_restored = true;
	return true;
}

static void
conn_probe_fwpack_and_mac(struct mtk_conninfra_result *r)
{
	r->fwpack_checked = (uint32_t)(sizeof(k_fwpack_files) / sizeof(k_fwpack_files[0]));
	r->fwpack_found = 0u;

	for (unsigned i = 0; i < r->fwpack_checked; i++) {
		uint64_t fsz = 0;
		bool ok = false;
#ifdef MTK_CONNINFRA_HOST_TEST
		if (g_host_ops != NULL && g_host_ops->fwpack_find != NULL) {
			ok = g_host_ops->fwpack_find(g_host_ops->ctx, k_fwpack_files[i], &fsz);
		}
#elif defined(KERNEL)
		const uint8_t *p = hakios_image_file("fw", k_fwpack_files[i], &fsz, NULL);
		ok = (p != NULL && fsz > 0ULL);
#endif
		if (ok) {
			r->fwpack_found++;
			wifi_log("mtk-wifi: [Gate 0] fwpack found %s (%llu B)\n",
			    k_fwpack_files[i], (unsigned long long)fsz);
		}
	}

#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops != NULL && g_host_ops->get_mac != NULL) {
		r->has_mac = g_host_ops->get_mac(g_host_ops->ctx, r->mac_addr);
	}
#elif defined(KERNEL)
	DTEntry chosen;
	const void *val = NULL;
	unsigned int len = 0;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-wifi0", &val, &len) == kSuccess &&
	    val != NULL && len >= 6u) {
		memcpy(r->mac_addr, val, 6u);
		r->has_mac = true;
	}
#endif
	if (r->has_mac) {
		wifi_log("mtk-wifi: [Gate 0] fwpack=%u/%u mac=%02x:%02x:%02x:%02x:%02x:%02x emi=0x%llx+0x%llx dma=0x%llx+0x%llx\n",
		    r->fwpack_found, r->fwpack_checked,
		    r->mac_addr[0], r->mac_addr[1], r->mac_addr[2],
		    r->mac_addr[3], r->mac_addr[4], r->mac_addr[5],
		    (unsigned long long)MTK_CONN_EMI_RESERVED_PA,
		    (unsigned long long)MTK_CONN_EMI_RESERVED_SIZE,
		    (unsigned long long)MTK_WIFI_DMA_EMI_PA,
		    (unsigned long long)MTK_WIFI_DMA_EMI_SIZE);
	} else {
		wifi_log("mtk-wifi: [Gate 0] fwpack=%u/%u mac=absent emi=0x%llx+0x%llx dma=0x%llx+0x%llx\n",
		    r->fwpack_found, r->fwpack_checked,
		    (unsigned long long)MTK_CONN_EMI_RESERVED_PA,
		    (unsigned long long)MTK_CONN_EMI_RESERVED_SIZE,
		    (unsigned long long)MTK_WIFI_DMA_EMI_PA,
		    (unsigned long long)MTK_WIFI_DMA_EMI_SIZE);
	}
}

static bool
conn_emi_rd32(uint32_t rel_off, uint32_t *val)
{
	if (val == NULL || (rel_off & 3u) != 0u || rel_off >= MTK_WF_ROM_EMI_SIZE) {
		return false;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->emi_rd32 == NULL) {
		return false;
	}
	return g_host_ops->emi_rd32(g_host_ops->ctx, rel_off, val) == 0;
#elif defined(KERNEL)
	if (g_wf_emi_va == 0) {
		return false;
	}
	conn_dsb();
	*val = rd(g_wf_emi_va + (vm_offset_t)rel_off);
	conn_dsb();
	return true;
#else
	return false;
#endif
}

static bool
conn_emi_wr32(uint32_t rel_off, uint32_t val)
{
	if ((rel_off & 3u) != 0u || rel_off >= MTK_WF_ROM_EMI_SIZE) {
		return false;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->emi_wr32 == NULL) {
		return false;
	}
	return g_host_ops->emi_wr32(g_host_ops->ctx, rel_off, val) == 0;
#elif defined(KERNEL)
	if (g_wf_emi_va == 0) {
		return false;
	}
	conn_dsb();
	wr(g_wf_emi_va + (vm_offset_t)rel_off, val);
	conn_dsb();
	return true;
#else
	(void)val;
	return false;
#endif
}

/* Scoped MT6368 SID5 VCN33_2 allowlisted update with readback verification */
static int
conn_pmif_vcn33_update(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t allowed = 0u;
	uint8_t before = 0u;
	uint8_t target;
	int err;

	if (reg == MTK_PMIC_REG_VCN33_2_VOSEL) {
		allowed = 0x0fu;
	} else if (reg == MTK_PMIC_REG_VCN33_2_CON0) {
		allowed = 0x03u;
	}
	if (allowed == 0u || mask == 0u || (mask & ~allowed) != 0u || (val & ~mask) != 0u) {
		return -1;
	}
	err = conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, reg, &before);
	if (err != 0) {
		return err;
	}
	target = (uint8_t)((before & (uint8_t)~mask) | val);
	if (target == before) {
		return 0;
	}
#ifdef MTK_CONNINFRA_HOST_TEST
	if (g_host_ops == NULL || g_host_ops->pmif_wr8_verified == NULL) {
		return -1;
	}
	return g_host_ops->pmif_wr8_verified(g_host_ops->ctx, MTK_CONN_PMIC_SID_MT6368, reg, target);
#elif defined(KERNEL)
	return mtk_pmif_write_byte_verified(MTK_CONN_PMIC_SID_MT6368, reg, target);
#else
	return -1;
#endif
}

static bool
conn_rmw32(struct mtk_conninfra_result *r, uint64_t pa, uint32_t mask, uint32_t val)
{
	uint32_t cur = 0u;
	if (!conn_rd32(pa, &cur)) {
		return false;
	}
	return conn_wr32(r, pa, (cur & ~mask) | (val & mask));
}

static bool
conn_wf_poll32(uint64_t pa, uint32_t mask, uint32_t expect, uint32_t tries, uint32_t step_us, uint32_t *last)
{
	uint32_t v = 0u;
	for (uint32_t i = 0; i < tries; i++) {
		if (!conn_rd32(pa, &v)) {
			if (last != NULL) {
				*last = v;
			}
			return false;
		}
		if ((v & mask) == expect) {
			if (last != NULL) {
				*last = v;
			}
			return true;
		}
		conn_delay_us(step_us);
	}
	if (last != NULL) {
		*last = v;
	}
	return false;
}

static void
conn_wf_ro_audit(struct mtk_conninfra_result *r)
{
	uint8_t v = 0u;
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_VOSEL, &v) == 0) {
		r->wf_vcn33_before[0] = v;
	}
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_VOCAL, &v) == 0) {
		r->wf_vcn33_before[1] = v;
	}
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_CON0, &v) == 0) {
		r->wf_vcn33_before[2] = v;
	}
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_MON, &v) == 0) {
		r->wf_vcn33_before[3] = v;
	}
	(void)conn_emi_rd32(0u, &r->wf_emi_w0);
	(void)conn_emi_rd32(MTK_WF_DATE_REL_OFS, &r->wf_emi_date0);
	r->wf_emi_preloaded = (r->wf_emi_w0 != 0u && r->wf_emi_w0 != 0xffffffffu);
	wifi_log("mtk-wifi: [Phase 2 RO] MT6368 VCN33_2 vsel=0x%02x vcal=0x%02x con0=0x%02x mon=0x%02x emi@0x%llx w0=0x%08x date0=0x%08x preloaded=%u\n",
	    r->wf_vcn33_before[0], r->wf_vcn33_before[1], r->wf_vcn33_before[2], r->wf_vcn33_before[3],
	    (unsigned long long)MTK_WF_ROM_EMI_PA, r->wf_emi_w0, r->wf_emi_date0, (unsigned)r->wf_emi_preloaded);
}

static bool
conn_wf_stage_rom_emi(struct mtk_conninfra_result *r)
{
	if (r->wf_emi_preloaded) {
		wifi_log("mtk-wifi: [Gate 7] ROM EMI already preloaded by LK (w0=0x%08x date0=0x%08x)\n",
		    r->wf_emi_w0, r->wf_emi_date0);
		return true;
	}
	const uint8_t *blob = NULL;
	uint64_t bsz = 0ULL;
	const char *chosen = NULL;
	for (unsigned i = 0; i < (unsigned)(sizeof(k_wf_rom_candidates) / sizeof(k_wf_rom_candidates[0])); i++) {
#ifdef MTK_CONNINFRA_HOST_TEST
		if (g_host_ops != NULL && g_host_ops->fwpack_read != NULL) {
			blob = g_host_ops->fwpack_read(g_host_ops->ctx, k_wf_rom_candidates[i], &bsz);
		}
#elif defined(KERNEL)
		blob = hakios_image_file("fw", k_wf_rom_candidates[i], &bsz, NULL);
#endif
		if (blob != NULL && bsz >= 16ULL && bsz <= (uint64_t)MTK_WF_COREDUMP_REL_OFS) {
			chosen = k_wf_rom_candidates[i];
			break;
		}
	}
	if (blob == NULL || chosen == NULL) {
		r->code = MTK_WIFI_ERR_WF_NO_ROM;
		wifi_log("mtk-wifi: [Gate 7] ROM EMI empty & no soc7_0_ram_wmmcu_* in fwpack; safe abort before WF CPU release\n");
		return false;
	}
	for (uint32_t off = 0; off < MTK_WF_COREDUMP_SIZE; off += 4u) {
		if (!conn_emi_wr32(MTK_WF_COREDUMP_REL_OFS + off, 0u)) {
			r->code = MTK_WIFI_ERR_IO;
			return false;
		}
	}
	uint32_t nwords = (uint32_t)(bsz >> 2);
	for (uint32_t i = 0; i < nwords; i++) {
		uint32_t w = (uint32_t)blob[i * 4u] |
		    ((uint32_t)blob[i * 4u + 1u] << 8) |
		    ((uint32_t)blob[i * 4u + 2u] << 16) |
		    ((uint32_t)blob[i * 4u + 3u] << 24);
		if (!conn_emi_wr32(i * 4u, w)) {
			r->code = MTK_WIFI_ERR_IO;
			return false;
		}
	}
	uint32_t w0 = 0u;
	if (!conn_emi_rd32(0u, &w0) || w0 == 0u || w0 == 0xffffffffu) {
		r->code = MTK_WIFI_ERR_WF_NO_ROM;
		return false;
	}
	r->wf_emi_w0 = w0;
	wifi_log("mtk-wifi: [Gate 7] staged %s (%llu B) to EMI 0x%llx w0=0x%08x\n",
	    chosen, (unsigned long long)bsz, (unsigned long long)MTK_WF_ROM_EMI_PA, w0);
	return true;
}

static bool
conn_wf_vcn33_restore(struct mtk_conninfra_result *r)
{
	if (!r->wf_vcn33_owned) {
		return r->wf_vcn33_restored;
	}
	uint8_t want_con0 = (uint8_t)(r->wf_vcn33_before[2] & 0x03u);
	uint8_t want_vsel = (uint8_t)(r->wf_vcn33_before[0] & 0x0fu);
	uint8_t after = 0u;
	if (conn_pmif_vcn33_update(MTK_PMIC_REG_VCN33_2_CON0, 0x03u, want_con0) != 0 ||
	    conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_CON0, &after) != 0 ||
	    (after & 0x03u) != want_con0) {
		r->wf_vcn33_restored = false;
		return false;
	}
	if (conn_pmif_vcn33_update(MTK_PMIC_REG_VCN33_2_VOSEL, 0x0fu, want_vsel) != 0 ||
	    conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_VOSEL, &after) != 0 ||
	    (after & 0x0fu) != want_vsel) {
		r->wf_vcn33_restored = false;
		return false;
	}
	r->wf_vcn33_restored = true;
	return true;
}

static bool
conn_wf_top_restore(struct mtk_conninfra_result *r)
{
	bool ok = true;
	if (r->wf_force_on) {
		if (!conn_rmw32(r, MTK_CONN_HOST_WF_FORCE_ON_PA, 1u, 0u)) {
			ok = false;
		}
		r->wf_force_on = false;
	}
	if (!r->wf_top_owned) {
		return ok && r->wf_top_restored;
	}
	uint32_t rgu_cur = 0u;
	if (!conn_rmw32(r, MTK_CONN_RGU_WF_CPU_RST_PA, 1u, 0u) ||
	    !conn_rmw32(r, MTK_CONN_RGU_WF_SW_RST_PA, 1u, 0u) ||
	    !conn_rd32(MTK_CONN_RGU_WFSYS_ON_PA, &rgu_cur) ||
	    !conn_wr32(r, MTK_CONN_RGU_WFSYS_ON_PA, MTK_WF_RGU_KEY | (rgu_cur & ~(0xffff0000u | (1u << 7)))) ||
	    !conn_rmw32(r, MTK_CONN_CFG_ON_C2W_SLP_PA, 1u, 1u)) {
		ok = false;
	}
	r->wf_top_restored = ok;
	return ok;
}

static bool
conn_wf_bringup_phase2(struct mtk_conninfra_result *r)
{
	uint32_t v = 0u;

	/* Gate 7.1: Enable MT6368 SID5 VCN33_2 (3.30V = 0x0D) with verified MON readback */
	r->stage = 70u;
	r->wf_vcn33_owned = true;
	r->wf_vcn33_restored = false;
	if (conn_pmif_vcn33_update(MTK_PMIC_REG_VCN33_2_VOSEL, 0x0fu, 0x0du) != 0 ||
	    conn_pmif_vcn33_update(MTK_PMIC_REG_VCN33_2_CON0, 0x03u, 0x01u) != 0) {
		r->code = MTK_WIFI_ERR_WF_VCN33;
		wifi_log("mtk-wifi: [Gate 7] MT6368 VCN33_2 write failed\n");
		return false;
	}
	conn_delay_us(500u);
	if (conn_pmif_rd8(MTK_CONN_PMIC_SID_MT6368, MTK_PMIC_REG_VCN33_2_MON, &r->wf_vcn33_mon) != 0 ||
	    r->wf_vcn33_mon == 0u) {
		r->code = MTK_WIFI_ERR_WF_VCN33;
		wifi_log("mtk-wifi: [Gate 7] MT6368 VCN33_2_MON did not assert (mon=0x%02x)\n", r->wf_vcn33_mon);
		return false;
	}

	/* Gate 7.2: Wake conninfra for WF, enable COEX/PTA clkgen, power on WFSYS top */
	r->stage = 71u;
	if (!conn_rmw32(r, MTK_CONN_HOST_WF_FORCE_ON_PA, 1u, 1u)) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	r->wf_force_on = true;
	conn_delay_us(200u);
	if (!conn_wf_poll32(MTK_CONN_INFRA_VER_PA, 0xffffffffu, MTK_CONN_EXPECTED_IP_VER, 10u, 1000u, &v) ||
	    !conn_wf_poll32(MTK_CONN_CFG_ON_PWRCTL1_PA, 1u << 16, 1u << 16, 20u, 500u, &v)) {
		r->code = MTK_WIFI_ERR_WF_PWR_TIMEOUT;
		wifi_log("mtk-wifi: [Gate 7] conninfra WF force-on timeout v=0x%08x\n", v);
		return false;
	}
	if (!conn_wr32(r, MTK_CONN_CLKGEN_COEX0_PA, 0x01010101u) ||
	    !conn_wr32(r, MTK_CONN_CLKGEN_COEX1_PA, 0x00000101u) ||
	    !conn_rmw32(r, MTK_CONN_RGU_WF_CPU_RST_PA, 1u, 0u) ||
	    !conn_rmw32(r, MTK_CONN_CFG_ON_C2W_SLP_PA, 1u, 0u)) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	if (!conn_rd32(MTK_CONN_RGU_WFSYS_ON_PA, &v)) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	r->wf_top_owned = true;
	r->wf_top_restored = false;
	if (!conn_wr32(r, MTK_CONN_RGU_WFSYS_ON_PA, MTK_WF_RGU_KEY | (1u << 7) | (v & ~(0xffff0000u | (1u << 7)))) ||
	    !conn_rmw32(r, MTK_CONN_RGU_WF_SW_RST_PA, 1u, 1u)) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}

	r->stage = 72u;
	if (!conn_wf_poll32(MTK_CONN_HOST_WFSYS_PWR_PA, 1u << 30, 1u << 30, 50u, 500u, &v)) {
		r->code = MTK_WIFI_ERR_WF_PWR_TIMEOUT;
		wifi_log("mtk-wifi: [Gate 7] WFSYS_RGU_OFF timeout pwr=0x%08x\n", v);
		return false;
	}
	if (!conn_wf_poll32(MTK_CONN_CFG_ON_C2W_RDY_PA, (1u << 29) | (1u << 31), 0u, 100u, 500u, &v) ||
	    !conn_wf_poll32(MTK_WF_TOP_SLPPROT_RDY_PA, (1u << 23) | (1u << 21), 0u, 100u, 500u, &v)) {
		r->code = MTK_WIFI_ERR_WF_SLP_TIMEOUT;
		wifi_log("mtk-wifi: [Gate 7] WFSYS sleep protect timeout v=0x%08x\n", v);
		return false;
	}

	/* Gate 7.3 (WF-M1): WF_TOP_CFG_IP_VERSION */
	r->stage = 73u;
	bool ip_ok = false;
	for (uint32_t i = 0; i < 20u; i++) {
		if (!conn_rd32(MTK_WF_TOP_CFG_IP_VER_PA, &r->wf_ip_ver)) {
			r->code = MTK_WIFI_ERR_IO;
			return false;
		}
		if (r->wf_ip_ver != 0u && r->wf_ip_ver != 0xffffffffu && ((r->wf_ip_ver >> 24) == 0x02u)) {
			ip_ok = true;
			break;
		}
		conn_delay_us(500u);
	}
	if (!ip_ok) {
		r->code = MTK_WIFI_ERR_WF_IP_VER;
		wifi_log("mtk-wifi: [Gate 7] WF-M1 IP_VER invalid got=0x%08x\n", r->wf_ip_ver);
		return false;
	}

	/* Gate 7.4: WFSYS bus timeout, DEBUG_CTRL_AO, and ROM EMI verify/stage */
	r->stage = 74u;
	if (!conn_rmw32(r, MTK_WF_MCU_CONFG_LS_CTL_PA, 0x000000ffu, 0x00000003u) ||
	    !conn_rmw32(r, MTK_WF_MCU_CONFG_LS_CTL_PA, (1u << 28) | (1u << 31), (1u << 28) | (1u << 31)) ||
	    !conn_wr32(r, MTK_WF_MCU_BUS_REMAP_PA, 0x810f0000u) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_0_PA, 1u << 3, 1u << 3) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_0_PA, 1u << 9, 1u << 9) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_0_PA, 1u << 9, 0u) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_0_PA, 0xffff0000u, 0x04f50000u) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_C_PA, 1u << 8, 1u << 8) ||
	    !conn_rmw32(r, MTK_WF_AP2WF_REMAP1_0_PA, (1u << 4) | (1u << 3) | (1u << 2), (1u << 4) | (1u << 3) | (1u << 2))) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	if (!conn_wf_stage_rom_emi(r)) {
		return false;
	}

	/* Gate 7.5 (WF-M2): Route monitor flag, release WF CPU reset, poll 0x1D1E */
	r->stage = 75u;
	if (!conn_rmw32(r, MTK_CONN_HOST_MON_EN_PA, 1u, 1u) ||
	    !conn_rmw32(r, MTK_CONN_HOST_MON_SEL_PA, 0x1fu, 0x0cu) ||
	    !conn_rmw32(r, MTK_CONN_RGU_WF_CPU_RST_PA, 1u, 1u)) {
		r->code = MTK_WIFI_ERR_IO;
		return false;
	}
	bool rom_ok = conn_wf_poll32(MTK_CONN_HOST_MON_OUT_PA, 0xffffffffu, MTK_WF_MCU_ROM_DONE_EXPECT, 1000u, 1000u, &r->wf_monflg);
	(void)conn_rd32(MTK_WF_TOP_CFG_ON_ROM_IDX_PA, &r->wf_rom_idx);
	(void)conn_rmw32(r, MTK_CONN_HOST_WF_FORCE_ON_PA, 1u, 0u);
	r->wf_force_on = false;
	if (!rom_ok) {
		r->code = MTK_WIFI_ERR_WF_ROM_IDLE;
		wifi_log("mtk-wifi: [Gate 7] WF-M2 ROM idle timeout mon=0x%08x rom_idx=0x%08x\n",
		    r->wf_monflg, r->wf_rom_idx);
		return false;
	}

	/* Gate 7.6 (WF-M3): BN0_LPCTL DRV_OWN + WFDMA 0x18024000 telemetry */
	r->stage = 76u;
	if (!conn_wr32(r, MTK_CONN_HOST_LPCTL_PA, 1u << 1) ||
	    !conn_wf_poll32(MTK_CONN_HOST_LPCTL_PA, 1u << 2, 0u, 40u, 500u, &r->wf_lpctl)) {
		r->code = MTK_WIFI_ERR_WF_DRV_OWN;
		wifi_log("mtk-wifi: [Gate 7] WF-M3 BN0_LPCTL DRV_OWN timeout lpctl=0x%08x\n", r->wf_lpctl);
		return false;
	}
	(void)conn_wr32(r, MTK_CONN_HOST_IRQ_STAT_PA, 1u);
	(void)conn_rd32(MTK_WF_WFDMA0_INT_STA_PA, &r->wf_wfdma_sta);
	(void)conn_rd32(MTK_WF_WFDMA0_INT_ENA_PA, &r->wf_wfdma_ena);
	(void)conn_rd32(MTK_WF_WFDMA0_GLO_CFG_PA, &r->wf_wfdma_glo);
	r->wf_ok = true;
	wifi_log("mtk-wifi: [Gate 7] Phase 2 WFSYS PASS ip=0x%08x mon=0x%08x lpctl=0x%08x wfdma=0x%08x/0x%08x/0x%08x\n",
	    r->wf_ip_ver, r->wf_monflg, r->wf_lpctl, r->wf_wfdma_sta, r->wf_wfdma_ena, r->wf_wfdma_glo);
	return true;
}

static void
conn_unwind_all(struct mtk_conninfra_result *r)
{
	uint32_t state_check = 0;

	if (r->wf_top_owned || r->wf_force_on) {
		if (!conn_wf_top_restore(r)) {
			r->code = MTK_WIFI_ERR_RESTORE_FAIL;
		}
	}
	if (r->wf_vcn33_owned) {
		if (!conn_wf_vcn33_restore(r)) {
			r->code = MTK_WIFI_ERR_RESTORE_FAIL;
		}
	}

	if (r->conn_owned) {
		r->conn_restored = conn_domain_restore(r);
		if (r->conn_restored && r->pins_owned) {
			r->conn_restored = conn_pins_restore(r);
		}
		if (!r->conn_restored) {
			r->code = MTK_WIFI_ERR_RESTORE_FAIL;
		}
	} else {
		if (r->pins_owned) {
			r->pins_restored = conn_pins_restore(r);
			if (!r->pins_restored) {
				r->code = MTK_WIFI_ERR_RESTORE_FAIL;
			}
		}
		(void)conn_rd32(MTK_CONN_CTL_PA, &r->ctl_after);
	}

	/* Independently require CONN OFF before disabling RF PMIC rails */
	if (r->rf_owned) {
		bool conn_is_off = (!r->conn_owned || r->conn_restored) &&
		    conn_rd32(MTK_CONN_CTL_PA, &state_check) &&
		    (state_check & MTK_CONN_CTL_STATE_MASK) == MTK_CONN_CTL_STATE_OFF;
		if (conn_is_off) {
			if (!conn_rf_restore(r)) {
				r->code = MTK_WIFI_ERR_RESTORE_FAIL;
			}
		} else {
			r->rf_restored = false;
			r->code = MTK_WIFI_ERR_RESTORE_FAIL;
		}
	}
}

static int
conn_probe_core(uint32_t mode, struct mtk_conninfra_result *r)
{
	uint32_t state, init_i, init_c;
	uint64_t smc_out[4];

	memset(r, 0, sizeof(*r));
	r->mode = mode;
	r->rf_restored = true;
	r->conn_restored = true;
	r->pins_restored = true;
	r->wf_vcn33_restored = true;
	r->wf_top_restored = true;

	if (mode == 0u) {
		r->code = MTK_WIFI_DISABLED;
		return 0;
	}

	wifi_log("mtk-wifi: starting MT6897 Connsys Phase 1 probe (mtk_wifi=%u, target=soc7_0/MT6637)\n", mode);

	/* Gate 0: Read-only FirmwarePack & MAC inventory */
	r->stage = 0u;
	conn_probe_fwpack_and_mac(r);

	/* Gate 1: QEMU-safe SPM & PMIF liveness + cold baseline validation (read-only) */
	r->stage = 1u;
	(void)conn_rd32(MTK_CONN_SRCLKEN_RC_CFG_PA, &r->srclken_rc);
	if (!conn_rd32(MTK_CONN_CFG_PA, &r->spm_cfg) ||
	    !conn_rd32(MTK_CONN_CTL_PA, &r->ctl_before) ||
	    !conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_EN0_OFF, &r->bus_en_before[0]) ||
	    !conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_EN1_OFF, &r->bus_en_before[1]) ||
	    !conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY0_OFF, &r->bus_rdy_before[0]) ||
	    !conn_rd32(MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY1_OFF, &r->bus_rdy_before[1])) {
		r->code = MTK_WIFI_ERR_IO;
		wifi_log("mtk-wifi: [Gate 1] abort: SPM/IFR_BUS MMIO read failed\n");
		return -1;
	}
	r->ctl_after = r->ctl_before;

	if ((r->spm_cfg == 0u && r->ctl_before == 0u) ||
	    r->spm_cfg == 0xffffffffu || r->ctl_before == 0xffffffffu) {
		r->code = MTK_WIFI_ERR_QEMU_ABSENT;
		wifi_log("mtk-wifi: [Gate 1] SPM CONN absent/emulated (cfg=0x%08x ctl=0x%08x); safe QEMU/non-HW abort\n",
		    r->spm_cfg, r->ctl_before);
		return 0;
	}

	if (conn_pmif_init() != 0) {
		r->code = MTK_WIFI_ERR_PMIF_INIT;
		wifi_log("mtk-wifi: [Gate 1] PMIF SWINF2 unavailable; safe abort (zero writes)\n");
		return 0;
	}

	state = r->ctl_before & MTK_CONN_CTL_STATE_MASK;
	init_i = r->bus_en_before[0] & MTK_CONN_BUS_I_MASK;
	init_c = r->bus_en_before[1] & MTK_CONN_BUS_C_MASK;

	wifi_log("mtk-wifi: [Gate 1] SPM cfg=0x%08x ctl=0x%08x bus_en=0x%08x/0x%08x rc=0x%08x\n",
	    r->spm_cfg, r->ctl_before, r->bus_en_before[0], r->bus_en_before[1], r->srclken_rc);

	if (state != MTK_CONN_CTL_STATE_OFF) {
		r->code = MTK_WIFI_ERR_UNEXPECTED_STATE;
		wifi_log("mtk-wifi: [Gate 1] refuse non-OFF CONN_CTL=0x%08x (state=0x%08x)\n",
		    r->ctl_before, state);
		return -1;
	}
	if ((r->spm_cfg & 1u) == 0u) {
		r->code = MTK_WIFI_ERR_SPM_LOCKED;
		wifi_log("mtk-wifi: [Gate 1] refuse locked SPM CONN_CFG=0x%08x\n", r->spm_cfg);
		return -1;
	}
	if (!((init_i == 0u && init_c == 0u) ||
	      (init_i == MTK_CONN_BUS_I_MASK && init_c == MTK_CONN_BUS_C_MASK))) {
		r->code = MTK_WIFI_ERR_UNEXPECTED_STATE;
		wifi_log("mtk-wifi: [Gate 1] refuse partial bus-prot baseline en=0x%08x/0x%08x\n",
		    r->bus_en_before[0], r->bus_en_before[1]);
		return -1;
	}

	if (!conn_rf_check_baseline(r)) {
		wifi_log("mtk-wifi: [Gate 1] refuse MT6363 RF baseline code=%u sel=%02x/%02x cal=%02x/%02x en=%02x/%02x\n",
		    r->code, r->rf_before[0], r->rf_vcn13_sel, r->rf_vrfio18_cal,
		    r->rf_vcn13_cal, r->rf_before[2], r->rf_before[4]);
		return -1;
	}

	/* Enter active hardware ownership window */
	g_wifi_active = true;

	/* Gate 2: ATF OP0 init + RF power prepare (VRFIO18 + VCN13) */
	r->stage = 2u;
	wifi_log("mtk-wifi: [Gate 2] calling ATF OP0(0,1) + preparing MT6363 VRFIO18/VCN13\n");
	if (!conn_smc_invoke(mode, r, MTK_CONNSYS_OP_INIT_ATF_DATA, 0u, 1u, smc_out)) {
		wifi_log("mtk-wifi: [Gate 2] ATF OP0 failed status=0x%llx\n", (unsigned long long)r->atf_status);
		goto unwind;
	}
	if (!conn_rf_prepare(r)) {
		wifi_log("mtk-wifi: [Gate 2] MT6363 RF prepare failed code=%u\n", r->code);
		goto unwind;
	}

	/* Gate 3: Pinmux + SCPSYS CONN power-on + bus-prot clear + IP version verify */
	r->stage = 3u;
	wifi_log("mtk-wifi: [Gate 3] configuring GPIO/IOCFG pinmux & powering SCPSYS CONN domain\n");
	if (!conn_pins_prepare(r)) {
		r->code = MTK_WIFI_ERR_PINMUX;
		goto unwind;
	}

	r->conn_owned = true;
	r->conn_restored = false;
	r->stage = 10u;
	if (!conn_rmw_ctl(r, 0u, 1u << 2) ||
	    !conn_poll32(MTK_CONN_CTL_PA, 1u << 30, 1u << 30)) {
		r->code = MTK_WIFI_ERR_ACK_TIMEOUT;
		goto unwind;
	}
	conn_delay_us(CONN_PWR_ON_DELAY_US);
	if (!conn_rmw_ctl(r, 0u, 1u << 3) ||
	    !conn_poll32(MTK_CONN_CTL_PA, 1u << 31, 1u << 31)) {
		r->code = MTK_WIFI_ERR_ACK_TIMEOUT;
		goto unwind;
	}
	if (!conn_rmw_ctl(r, 1u << 4, 0u) ||
	    !conn_rmw_ctl(r, 1u << 1, 0u) ||
	    !conn_rmw_ctl(r, 0u, 1u << 0)) {
		r->code = MTK_WIFI_ERR_IO;
		goto unwind;
	}

	r->stage = 20u;
	if (!conn_bus_protect(r, false)) {
		r->code = MTK_WIFI_ERR_PROT_TIMEOUT;
		goto unwind;
	}
	if (!conn_rd32(MTK_CONN_MIRROR0_PA, &r->mirror[0]) ||
	    !conn_rd32(MTK_CONN_MIRROR1_PA, &r->mirror[1])) {
		r->code = MTK_WIFI_ERR_IO;
		goto unwind;
	}
	if ((r->mirror[0] & (1u << 25)) != 0u || (r->mirror[1] & 1u) != 0u) {
		r->code = MTK_WIFI_ERR_PROT_TIMEOUT;
		goto unwind;
	}

	r->stage = 30u;
	for (unsigned i = 0; i < CONN_IP_POLL_TRIES; i++) {
		if (i > 0u) {
			conn_delay_us(CONN_IP_POLL_STEP_US);
		}
		if (!conn_rd32(MTK_CONN_INFRA_VER_PA, &r->conn_ip_ver)) {
			r->code = MTK_WIFI_ERR_IO;
			goto unwind;
		}
		if (r->conn_ip_ver == MTK_CONN_EXPECTED_IP_VER) {
			break;
		}
	}
	if (r->conn_ip_ver != MTK_CONN_EXPECTED_IP_VER) {
		r->code = MTK_WIFI_ERR_IP_MISMATCH;
		wifi_log("mtk-wifi: [Gate 3] CONN IP mismatch got=0x%08x want=0x%08x\n",
		    r->conn_ip_ver, MTK_CONN_EXPECTED_IP_VER);
		goto unwind;
	}

	r->stage = 31u;
	if (!conn_rd32(MTK_CONN_HOST_OWN_PA, &r->host_csr_own)) {
		r->code = MTK_WIFI_ERR_IO;
		goto unwind;
	}
	wifi_log("mtk-wifi: [Gate 3] CONN ON OK ip=0x%08x host_csr=0x%08x mirrors=0x%08x/0x%08x\n",
	    r->conn_ip_ver, r->host_csr_own, r->mirror[0], r->mirror[1]);

	/* Gate 4: EL3 ATF Connsys config + dual-path MT6637 A-die identification */
	r->stage = 40u;
	wifi_log("mtk-wifi: [Gate 4] running ATF OP10/70/11/12/13 + RF-SPI OP90/20/90\n");
	if (!conn_smc_invoke(mode, r, MTK_CONNSYS_OP_POLL_CHIPID, 0u, 0u, smc_out) ||
	    !conn_smc_invoke(mode, r, MTK_CONNSYS_OP_EMI_REMAP, 0u, 0u, smc_out) ||
	    !conn_smc_invoke(mode, r, MTK_CONNSYS_OP_DDIE_CFG, 0u, 0u, smc_out) ||
	    !conn_smc_invoke(mode, r, MTK_CONNSYS_OP_SPI_MASTER_CFG, 0u, 1u, smc_out) ||
	    !conn_smc_invoke(mode, r, MTK_CONNSYS_OP_ADIE_CFG, 0u, 1u, smc_out)) {
		wifi_log("mtk-wifi: [Gate 4] ATF cfg failed op=%u status=0x%llx\n",
		    r->atf_op, (unsigned long long)r->atf_status);
		goto unwind;
	}

	r->adie_cfg_id = (uint32_t)smc_out[1];
	if (r->adie_cfg_id != MTK_CONN_EXPECTED_ADIE_ID) {
		r->code = MTK_WIFI_ERR_ADIE_ID;
		wifi_log("mtk-wifi: [Gate 4] OP13 A-die ID mismatch got=0x%08x want=0x%08x\n",
		    r->adie_cfg_id, MTK_CONN_EXPECTED_ADIE_ID);
		goto unwind;
	}

	/* Independent RF-SPI read of MT6637 A-die ID; always pair clock-on with clock-off */
	{
		uint32_t saved_code = MTK_WIFI_OK;
		uint32_t saved_op = 0u;
		uint64_t saved_status = 0;

		if (conn_smc_invoke(mode, r, MTK_CONNSYS_OP_ADIE_TOP_CK_EN, 1u, 0u, smc_out)) {
			if (conn_smc_invoke(mode, r, MTK_CONNSYS_OP_SPI_READ, 5u, 0x2cu, smc_out)) {
				r->adie_spi_id = (uint32_t)smc_out[1];
				if (r->adie_spi_id != r->adie_cfg_id) {
					r->code = MTK_WIFI_ERR_ADIE_ID;
				}
			}
		}
		saved_code = r->code;
		saved_op = r->atf_op;
		saved_status = r->atf_status;

		if (!conn_smc_invoke(mode, r, MTK_CONNSYS_OP_ADIE_TOP_CK_EN, 0u, 0u, smc_out)) {
			r->clock_off_failed = true;
			if (saved_code == MTK_WIFI_OK) {
				saved_code = MTK_WIFI_ERR_ATF_CALL;
				saved_op = r->atf_op;
				saved_status = r->atf_status;
			}
		}
		r->code = saved_code;
		r->atf_op = saved_op;
		r->atf_status = saved_status;
		if (r->code != MTK_WIFI_OK) {
			wifi_log("mtk-wifi: [Gate 4] RF-SPI verify failed code=%u op=%u cfg_id=0x%08x spi_id=0x%08x clk_off_fail=%u\n",
			    r->code, r->atf_op, r->adie_cfg_id, r->adie_spi_id, (unsigned)r->clock_off_failed);
			goto unwind;
		}
	}

	/* Gate 5: Opt-in mode>=2 extended conninfra init + thermal query */
	if (mode >= 2u) {
		r->stage = 50u;
		wifi_log("mtk-wifi: [Gate 5] mode>=2 probing OP14/15/16/17(0,8)/18/25/19\n");
		if (conn_smc_invoke(mode, r, MTK_CONNSYS_OP_AFE_SW_PATCH, 0u, 0u, smc_out) &&
		    conn_smc_invoke(mode, r, MTK_CONNSYS_OP_AFE_WBG_CAL, 0u, 0u, smc_out) &&
		    conn_smc_invoke(mode, r, MTK_CONNSYS_OP_SUBSYS_PLL_INIT, 0u, 0u, smc_out) &&
		    conn_smc_invoke(mode, r, MTK_CONNSYS_OP_LOW_POWER_SET, 0u, 8u, smc_out) &&
		    conn_smc_invoke(mode, r, MTK_CONNSYS_OP_WAKEUP, 0u, 0u, smc_out)) {
			if (conn_smc_invoke(mode, r, MTK_CONNSYS_OP_THERMAL_QUERY, 0u, 0u, smc_out)) {
				r->thermal_raw = (uint32_t)smc_out[0];
			}
			(void)conn_smc_invoke(mode, r, MTK_CONNSYS_OP_SLEEP, 0u, 0u, smc_out);
			r->ext_ok = (r->code == MTK_WIFI_OK);
		}
		wifi_log("mtk-wifi: [Gate 5] ext_ok=%u code=%u op=%u thermal=0x%08x\n",
		    (unsigned)r->ext_ok, r->code, r->atf_op, r->thermal_raw);
		conn_wf_ro_audit(r);
		if (mode >= 3u && r->ext_ok) {
			(void)conn_wf_bringup_phase2(r);
		}
	}

unwind:
	/* Gate 6: Mandatory full reverse unwind on EVERY exit path */
	conn_unwind_all(r);
	g_wifi_active = false;

	if (r->code == MTK_WIFI_OK && r->conn_restored && r->pins_restored && r->rf_restored &&
	    r->wf_top_restored && r->wf_vcn33_restored && !r->clock_off_failed) {
		wifi_log("mtk-wifi: Phase 1 PASS (ip=0x%08x csr=0x%08x adie=0x%08x spi=0x%08x fw=%u/%u ctl=0x%08x restored=1)\n",
		    r->conn_ip_ver, r->host_csr_own, r->adie_cfg_id, r->adie_spi_id,
		    r->fwpack_found, r->fwpack_checked, r->ctl_after);
		return 0;
	}

	wifi_log("mtk-wifi: Phase 1 FAIL code=%u stage=%u op=%u status=0x%llx ip=0x%08x adie=0x%08x spi=0x%08x restored=%u/%u/%u\n",
	    r->code, r->stage, r->atf_op, (unsigned long long)r->atf_status,
	    r->conn_ip_ver, r->adie_cfg_id, r->adie_spi_id,
	    (unsigned)r->conn_restored, (unsigned)r->pins_restored, (unsigned)r->rf_restored);
	return -1;
}

static void
conn_quiesce_core(void)
{
	if (g_wifi_active) {
		wifi_log("mtk-wifi: quiescing active Connsys Phase 1 probe\n");
		conn_unwind_all(&g_wifi_res);
		g_wifi_active = false;
	}
#ifdef KERNEL
	if (g_wifi_res.mode != 0u) {
		char qbuf[200];
		snprintf(qbuf, sizeof(qbuf),
		    "mtk-wifi: [quiesce] mode=%u code=%u stage=%u op=%u ip=0x%08x csr=0x%08x adie=0x%08x spi=0x%08x fw=%u/%u wf=%u(0x%08x/0x%08x) rest=%u/%u/%u/%u/%u\n",
		    g_wifi_res.mode, g_wifi_res.code, g_wifi_res.stage, g_wifi_res.atf_op,
		    g_wifi_res.conn_ip_ver, g_wifi_res.host_csr_own,
		    g_wifi_res.adie_cfg_id, g_wifi_res.adie_spi_id,
		    g_wifi_res.fwpack_found, g_wifi_res.fwpack_checked,
		    (unsigned)g_wifi_res.wf_ok, g_wifi_res.wf_ip_ver, g_wifi_res.wf_monflg,
		    (unsigned)g_wifi_res.conn_restored, (unsigned)g_wifi_res.pins_restored,
		    (unsigned)g_wifi_res.rf_restored, (unsigned)g_wifi_res.wf_top_restored,
		    (unsigned)g_wifi_res.wf_vcn33_restored);
		ramoops_console_line(qbuf);
	}
#endif
}

#ifdef MTK_CONNINFRA_HOST_TEST
void
mtk_conninfra_host_set_ops(const struct mtk_conninfra_host_ops *ops)
{
	g_host_ops = ops;
}

void
mtk_conninfra_host_reset_state(void)
{
	memset(&g_wifi_res, 0, sizeof(g_wifi_res));
	g_wifi_active = false;
	g_wifi_initialized = false;
}

int
mtk_conninfra_run_probe(uint32_t mode, struct mtk_conninfra_result *out)
{
	int rc = conn_probe_core(mode, &g_wifi_res);
	if (out != NULL) {
		*out = g_wifi_res;
	}
	return rc;
}

void
mtk_conninfra_run_quiesce(void)
{
	conn_quiesce_core();
}
#endif /* MTK_CONNINFRA_HOST_TEST */

#ifdef KERNEL
const struct mtk_conninfra_result *
hakios_mtk_wifi_result(void)
{
	return &g_wifi_res;
}

void
hakios_mtk_wifi_init(void)
{
	uint32_t mode = 0u;

	if (g_wifi_initialized) {
		return;
	}
	g_wifi_initialized = true;

	const struct hakios_board *b = hakios_board();
	if (b == NULL || b->name == NULL || strcmp(b->name, "degas-mt6897") != 0) {
		return;
	}
	(void)PE_parse_boot_argn("mtk_wifi", &mode, sizeof(mode));
	if (mode == 0u) {
		g_wifi_res.code = MTK_WIFI_DISABLED;
		return;
	}
	if (!conn_map_pages(mode)) {
		g_wifi_res.mode = mode;
		g_wifi_res.code = MTK_WIFI_ERR_IO;
		wifi_log("mtk-wifi: ml_io_map failed for MT6897 Connsys MMIO pages\n");
		return;
	}
	(void)conn_probe_core(mode, &g_wifi_res);
}

void
hakios_mtk_wifi_quiesce(void)
{
	conn_quiesce_core();
}

bool
hakios_mtk_hw_present(void)
{
	if (g_wifi_res.spm_cfg != 0u && g_wifi_res.spm_cfg != 0xffffffffu) {
		return true;
	}
	const struct mtk_cpufreq_result *cf = mtk_cpufreq_get_last_result();
	return cf != NULL && cf->domains_applied > 0u;
}
#endif /* KERNEL */
