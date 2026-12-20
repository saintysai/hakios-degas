/* SPDX-License-Identifier: MIT */
/*
 * MT6897 mediatek,cpufreq-hw CSRAM Safe CPU Boost Driver for HakiOS (Xiaomi 14T / degas).
 *
 * Pure MMIO CSRAM interface (PA 0x0011b000 size 0x2000; CSRAM base at +0x0c00 = PA 0x0011bc00).
 * MCUPM manages Vproc + Vsram + ARMPLL atomically (zero PMIC poking); LVTS 119 C hardware
 * thermal shutdown is already armed by LK.
 *
 * Boot-args:
 *   mtk_cpufreq=0 (or absent) : disabled (safe on QEMU / non-degas)
 *   mtk_cpufreq=1             : read-only probe & log CSRAM LUT/state/thermal limits
 *   mtk_cpufreq=2             : probe + enable HW DVFS (SVS 0x3 wait) + apply thermally safe caps
 *   mtk_cpufreq=3             : Gates 1-4 + dynamic load-based cooling governor (touch/frame hints)
 *   mtk_cpufreq_cap_big=<kHz> : optional big-core cap override (clamped <= 3100000 kHz)
 */
#ifndef _HAKIOS_MTK_CPUFREQ_H_
#define _HAKIOS_MTK_CPUFREQ_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define MTK_CPUFREQ_MMIO_PA             0x0011b000ULL
#define MTK_CPUFREQ_MMIO_SIZE           0x2000u
#define MTK_CPUFREQ_CSRAM_OFF           0x0c00u

#define MTK_CPUFREQ_NUM_DOMAINS         3u
#define MTK_CPUFREQ_MAX_LUT             32u

/* Offsets relative to MTK_CPUFREQ_MMIO_PA (0x0011b000) */
#define MTK_CPUFREQ_DOM0_OFF            (MTK_CPUFREQ_CSRAM_OFF + 0x010u) /* 0x0011bc10: A510 cpu0..3 */
#define MTK_CPUFREQ_DOM1_OFF            (MTK_CPUFREQ_CSRAM_OFF + 0x130u) /* 0x0011bd30: A715 cpu4..6 */
#define MTK_CPUFREQ_DOM2_OFF            (MTK_CPUFREQ_CSRAM_OFF + 0x250u) /* 0x0011be50: A715 prime cpu7 */
#define MTK_CPUFREQ_DOM_SIZE            0x120u

#define MTK_CPUFREQ_REG_LUT_BASE        0x000u
#define MTK_CPUFREQ_REG_FREQ_ENABLE     0x084u
#define MTK_CPUFREQ_REG_FREQ_PERF_STATE 0x088u
#define MTK_CPUFREQ_REG_FREQ_HW_STATE   0x08cu

#define MTK_CPUFREQ_HW_STATE_READY_MASK 0x1u
#define MTK_CPUFREQ_HW_STATE_SVS_MASK   0x2u
#define MTK_CPUFREQ_HW_STATE_FULL_READY 0x3u

#define MTK_CPUFREQ_REG_MODE_FLAG       (MTK_CPUFREQ_CSRAM_OFF + 0x4ccu)  /* PA 0x0011c0cc */
#define MTK_CPUFREQ_REG_THERM_LIMIT_0   (MTK_CPUFREQ_CSRAM_OFF + 0x1208u) /* PA 0x0011ce08 */
#define MTK_CPUFREQ_NUM_THERM_LIMITS    4u

#define MTK_CPUFREQ_MIN_VALID_KHZ       100000u
#define MTK_CPUFREQ_MAX_VALID_KHZ       3600000u

#define MTK_CPUFREQ_DEFAULT_CAP_LITTLE  2000000u
#define MTK_CPUFREQ_DEFAULT_CAP_BIG     2800000u
#define MTK_CPUFREQ_DEFAULT_CAP_PRIME   3000000u
#define MTK_CPUFREQ_HARD_MAX_CAP_KHZ    3100000u

#define MTK_CPUFREQ_HW_STATE_TIMEOUT_US 300000u
#define MTK_CPUFREQ_HW_STATE_STEP_US    250u
#define MTK_CPUFREQ_POST_WRITE_DELAY_US 2000u

/* Run 9A dynamic load-based cooling governor parameters (upstream 53f5832 adapted for MT6897) */
#define MTK_CPUFREQ_MAX_CPUS            8u
#define MTK_CPUFREQ_GOV_TICK_MS         15u
#define MTK_CPUFREQ_GOV_HEADROOM_PCT    125u
#define MTK_CPUFREQ_GOV_UP_BUSY         85u
#define MTK_CPUFREQ_GOV_DOWN_LOOKS      6u
#define MTK_CPUFREQ_GOV_HINT_MS         250u
#define MTK_CPUFREQ_GOV_FRAME_MS        120u
#define MTK_CPUFREQ_GOV_TOUCH_MS        2000u
#define MTK_CPUFREQ_GOV_HINT_PCT        100u
#define MTK_CPUFREQ_GOV_FRAME_PCT       85u
#define MTK_CPUFREQ_GOV_MIN_KHZ_D0      900000u
#define MTK_CPUFREQ_GOV_MIN_KHZ_D1      1200000u
#define MTK_CPUFREQ_GOV_MIN_KHZ_D2      1200000u

enum mtk_cpufreq_domain_err {
	MTK_CPUFREQ_ERR_OK            =  0,
	MTK_CPUFREQ_ERR_LUT_COUNT     = -1,
	MTK_CPUFREQ_ERR_LUT_RANGE     = -2,
	MTK_CPUFREQ_ERR_LUT_NON_MONO  = -3,
	MTK_CPUFREQ_ERR_GATE2_TIMEOUT = -4,
	MTK_CPUFREQ_ERR_PROBE_ONLY    = -5,
};

struct mtk_cpufreq_ops {
	void     *ctx;
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t off, uint32_t val);
	void     (*dsb)(void *ctx);
	void     (*delay_us)(void *ctx, uint32_t us);
	uint64_t (*now_us)(void *ctx);
	void     (*log_line)(void *ctx, const char *line);
};

struct mtk_cpufreq_config {
	uint32_t mode;                  /* 0=disabled, 1=probe-only, 2=static caps, 3=dynamic governor */
	uint32_t cap_khz[MTK_CPUFREQ_NUM_DOMAINS];
	uint32_t hw_state_timeout_us;   /* 0 -> MTK_CPUFREQ_HW_STATE_TIMEOUT_US */
};

struct mtk_cpufreq_domain_result {
	uint32_t lut_count;
	uint32_t lut_max_khz;
	uint32_t lut_min_khz;
	uint32_t init_enable;
	uint32_t init_perf;
	uint32_t init_hw_state;
	uint32_t final_hw_state;
	uint32_t target_idx;
	uint32_t target_khz;
	uint32_t written_val;
	uint32_t readback_val;
	int32_t  err;
	bool     gate1_ok;
	bool     gate2_ok;
	bool     svs_ready;
	bool     retried_write;
	bool     applied;
};

struct mtk_cpufreq_result {
	uint32_t mode;
	uint32_t mode_flag;
	uint32_t thermal_limits[MTK_CPUFREQ_NUM_THERM_LIMITS];
	uint32_t domains_applied;
	struct mtk_cpufreq_domain_result domains[MTK_CPUFREQ_NUM_DOMAINS];
};

uint32_t mtk_cpufreq_clamp_cap_khz(uint32_t requested_khz, uint32_t default_khz);

int mtk_cpufreq_run(const struct mtk_cpufreq_ops *ops,
    const struct mtk_cpufreq_config *cfg,
    struct mtk_cpufreq_result *out);

const struct mtk_cpufreq_result *mtk_cpufreq_get_last_result(void);
const uint32_t *mtk_cpufreq_get_domain_lut(uint32_t domain);
uint32_t mtk_cpufreq_rb_to_mhz(uint32_t domain, uint32_t rb_val);

void mtk_cpufreq_format_quiesce(const struct mtk_cpufreq_ops *live_ops,
    uint32_t inited, uint32_t live_cpu, uint32_t live_est_mhz,
    uint32_t boot_cpu, uint32_t boot_pre_mhz, uint32_t boot_post_mhz,
    char *line1, size_t line1_sz, char *line2, size_t line2_sz);

uint32_t mtk_cpufreq_measure_mhz(uint32_t *out_cpu);
struct mtk_cpufreq_gov_domain {
	bool     enabled;
	uint32_t cpu_mask;
	uint32_t lut_count;
	uint32_t target_idx;
	uint32_t vtop;
	uint32_t vrow;
	uint32_t hint_vrow;
	uint32_t frame_vrow;
	uint32_t down_looks;
	uint32_t down_most;
	uint32_t min_vrow_seen;
	uint32_t max_vrow_seen;
	uint32_t lut_khz[MTK_CPUFREQ_MAX_LUT];
};

struct mtk_cpufreq_gov {
	bool                          active;
	volatile uint32_t             stopped;
	uint32_t                      mode_flag;
	uint32_t                      hint_pct;
	uint32_t                      frame_pct;
	volatile uint64_t             touch_at_ns;
	volatile uint64_t             last_frame_ns;
	volatile uint64_t             cont_frame_ns;
	uint64_t                      looks;
	uint64_t                      writes;
	uint64_t                      up_steps;
	uint64_t                      down_steps;
	uint64_t                      touch_looks;
	uint64_t                      frame_looks;
	struct mtk_cpufreq_gov_domain domains[MTK_CPUFREQ_NUM_DOMAINS];
};

int  mtk_cpufreq_gov_init(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_result *res,
    const uint32_t luts[MTK_CPUFREQ_NUM_DOMAINS][MTK_CPUFREQ_MAX_LUT]);
void mtk_cpufreq_gov_hint_touch(struct mtk_cpufreq_gov *gov, uint64_t now_ns);
void mtk_cpufreq_gov_hint_frame(struct mtk_cpufreq_gov *gov, uint64_t now_ns);
uint32_t mtk_cpufreq_gov_step(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_ops *ops, uint64_t now_ns,
    const uint32_t busy_pct[MTK_CPUFREQ_MAX_CPUS],
    const uint32_t *therm_cap_khz);
void mtk_cpufreq_gov_quiesce(struct mtk_cpufreq_gov *gov,
    const struct mtk_cpufreq_ops *ops);
void mtk_cpufreq_format_gov_quiesce(const struct mtk_cpufreq_gov *gov,
    char *line, size_t line_sz);

void mtk_cpufreq_init(void);
void mtk_cpufreq_dump_quiesce(void);
void mtk_cpufreq_hint_kern(void);
void mtk_cpufreq_frame_kern(void);

#if defined(__cplusplus)
}
#endif

#endif /* _HAKIOS_MTK_CPUFREQ_H_ */
