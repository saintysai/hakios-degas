/* SPDX-License-Identifier: MIT */
/*
 * MT6897 mediatek,cpufreq-hw CSRAM Safe CPU Boost Driver for HakiOS (Xiaomi 14T / degas).
 * Default mode=2 caps: 2.00 / 2.80 / 3.00 GHz (hard max cap 3.10 GHz).
 *
 * ARM64 XNU SAFETY:
 *   - Pure 32-bit MMIO reads/writes + explicit dsb sy barriers.
 *   - ZERO ARM64 LSE/LDXR/STXR atomics, ZERO FP/NEON registers.
 *   - Compact stack frames (<= 512 B) via noinline log/format helpers.
 *   - Completely skipped when mtk_cpufreq=0 / absent or on non-degas boards (QEMU-safe).
 */

#include "mtk_cpufreq.h"

#ifdef MTK_CPUFREQ_HOST_TEST
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#elif defined(KERNEL)
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <stdarg.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

extern void ramoops_console_line(const char *s);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
#endif

struct mtk_cpufreq_domain_desc {
	uint32_t    mmio_off;
	const char *name;
	uint32_t    default_cap_khz;
	uint32_t    cpu_mask;
};

static const struct mtk_cpufreq_domain_desc k_domains[MTK_CPUFREQ_NUM_DOMAINS] = {
	{ MTK_CPUFREQ_DOM0_OFF, "A510 cpu0..3",    MTK_CPUFREQ_DEFAULT_CAP_LITTLE, 0x0Fu },
	{ MTK_CPUFREQ_DOM1_OFF, "A715 cpu4..6",    MTK_CPUFREQ_DEFAULT_CAP_BIG,    0x70u },
	{ MTK_CPUFREQ_DOM2_OFF, "A715-prime cpu7", MTK_CPUFREQ_DEFAULT_CAP_PRIME,  0x80u },
};

static uint32_t mtk_cpufreq_lut_khz[MTK_CPUFREQ_NUM_DOMAINS][MTK_CPUFREQ_MAX_LUT];
static struct mtk_cpufreq_result mtk_cpufreq_last_res;

const struct mtk_cpufreq_result *
mtk_cpufreq_get_last_result(void)
{
	return &mtk_cpufreq_last_res;
}

const uint32_t *
mtk_cpufreq_get_domain_lut(uint32_t domain)
{
	if (domain >= MTK_CPUFREQ_NUM_DOMAINS) {
		return NULL;
	}
	return mtk_cpufreq_lut_khz[domain];
}

uint32_t
mtk_cpufreq_rb_to_mhz(uint32_t domain, uint32_t rb_val)
{
	const struct mtk_cpufreq_domain_result *dr;

	if (domain >= MTK_CPUFREQ_NUM_DOMAINS) {
		return 0u;
	}
	dr = &mtk_cpufreq_last_res.domains[domain];
	if (mtk_cpufreq_last_res.mode_flag == 0u) {
		if (dr->gate1_ok && rb_val < dr->lut_count) {
			return mtk_cpufreq_lut_khz[domain][rb_val] / 1000u;
		}
		return 0u;
	}
	if (rb_val >= MTK_CPUFREQ_MIN_VALID_KHZ && rb_val <= MTK_CPUFREQ_MAX_VALID_KHZ) {
		return rb_val / 1000u;
	}
	if (dr->gate1_ok && rb_val < dr->lut_count) {
		return mtk_cpufreq_lut_khz[domain][rb_val] / 1000u;
	}
	return 0u;
}

static __attribute__((noinline, format(printf, 2, 3))) void
cpufreq_logf(const struct mtk_cpufreq_ops *ops, const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	if (ops == NULL || ops->log_line == NULL) {
		return;
	}
	va_start(ap, fmt);
	(void)vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	ops->log_line(ops->ctx, buf);
}

static inline uint32_t
cpufreq_rd32(const struct mtk_cpufreq_ops *ops, uint32_t off)
{
	return ops->rd32(ops->ctx, off);
}

static inline void
cpufreq_wr32(const struct mtk_cpufreq_ops *ops, uint32_t off, uint32_t val)
{
	ops->wr32(ops->ctx, off, val);
	if (ops->dsb != NULL) {
		ops->dsb(ops->ctx);
	}
}

uint32_t
mtk_cpufreq_clamp_cap_khz(uint32_t requested_khz, uint32_t default_khz)
{
	uint32_t cap = (requested_khz != 0u) ? requested_khz : default_khz;

	if (cap < MTK_CPUFREQ_MIN_VALID_KHZ) {
		cap = MTK_CPUFREQ_MIN_VALID_KHZ;
	}
	if (cap > MTK_CPUFREQ_HARD_MAX_CAP_KHZ) {
		cap = MTK_CPUFREQ_HARD_MAX_CAP_KHZ;
	}
	return cap;
}

static bool
cpufreq_parse_lut(const struct mtk_cpufreq_ops *ops, uint32_t dom_off,
    uint32_t lut_khz[MTK_CPUFREQ_MAX_LUT], uint32_t *out_count,
    int32_t *out_err_code, const char **out_err)
{
	uint32_t count = 0u;
	uint32_t i;

	memset(lut_khz, 0, sizeof(uint32_t) * MTK_CPUFREQ_MAX_LUT);
	for (i = 0u; i < MTK_CPUFREQ_MAX_LUT; i++) {
		uint32_t raw = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_LUT_BASE + (i * 4u));
		uint32_t khz = (raw & 0xfffu) * 1000u;

		if (khz == 0u) {
			break;
		}
		if (count > 0u && khz == lut_khz[count - 1u]) {
			break;
		}
		if (khz < MTK_CPUFREQ_MIN_VALID_KHZ || khz > MTK_CPUFREQ_MAX_VALID_KHZ) {
			*out_count = count;
			*out_err_code = MTK_CPUFREQ_ERR_LUT_RANGE;
			*out_err = "freq out of [100000, 3600000] kHz";
			return false;
		}
		if (count > 0u && khz > lut_khz[count - 1u]) {
			*out_count = count;
			*out_err_code = MTK_CPUFREQ_ERR_LUT_NON_MONO;
			*out_err = "LUT not strictly monotonic decreasing";
			return false;
		}
		lut_khz[count++] = khz;
	}

	*out_count = count;
	if (count < 2u || count > MTK_CPUFREQ_MAX_LUT) {
		*out_err_code = MTK_CPUFREQ_ERR_LUT_COUNT;
		*out_err = "LUT count < 2";
		return false;
	}
	*out_err_code = MTK_CPUFREQ_ERR_OK;
	*out_err = NULL;
	return true;
}

static uint32_t
cpufreq_select_opp_idx(const uint32_t lut_khz[MTK_CPUFREQ_MAX_LUT],
    uint32_t count, uint32_t cap_khz)
{
	uint32_t i;

	for (i = 0u; i < count; i++) {
		if (lut_khz[i] <= cap_khz) {
			return i;
		}
	}
	return count - 1u;
}

/*
 * Gate 2: Matching stock mediatek-cpufreq-hw.ko (0x93c..0xa34):
 *   1. Write +0x84 = 1 + dsb sy.
 *   2. Poll +0x8c up to timeout_us (250 us step) waiting for BOTH bit 0 (HW DVFS ready)
 *      AND bit 1 (SVS Smart Voltage Scaling ready): (hwst & 0x3) == 0x3.
 *   3. Only if timeout expires without 0x3, accept (hwst & 0x1) != 0 as a soft-pass
 *      (recording svs_ready = false); fail Gate 2 only if (hwst & 0x1) == 0.
 */
static bool
cpufreq_enable_domain_gate2(const struct mtk_cpufreq_ops *ops, uint32_t dom_off,
    uint32_t timeout_us, uint32_t *out_hw_state, bool *out_svs_ready)
{
	uint64_t start_us = (ops->now_us != NULL) ? ops->now_us(ops->ctx) : 0ULL;
	uint32_t elapsed_us = 0u;
	uint32_t hwst;

	cpufreq_wr32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_ENABLE, 1u);

	for (;;) {
		hwst = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_HW_STATE);
		if ((hwst & MTK_CPUFREQ_HW_STATE_FULL_READY) == MTK_CPUFREQ_HW_STATE_FULL_READY) {
			*out_hw_state = hwst;
			*out_svs_ready = true;
			return true;
		}
		if (ops->now_us != NULL) {
			uint64_t now = ops->now_us(ops->ctx);
			if (now >= start_us && (now - start_us) >= (uint64_t)timeout_us) {
				break;
			}
		} else {
			if (elapsed_us >= timeout_us) {
				break;
			}
			elapsed_us += MTK_CPUFREQ_HW_STATE_STEP_US;
		}
		if (ops->delay_us != NULL) {
			ops->delay_us(ops->ctx, MTK_CPUFREQ_HW_STATE_STEP_US);
		}
	}

	hwst = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_HW_STATE);
	*out_hw_state = hwst;
	*out_svs_ready = ((hwst & MTK_CPUFREQ_HW_STATE_FULL_READY) == MTK_CPUFREQ_HW_STATE_FULL_READY);
	return (hwst & MTK_CPUFREQ_HW_STATE_READY_MASK) != 0u;
}

int
mtk_cpufreq_run(const struct mtk_cpufreq_ops *ops,
    const struct mtk_cpufreq_config *cfg,
    struct mtk_cpufreq_result *out)
{
	struct mtk_cpufreq_result *res = &mtk_cpufreq_last_res;
	uint32_t timeout_us;
	uint32_t d;

	if (ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL || cfg == NULL) {
		return -1;
	}

	memset(res, 0, sizeof(*res));
	memset(mtk_cpufreq_lut_khz, 0, sizeof(mtk_cpufreq_lut_khz));
	res->mode = cfg->mode;
	if (cfg->mode == 0u) {
		if (out != NULL) {
			*out = *res;
		}
		return 0;
	}

	timeout_us = (cfg->hw_state_timeout_us != 0u) ?
	    cfg->hw_state_timeout_us : MTK_CPUFREQ_HW_STATE_TIMEOUT_US;

	res->mode_flag = cpufreq_rd32(ops, MTK_CPUFREQ_REG_MODE_FLAG);
	for (d = 0u; d < MTK_CPUFREQ_NUM_THERM_LIMITS; d++) {
		res->thermal_limits[d] = cpufreq_rd32(ops,
		    MTK_CPUFREQ_REG_THERM_LIMIT_0 + (d * 4u));
	}

	cpufreq_logf(ops,
	    "mtk_cpufreq: mode=%u csram_mode_flag=0x%x therm_limits=[0x%x, 0x%x, 0x%x, 0x%x]",
	    (unsigned int)cfg->mode,
	    (unsigned int)res->mode_flag,
	    (unsigned int)res->thermal_limits[0],
	    (unsigned int)res->thermal_limits[1],
	    (unsigned int)res->thermal_limits[2],
	    (unsigned int)res->thermal_limits[3]);

	for (d = 0u; d < MTK_CPUFREQ_NUM_DOMAINS; d++) {
		uint32_t *lut_khz = mtk_cpufreq_lut_khz[d];
		uint32_t dom_off = k_domains[d].mmio_off;
		struct mtk_cpufreq_domain_result *dr = &res->domains[d];
		const char *lut_err = NULL;

		dr->init_enable    = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_ENABLE);
		dr->init_perf      = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE);
		dr->init_hw_state  = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_HW_STATE);
		dr->final_hw_state = dr->init_hw_state;
		dr->readback_val   = dr->init_perf;

		dr->gate1_ok = cpufreq_parse_lut(ops, dom_off, lut_khz, &dr->lut_count,
		    &dr->err, &lut_err);
		if (dr->gate1_ok) {
			dr->lut_max_khz = lut_khz[0];
			dr->lut_min_khz = lut_khz[dr->lut_count - 1u];
			cpufreq_logf(ops,
			    "mtk_cpufreq: domain %u (%s): LUT %u entries [%u..%u kHz] init en=0x%x perf=0x%x hw=0x%x",
			    (unsigned int)d, k_domains[d].name,
			    (unsigned int)dr->lut_count,
			    (unsigned int)dr->lut_min_khz,
			    (unsigned int)dr->lut_max_khz,
			    (unsigned int)dr->init_enable,
			    (unsigned int)dr->init_perf,
			    (unsigned int)dr->init_hw_state);
		} else {
			cpufreq_logf(ops,
			    "mtk_cpufreq: domain %u (%s): Gate 1 FAIL (err=%d %s, count=%u) init en=0x%x perf=0x%x hw=0x%x; skipping",
			    (unsigned int)d, k_domains[d].name,
			    (int)dr->err,
			    (lut_err != NULL) ? lut_err : "invalid LUT",
			    (unsigned int)dr->lut_count,
			    (unsigned int)dr->init_enable,
			    (unsigned int)dr->init_perf,
			    (unsigned int)dr->init_hw_state);
			continue;
		}

		if (cfg->mode < 2u) {
			dr->err = MTK_CPUFREQ_ERR_PROBE_ONLY;
			continue;
		}

		dr->gate2_ok = cpufreq_enable_domain_gate2(ops, dom_off, timeout_us,
		    &dr->final_hw_state, &dr->svs_ready);
		if (!dr->gate2_ok) {
			dr->err = MTK_CPUFREQ_ERR_GATE2_TIMEOUT;
			cpufreq_logf(ops,
			    "mtk_cpufreq: domain %u (%s): Gate 2 FAIL (+0x8c=0x%x timeout %u us); skipping",
			    (unsigned int)d, k_domains[d].name,
			    (unsigned int)dr->final_hw_state,
			    (unsigned int)timeout_us);
			continue;
		}

		{
			uint32_t cap = mtk_cpufreq_clamp_cap_khz(cfg->cap_khz[d],
			    k_domains[d].default_cap_khz);
			uint32_t idx = cpufreq_select_opp_idx(lut_khz, dr->lut_count, cap);
			uint32_t target_khz = lut_khz[idx];
			uint32_t write_val = (res->mode_flag == 0u) ? idx : target_khz;

			dr->target_idx = idx;
			dr->target_khz = target_khz;
			dr->written_val = write_val;

			cpufreq_wr32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE, write_val);
			if (ops->delay_us != NULL) {
				ops->delay_us(ops->ctx, MTK_CPUFREQ_POST_WRITE_DELAY_US);
			}
			dr->readback_val = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE);
			if (dr->readback_val != write_val) {
				dr->retried_write = true;
				cpufreq_wr32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE, write_val);
				if (ops->delay_us != NULL) {
					ops->delay_us(ops->ctx, MTK_CPUFREQ_POST_WRITE_DELAY_US);
				}
				dr->readback_val = cpufreq_rd32(ops, dom_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE);
			}
			dr->err = MTK_CPUFREQ_ERR_OK;
			dr->applied = true;
			res->domains_applied++;

			cpufreq_logf(ops,
			    "mtk_cpufreq: domain %u (%s): %u kHz (idx=%u, mode=%u, svs=%u, retry=%u, rb=0x%x)",
			    (unsigned int)d, k_domains[d].name,
			    (unsigned int)dr->target_khz,
			    (unsigned int)dr->target_idx,
			    (unsigned int)res->mode_flag,
			    dr->svs_ready ? 1u : 0u,
			    dr->retried_write ? 1u : 0u,
			    (unsigned int)dr->readback_val);
		}
	}

	if (out != NULL) {
		*out = *res;
	}
	return 0;
}

__attribute__((noinline)) void
mtk_cpufreq_format_quiesce(const struct mtk_cpufreq_ops *live_ops,
    uint32_t inited, uint32_t live_cpu, uint32_t live_est_mhz,
    uint32_t boot_cpu, uint32_t boot_pre_mhz, uint32_t boot_post_mhz,
    char *line1, size_t line1_sz, char *line2, size_t line2_sz)
{
	const struct mtk_cpufreq_result *r = &mtk_cpufreq_last_res;
	const struct mtk_cpufreq_domain_result *d0 = &r->domains[0];
	const struct mtk_cpufreq_domain_result *d1 = &r->domains[1];
	const struct mtk_cpufreq_domain_result *d2 = &r->domains[2];
	uint32_t en[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t st[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t rb[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t mhz[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t therm[MTK_CPUFREQ_NUM_THERM_LIMITS] = { 0u, 0u, 0u, 0u };
	uint32_t i;

	if (line1 != NULL && line1_sz > 0u) {
		(void)snprintf(line1, line1_sz,
		    "mtk-cpufreq: [quiesce 1/2] init=%u mode=%u mflag=0x%x app=%u/3 lut=%u/%u/%u "
		    "d0=%u/%uM(st=0x%x->0x%x,rb=0x%x,e=%d) "
		    "d1=%u/%uM(st=0x%x->0x%x,rb=0x%x,e=%d) "
		    "d2=%u/%uM(st=0x%x->0x%x,rb=0x%x,e=%d)\n",
		    (unsigned int)inited,
		    (unsigned int)r->mode,
		    (unsigned int)r->mode_flag,
		    (unsigned int)r->domains_applied,
		    (unsigned int)d0->lut_count, (unsigned int)d1->lut_count, (unsigned int)d2->lut_count,
		    (unsigned int)(d0->target_khz / 1000u), (unsigned int)(d0->lut_max_khz / 1000u),
		    (unsigned int)d0->init_hw_state, (unsigned int)d0->final_hw_state,
		    (unsigned int)d0->readback_val, (int)d0->err,
		    (unsigned int)(d1->target_khz / 1000u), (unsigned int)(d1->lut_max_khz / 1000u),
		    (unsigned int)d1->init_hw_state, (unsigned int)d1->final_hw_state,
		    (unsigned int)d1->readback_val, (int)d1->err,
		    (unsigned int)(d2->target_khz / 1000u), (unsigned int)(d2->lut_max_khz / 1000u),
		    (unsigned int)d2->init_hw_state, (unsigned int)d2->final_hw_state,
		    (unsigned int)d2->readback_val, (int)d2->err);
	}

	if (live_ops != NULL && live_ops->rd32 != NULL) {
		for (i = 0u; i < MTK_CPUFREQ_NUM_DOMAINS; i++) {
			uint32_t off = k_domains[i].mmio_off;
			en[i]  = cpufreq_rd32(live_ops, off + MTK_CPUFREQ_REG_FREQ_ENABLE);
			rb[i]  = cpufreq_rd32(live_ops, off + MTK_CPUFREQ_REG_FREQ_PERF_STATE);
			st[i]  = cpufreq_rd32(live_ops, off + MTK_CPUFREQ_REG_FREQ_HW_STATE);
			mhz[i] = mtk_cpufreq_rb_to_mhz(i, rb[i]);
		}
		for (i = 0u; i < MTK_CPUFREQ_NUM_THERM_LIMITS; i++) {
			therm[i] = cpufreq_rd32(live_ops, MTK_CPUFREQ_REG_THERM_LIMIT_0 + (i * 4u));
		}
	}

	if (line2 != NULL && line2_sz > 0u) {
		(void)snprintf(line2, line2_sz,
		    "mtk-cpufreq: [quiesce 2/2] live "
		    "d0=%uM(en=%u,st=0x%x,rb=0x%x) "
		    "d1=%uM(en=%u,st=0x%x,rb=0x%x) "
		    "d2=%uM(en=%u,st=0x%x,rb=0x%x) "
		    "therm=[0x%x,0x%x,0x%x,0x%x] "
		    "cpu%u_est=%uM(boot_cpu%u:%uM->%uM)\n",
		    (unsigned int)mhz[0], (unsigned int)en[0], (unsigned int)st[0], (unsigned int)rb[0],
		    (unsigned int)mhz[1], (unsigned int)en[1], (unsigned int)st[1], (unsigned int)rb[1],
		    (unsigned int)mhz[2], (unsigned int)en[2], (unsigned int)st[2], (unsigned int)rb[2],
		    (unsigned int)therm[0], (unsigned int)therm[1], (unsigned int)therm[2], (unsigned int)therm[3],
		    (unsigned int)live_cpu, (unsigned int)live_est_mhz,
		    (unsigned int)boot_cpu, (unsigned int)boot_pre_mhz, (unsigned int)boot_post_mhz);
	}
}

/* =========================================================================
 * Run 9A Dynamic Load-Based Cooling Governor (mtk_cpufreq=3)
 *
 * Ascending virtual row vrow in [0..vtop] maps to descending MT6897 CSRAM LUT:
 *   opp_idx = (lut_count - 1) - vrow   (always >= dr->target_idx, never exceeds Gate 3 cap!)
 * Zero LSE/LLSC atomics, zero FP/NEON, compact stack frames <= 512 B.
 * ========================================================================= */

static inline uint32_t
gov_vrow_to_opp(const struct mtk_cpufreq_gov_domain *g, uint32_t vrow)
{
	if (vrow > g->vtop) {
		vrow = g->vtop;
	}
	return (g->lut_count - 1u) - vrow;
}

static inline uint32_t
gov_vrow_khz(const struct mtk_cpufreq_gov_domain *g, uint32_t vrow)
{
	return g->lut_khz[gov_vrow_to_opp(g, vrow)];
}

static uint32_t
gov_pct_to_vrow(const struct mtk_cpufreq_gov_domain *g, uint32_t pct)
{
	uint32_t target_khz;
	uint32_t vr;

	if (pct > 100u) {
		pct = 100u;
	}
	if (pct == 0u || g->vtop == 0u) {
		return 0u;
	}
	target_khz = (uint32_t)(((uint64_t)gov_vrow_khz(g, g->vtop) * (uint64_t)pct) / 100ULL);
	for (vr = 0u; vr < g->vtop; vr++) {
		if (gov_vrow_khz(g, vr) >= target_khz) {
			return vr;
		}
	}
	return g->vtop;
}

static uint32_t
gov_cap_khz_to_vrow(const struct mtk_cpufreq_gov_domain *g, uint32_t cap_khz)
{
	uint32_t vr;

	if (cap_khz < MTK_CPUFREQ_MIN_VALID_KHZ || cap_khz > MTK_CPUFREQ_MAX_VALID_KHZ) {
		return g->vtop;
	}
	for (vr = g->vtop; vr > 0u; vr--) {
		if (gov_vrow_khz(g, vr) <= cap_khz) {
			return vr;
		}
	}
	return 0u;
}

int
mtk_cpufreq_gov_init(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_result *res,
    const uint32_t luts[MTK_CPUFREQ_NUM_DOMAINS][MTK_CPUFREQ_MAX_LUT])
{
	uint32_t d;
	uint32_t enabled_cnt = 0u;

	if (gov == NULL) {
		return -1;
	}
	if (res == NULL) {
		res = &mtk_cpufreq_last_res;
	}
	memset(gov, 0, sizeof(*gov));
	gov->mode_flag = res->mode_flag;
	gov->hint_pct = MTK_CPUFREQ_GOV_HINT_PCT;
	gov->frame_pct = MTK_CPUFREQ_GOV_FRAME_PCT;

	for (d = 0u; d < MTK_CPUFREQ_NUM_DOMAINS; d++) {
		const struct mtk_cpufreq_domain_result *dr = &res->domains[d];
		struct mtk_cpufreq_gov_domain *gd = &gov->domains[d];
		const uint32_t *src_lut = (luts != NULL) ? luts[d] : mtk_cpufreq_lut_khz[d];
		uint32_t i;

		if (!dr->applied || dr->lut_count < 2u || dr->lut_count > MTK_CPUFREQ_MAX_LUT ||
		    dr->target_idx >= dr->lut_count) {
			continue;
		}
		gd->enabled = true;
		gd->cpu_mask = k_domains[d].cpu_mask;
		gd->lut_count = dr->lut_count;
		gd->target_idx = dr->target_idx;
		gd->vtop = (dr->lut_count - 1u) - dr->target_idx;
		for (i = 0u; i < dr->lut_count; i++) {
			gd->lut_khz[i] = src_lut[i];
		}
		gd->vrow = gd->vtop;
		gd->min_vrow_seen = gd->vtop;
		gd->max_vrow_seen = gd->vtop;
		gd->hint_vrow = gov_pct_to_vrow(gd, gov->hint_pct);
		gd->frame_vrow = gov_pct_to_vrow(gd, gov->frame_pct);
		enabled_cnt++;
	}

	if (enabled_cnt == 0u) {
		return -1;
	}
	gov->active = true;
	return 0;
}

void
mtk_cpufreq_gov_hint_touch(struct mtk_cpufreq_gov *gov, uint64_t now_ns)
{
	if (gov == NULL || !gov->active || gov->stopped != 0u || now_ns == 0ULL) {
		return;
	}
	gov->touch_at_ns = now_ns;
}

void
mtk_cpufreq_gov_hint_frame(struct mtk_cpufreq_gov *gov, uint64_t now_ns)
{
	uint64_t prev;
	const uint64_t frame_gap_ns = (uint64_t)MTK_CPUFREQ_GOV_FRAME_MS * 1000000ULL;

	if (gov == NULL || !gov->active || gov->stopped != 0u || now_ns == 0ULL) {
		return;
	}
	prev = gov->last_frame_ns;
	gov->last_frame_ns = now_ns;
	if (prev != 0ULL && now_ns >= prev && (now_ns - prev) <= frame_gap_ns) {
		gov->cont_frame_ns = now_ns;
	}
}

uint32_t
mtk_cpufreq_gov_step(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_ops *ops, uint64_t now_ns,
    const uint32_t busy_pct[MTK_CPUFREQ_MAX_CPUS],
    const uint32_t *therm_cap_khz)
{
	const uint64_t hint_ns = (uint64_t)MTK_CPUFREQ_GOV_HINT_MS * 1000000ULL;
	const uint64_t touch_ns = (uint64_t)MTK_CPUFREQ_GOV_TOUCH_MS * 1000000ULL;
	uint64_t t_at;
	uint64_t cf_at;
	bool touch_recent;
	bool cont_recent;
	bool touch_floor;
	bool frame_floor;
	uint32_t writes_this_step = 0u;
	uint32_t d;

	if (gov == NULL || !gov->active || gov->stopped != 0u ||
	    ops == NULL || ops->wr32 == NULL || busy_pct == NULL) {
		return 0u;
	}

	t_at = gov->touch_at_ns;
	cf_at = gov->cont_frame_ns;
	touch_recent = (t_at != 0ULL && now_ns >= t_at && (now_ns - t_at) < hint_ns);
	cont_recent = (cf_at != 0ULL && now_ns >= cf_at && (now_ns - cf_at) < hint_ns);
	touch_floor = touch_recent ||
	    (cont_recent && t_at != 0ULL && now_ns >= t_at && (now_ns - t_at) < touch_ns);
	frame_floor = (!touch_floor && cont_recent);

	gov->looks++;
	if (touch_floor) {
		gov->touch_looks++;
	} else if (frame_floor) {
		gov->frame_looks++;
	}

	for (d = 0u; d < MTK_CPUFREQ_NUM_DOMAINS; d++) {
		struct mtk_cpufreq_gov_domain *gd = &gov->domains[d];
		uint32_t most = 0u;
		uint32_t cur_khz;
		uint32_t need_khz;
		uint32_t want;
		uint32_t vcap;
		uint32_t new_vrow;
		uint32_t c;

		if (!gd->enabled) {
			continue;
		}

		for (c = 0u; c < MTK_CPUFREQ_MAX_CPUS; c++) {
			if (((gd->cpu_mask >> c) & 1u) != 0u) {
				uint32_t b = busy_pct[c];
				if (b > 100u) {
					b = 100u;
				}
				if (b > most) {
					most = b;
				}
			}
		}

		cur_khz = gov_vrow_khz(gd, gd->vrow);
		need_khz = (uint32_t)(((uint64_t)cur_khz * (uint64_t)most *
		    (uint64_t)MTK_CPUFREQ_GOV_HEADROOM_PCT) / 10000ULL);
		for (want = 0u; want < gd->vtop && gov_vrow_khz(gd, want) < need_khz; want++) {
		}
		if (most >= MTK_CPUFREQ_GOV_UP_BUSY) {
			want = gd->vtop;
		}
		if (touch_floor && want < gd->hint_vrow) {
			want = gd->hint_vrow;
		} else if (frame_floor && want < gd->frame_vrow) {
			want = gd->frame_vrow;
		}
		{
			uint32_t floor_khz = (d == 0u) ? MTK_CPUFREQ_GOV_MIN_KHZ_D0 :
			                     (d == 1u) ? MTK_CPUFREQ_GOV_MIN_KHZ_D1 :
			                                 MTK_CPUFREQ_GOV_MIN_KHZ_D2;
			while (want < gd->vtop && gov_vrow_khz(gd, want) < floor_khz) {
				want++;
			}
		}

		{
			uint32_t tcap = 0u;
			if (therm_cap_khz != NULL) {
				tcap = therm_cap_khz[d];
			} else if (ops->rd32 != NULL) {
				tcap = cpufreq_rd32(ops, MTK_CPUFREQ_REG_THERM_LIMIT_0 + (d * 4u));
			}
			vcap = gov_cap_khz_to_vrow(gd, tcap);
		}
		if (want > vcap) {
			want = vcap;
		}

		new_vrow = gd->vrow;
		if (want >= gd->vrow) {
			new_vrow = want;
			gd->down_looks = 0u;
			gd->down_most = 0u;
		} else if (gd->vrow > vcap) {
			/* Immediate thermal drop without waiting for 4-look hysteresis */
			new_vrow = vcap;
			gd->down_looks = 0u;
			gd->down_most = 0u;
		} else {
			if (want > gd->down_most) {
				gd->down_most = want;
			}
			gd->down_looks++;
			if (gd->down_looks >= MTK_CPUFREQ_GOV_DOWN_LOOKS) {
				new_vrow = gd->down_most;
				if (new_vrow > vcap) {
					new_vrow = vcap;
				}
				gd->down_looks = 0u;
				gd->down_most = 0u;
			}
		}

		if (new_vrow != gd->vrow) {
			uint32_t opp = gov_vrow_to_opp(gd, new_vrow);
			uint32_t wval = (gov->mode_flag == 0u) ? opp : gd->lut_khz[opp];

			cpufreq_wr32(ops, k_domains[d].mmio_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE, wval);
			if (new_vrow > gd->vrow) {
				gov->up_steps++;
			} else {
				gov->down_steps++;
			}
			gd->vrow = new_vrow;
			if (new_vrow < gd->min_vrow_seen) {
				gd->min_vrow_seen = new_vrow;
			}
			if (new_vrow > gd->max_vrow_seen) {
				gd->max_vrow_seen = new_vrow;
			}
			gov->writes++;
			writes_this_step++;
		}
	}

	return writes_this_step;
}

void
mtk_cpufreq_gov_quiesce(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_ops *ops)
{
	uint32_t d;

	if (gov == NULL) {
		return;
	}
	gov->stopped = 1u;
	if (ops != NULL && ops->dsb != NULL) {
		ops->dsb(ops->ctx);
	}
	if (!gov->active || ops == NULL || ops->wr32 == NULL) {
		return;
	}
	for (d = 0u; d < MTK_CPUFREQ_NUM_DOMAINS; d++) {
		struct mtk_cpufreq_gov_domain *gd = &gov->domains[d];
		uint32_t opp;
		uint32_t wval;

		if (!gd->enabled) {
			continue;
		}
		opp = gov_vrow_to_opp(gd, gd->vtop);
		wval = (gov->mode_flag == 0u) ? opp : gd->lut_khz[opp];
		cpufreq_wr32(ops, k_domains[d].mmio_off + MTK_CPUFREQ_REG_FREQ_PERF_STATE, wval);
		gd->vrow = gd->vtop;
	}
}

__attribute__((noinline)) void
mtk_cpufreq_format_gov_quiesce(const struct mtk_cpufreq_gov *gov,
    char *line, size_t line_sz)
{
	uint32_t min_mhz[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t cur_mhz[MTK_CPUFREQ_NUM_DOMAINS] = { 0u, 0u, 0u };
	uint32_t d;

	if (gov == NULL || line == NULL || line_sz == 0u) {
		return;
	}
	for (d = 0u; d < MTK_CPUFREQ_NUM_DOMAINS; d++) {
		const struct mtk_cpufreq_gov_domain *gd = &gov->domains[d];
		if (gd->enabled && gd->lut_count > 0u) {
			min_mhz[d] = gov_vrow_khz(gd, gd->min_vrow_seen) / 1000u;
			cur_mhz[d] = gov_vrow_khz(gd, gd->vrow) / 1000u;
		}
	}
	(void)snprintf(line, line_sz,
	    "mtk-cpufreq: [quiesce gov] active=%u looks=%llu writes=%llu up=%llu dn=%llu touch=%llu frame=%llu "
	    "min=%u/%u/%uM pre_restore=%u/%u/%uM\n",
	    gov->active ? 1u : 0u,
	    (unsigned long long)gov->looks,
	    (unsigned long long)gov->writes,
	    (unsigned long long)gov->up_steps,
		(unsigned long long)gov->down_steps,
	    (unsigned long long)gov->touch_looks,
	    (unsigned long long)gov->frame_looks,
	    (unsigned int)min_mhz[0], (unsigned int)min_mhz[1], (unsigned int)min_mhz[2],
	    (unsigned int)cur_mhz[0], (unsigned int)cur_mhz[1], (unsigned int)cur_mhz[2]);
}

#if defined(MTK_CPUFREQ_HOST_TEST)

uint32_t
mtk_cpufreq_measure_mhz(uint32_t *out_cpu)
{
	if (out_cpu != NULL) {
		*out_cpu = 0u;
	}
	return 0u;
}

#elif defined(KERNEL)

static vm_offset_t mtk_cpufreq_mmio_va;
static uint32_t    mtk_cpufreq_inited;
static uint32_t    mtk_cpufreq_boot_cpu;
static uint32_t    mtk_cpufreq_boot_pre_mhz;
static uint32_t    mtk_cpufreq_boot_post_mhz;
static bool        mtk_cpufreq_quiesce_dumped;
static struct mtk_cpufreq_gov mtk_cpufreq_kern_gov;

static uint32_t
mtk_cpufreq_kern_rd32(void *ctx, uint32_t off)
{
	vm_offset_t base = (vm_offset_t)(uintptr_t)ctx;
	return *(volatile uint32_t *)(base + (vm_offset_t)off);
}

static void
mtk_cpufreq_kern_wr32(void *ctx, uint32_t off, uint32_t val)
{
	vm_offset_t base = (vm_offset_t)(uintptr_t)ctx;
	*(volatile uint32_t *)(base + (vm_offset_t)off) = val;
}

static void
mtk_cpufreq_kern_dsb(void *ctx)
{
	(void)ctx;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
mtk_cpufreq_kern_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	spin_us(us);
}

static uint64_t
mtk_cpufreq_kern_now_us(void *ctx)
{
	(void)ctx;
	return now_us();
}

static __attribute__((noinline)) void
mtk_cpufreq_kern_log_line(void *ctx, const char *line)
{
	(void)ctx;
	hakios_say("%s\n", line);
}

/*
 * Pure integer CNTVCT_EL0 silicon MHz estimator:
 * 100,000 iterations of 16 serial dependent `add` instructions = 1,600,000 core cycles.
 * Zero FP/NEON, zero MMIO, zero LSE/LDXR/STXR, IRQ-off safe.
 */
__attribute__((noinline)) uint32_t
mtk_cpufreq_measure_mhz(uint32_t *out_cpu)
{
	uint64_t mpidr = 0ULL, freq = 0ULL, t0 = 0ULL, t1 = 0ULL;
	uint64_t acc = 0ULL, iters = 100000ULL;
	boolean_t intr = ml_set_interrupts_enabled(FALSE);

	__asm__ volatile ("mrs %0, mpidr_el1" : "=r"(mpidr));
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(freq));
	__asm__ volatile ("isb" ::: "memory");
	__asm__ volatile ("mrs %0, cntvct_el0" : "=r"(t0));
	__asm__ volatile (
		"1:\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"add %0, %0, #1\n\t"
		"subs %1, %1, #1\n\t"
		"b.ne 1b\n\t"
		: "+r"(acc), "+r"(iters)
		:
		: "cc"
	);
	__asm__ volatile ("isb" ::: "memory");
	__asm__ volatile ("mrs %0, cntvct_el0" : "=r"(t1));
	(void)ml_set_interrupts_enabled(intr);
	(void)acc;

	if (out_cpu != NULL) {
		uint32_t cpu = ((mpidr & (1ULL << 24)) != 0ULL) ?
		    (uint32_t)((mpidr >> 8) & 0xffULL) :
		    (uint32_t)(mpidr & 0xffULL);
		*out_cpu = cpu;
	}
	if (freq == 0ULL || t1 <= t0) {
		return 0u;
	}
	{
		uint64_t dt = t1 - t0;
		uint64_t mhz = (16ULL * freq + (dt * 5ULL)) / (dt * 10ULL);
		return (uint32_t)mhz;
	}
}

void
mtk_cpufreq_hint_kern(void)
{
	if (!mtk_cpufreq_kern_gov.active || mtk_cpufreq_kern_gov.stopped != 0u) {
		return;
	}
	mtk_cpufreq_gov_hint_touch(&mtk_cpufreq_kern_gov, now_us() * 1000ULL);
}

void
mtk_cpufreq_frame_kern(void)
{
	if (!mtk_cpufreq_kern_gov.active || mtk_cpufreq_kern_gov.stopped != 0u) {
		return;
	}
	mtk_cpufreq_gov_hint_frame(&mtk_cpufreq_kern_gov, now_us() * 1000ULL);
}

static __attribute__((noinline)) void
mtk_cpufreq_kern_gov_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MTK_CPUFREQ_MAX_CPUS];
	uint32_t busy_pct[MTK_CPUFREQ_MAX_CPUS];
	struct mtk_cpufreq_ops ops;
	uint64_t then;
	uint32_t ncpus;
	uint32_t i;

	thread_set_thread_name(current_thread(), "mtk-cpufreq-gov");
	memset(idle_before, 0, sizeof(idle_before));
	memset(&ops, 0, sizeof(ops));
	ops.ctx  = (void *)(uintptr_t)mtk_cpufreq_mmio_va;
	ops.rd32 = mtk_cpufreq_kern_rd32;
	ops.wr32 = mtk_cpufreq_kern_wr32;
	ops.dsb  = mtk_cpufreq_kern_dsb;

	ncpus = (topology != NULL && topology->num_cpus < MTK_CPUFREQ_MAX_CPUS) ?
	    topology->num_cpus : MTK_CPUFREQ_MAX_CPUS;
	then = mach_absolute_time();
	for (i = 0u; i < ncpus; i++) {
		uint64_t idle = 0ULL;
		if (ml_cpu_idle_time((int)i, &idle)) {
			idle_before[i] = idle;
		}
	}

	while (mtk_cpufreq_kern_gov.stopped == 0u) {
		uint64_t now;
		uint64_t dt;

		delay_for_interval(MTK_CPUFREQ_GOV_TICK_MS, NSEC_PER_MSEC);
		if (mtk_cpufreq_kern_gov.stopped != 0u) {
			break;
		}
		now = mach_absolute_time();
		dt = (now > then) ? (now - then) : 1ULL;
		memset(busy_pct, 0, sizeof(busy_pct));
		for (i = 0u; i < ncpus; i++) {
			uint64_t idle = 0ULL;
			uint64_t didle;
			uint64_t busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			didle = (idle >= idle_before[i]) ? (idle - idle_before[i]) : 0ULL;
			idle_before[i] = idle;
			busy = (dt > didle) ? (dt - didle) : 0ULL;
			busy_pct[i] = (uint32_t)((busy * 100ULL) / dt);
			if (busy_pct[i] > 100u) {
				busy_pct[i] = 100u;
			}
		}
		then = now;
		(void)mtk_cpufreq_gov_step(&mtk_cpufreq_kern_gov, &ops,
		    now_us() * 1000ULL, busy_pct, NULL);
	}
	(void)thread_terminate(current_thread());
}

void
mtk_cpufreq_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t mode = 0u;
	uint32_t cap_big = 0u;
	uint32_t post_cpu = 0u;
	struct mtk_cpufreq_ops ops;
	struct mtk_cpufreq_config cfg;

	if (board == NULL || strcmp(board->name, "degas-mt6897") != 0) {
		return;
	}
	mtk_cpufreq_boot_pre_mhz = mtk_cpufreq_measure_mhz(&mtk_cpufreq_boot_cpu);
	mtk_cpufreq_boot_post_mhz = mtk_cpufreq_boot_pre_mhz;

	if (!PE_parse_boot_argn("mtk_cpufreq", &mode, sizeof(mode)) || mode == 0u) {
		return;
	}
	if (mode > 3u) {
		mode = 3u;
	}

	if (mtk_cpufreq_mmio_va == 0) {
		mtk_cpufreq_mmio_va = ml_io_map(MTK_CPUFREQ_MMIO_PA, MTK_CPUFREQ_MMIO_SIZE);
		if (mtk_cpufreq_mmio_va == 0) {
			mtk_cpufreq_kern_log_line(NULL, "mtk_cpufreq: ml_io_map(0x0011b000, 0x2000) failed");
			return;
		}
	}

	memset(&ops, 0, sizeof(ops));
	ops.ctx      = (void *)(uintptr_t)mtk_cpufreq_mmio_va;
	ops.rd32     = mtk_cpufreq_kern_rd32;
	ops.wr32     = mtk_cpufreq_kern_wr32;
	ops.dsb      = mtk_cpufreq_kern_dsb;
	ops.delay_us = mtk_cpufreq_kern_delay_us;
	ops.now_us   = mtk_cpufreq_kern_now_us;
	ops.log_line = mtk_cpufreq_kern_log_line;

	memset(&cfg, 0, sizeof(cfg));
	cfg.mode = mode;
	cfg.cap_khz[0] = MTK_CPUFREQ_DEFAULT_CAP_LITTLE;
	cfg.cap_khz[1] = MTK_CPUFREQ_DEFAULT_CAP_BIG;
	cfg.cap_khz[2] = MTK_CPUFREQ_DEFAULT_CAP_PRIME;
	cfg.hw_state_timeout_us = MTK_CPUFREQ_HW_STATE_TIMEOUT_US;

	if (PE_parse_boot_argn("mtk_cpufreq_cap_big", &cap_big, sizeof(cap_big)) && cap_big != 0u) {
		uint32_t clamped = mtk_cpufreq_clamp_cap_khz(cap_big, MTK_CPUFREQ_DEFAULT_CAP_BIG);
		cfg.cap_khz[1] = clamped;
		cfg.cap_khz[2] = clamped;
	}

	mtk_cpufreq_inited = 1u;
	(void)mtk_cpufreq_run(&ops, &cfg, NULL);
	mtk_cpufreq_boot_post_mhz = mtk_cpufreq_measure_mhz(&post_cpu);
	cpufreq_logf(&ops, "mtk_cpufreq: boot CNTVCT_EL0 est cpu%u=%u MHz -> cpu%u=%u MHz",
	    (unsigned int)mtk_cpufreq_boot_cpu, (unsigned int)mtk_cpufreq_boot_pre_mhz,
	    (unsigned int)post_cpu, (unsigned int)mtk_cpufreq_boot_post_mhz);

	if (mode == 3u && mtk_cpufreq_last_res.domains_applied > 0u) {
		if (mtk_cpufreq_gov_init(&mtk_cpufreq_kern_gov, &mtk_cpufreq_last_res, NULL) == 0) {
			thread_t gov_thr = THREAD_NULL;
			if (kernel_thread_start(mtk_cpufreq_kern_gov_thread, NULL, &gov_thr) == KERN_SUCCESS) {
				thread_deallocate(gov_thr);
				cpufreq_logf(&ops,
				    "mtk_cpufreq: dynamic cooling governor started (tick=%ums down=%u touch=%u%% frame=%u%%)",
				    (unsigned int)MTK_CPUFREQ_GOV_TICK_MS,
				    (unsigned int)MTK_CPUFREQ_GOV_DOWN_LOOKS,
				    (unsigned int)MTK_CPUFREQ_GOV_HINT_PCT,
				    (unsigned int)MTK_CPUFREQ_GOV_FRAME_PCT);
			} else {
				mtk_cpufreq_kern_gov.active = false;
			}
		}
	}
}

static __attribute__((noinline)) void
mtk_cpufreq_emit_quiesce_line1(uint32_t inited)
{
	char line1[256];

	mtk_cpufreq_format_quiesce(NULL, inited, 0u, 0u, 0u, 0u, 0u,
	    line1, sizeof(line1), NULL, 0u);
	ramoops_console_line(line1);
}

static __attribute__((noinline)) void
mtk_cpufreq_emit_quiesce_gov_line(void)
{
	char lineg[256];

	if (!mtk_cpufreq_kern_gov.active) {
		return;
	}
	mtk_cpufreq_format_gov_quiesce(&mtk_cpufreq_kern_gov, lineg, sizeof(lineg));
	ramoops_console_line(lineg);
}

static __attribute__((noinline)) void
mtk_cpufreq_emit_quiesce_line2(const struct mtk_cpufreq_ops *live_ops,
    uint32_t live_cpu, uint32_t live_mhz)
{
	char line2[256];

	mtk_cpufreq_format_quiesce(live_ops, mtk_cpufreq_inited,
	    live_cpu, live_mhz,
	    mtk_cpufreq_boot_cpu, mtk_cpufreq_boot_pre_mhz, mtk_cpufreq_boot_post_mhz,
	    NULL, 0u, line2, sizeof(line2));
	ramoops_console_line(line2);
}

__attribute__((noinline)) void
mtk_cpufreq_dump_quiesce(void)
{
	const struct hakios_board *board = hakios_board();
	struct mtk_cpufreq_ops ops;
	const struct mtk_cpufreq_ops *live_ops = NULL;
	uint32_t live_cpu = 0u;
	uint32_t live_mhz;

	if (mtk_cpufreq_quiesce_dumped) {
		return;
	}
	if (board == NULL || strcmp(board->name, "degas-mt6897") != 0) {
		return;
	}
	mtk_cpufreq_quiesce_dumped = true;

	live_mhz = mtk_cpufreq_measure_mhz(&live_cpu);
	if (mtk_cpufreq_mmio_va != 0) {
		memset(&ops, 0, sizeof(ops));
		ops.ctx  = (void *)(uintptr_t)mtk_cpufreq_mmio_va;
		ops.rd32 = mtk_cpufreq_kern_rd32;
		ops.wr32 = mtk_cpufreq_kern_wr32;
		ops.dsb  = mtk_cpufreq_kern_dsb;
		live_ops = &ops;
	}

	/* Snapshot governor pre-restore state, stop thread, and restore Gate 3 safe caps */
	mtk_cpufreq_kern_gov.stopped = 1u;
	__asm__ volatile ("dsb sy" ::: "memory");
	mtk_cpufreq_emit_quiesce_line1(mtk_cpufreq_inited);
	mtk_cpufreq_emit_quiesce_gov_line();
	mtk_cpufreq_gov_quiesce(&mtk_cpufreq_kern_gov, live_ops);
	mtk_cpufreq_emit_quiesce_line2(live_ops, live_cpu, live_mhz);
}

#endif /* KERNEL && !MTK_CPUFREQ_HOST_TEST */
