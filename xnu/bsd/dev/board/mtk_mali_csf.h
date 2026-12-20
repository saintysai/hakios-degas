/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 1 bring-up driver
 * for HakiOS (Xiaomi 14T / degas).
 *
 * Every register offset, bitmask, ABI struct, and handshake sequence is verified
 * verbatim against upstream/linux-degas-01:
 *   - drivers/gpu/drm/panthor/{panthor_gpu_regs.h,panthor_fw_regs.h,
 *                              panthor_mmu_regs.h,panthor_device.h,
 *                              panthor_gpu.c,panthor_hw.c}
 *   - include/uapi/drm/panthor_drm.h
 *   - drivers/pmdomain/mediatek/mtk-mfg-pmdomain.c
 *   - drivers/mailbox/mtk-gpueb-mailbox.c
 *   - drivers/firmware/efi/libstub/degas-gpu-fdt.c
 * and stock OS306 ground truth (GPU_ID=0xB8A31030, SHADER_PRESENT=0x00130013,
 * 65 OPPs, GPUEB RV33 pre-booted by LK).
 *
 * Dual-mode compilable:
 *   - Real XNU kernel mode (default when built in bsd/dev/board/)
 *   - Standalone host unit-test mode (-DMTK_MALI_CSF_HOST_TEST)
 */
#ifndef _HAKIOS_MTK_MALI_CSF_H_
#define _HAKIOS_MTK_MALI_CSF_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --------------------------------------------------------------------------
 * Physical MMIO & Reserved Memory Map (MT6897 / Xiaomi 14T degas)
 * Verified: degas-gpu-fdt.c:9-23, 73, 103, 123
 * -------------------------------------------------------------------------- */
#define MTK_MALI_PA                         0x13000000ULL
#define MTK_MALI_FULL_SIZE                  0x00480000u
#define MTK_MALI_PHASE1_MAP_SIZE            0x00020000u /* GPU_CONTROL..CSF_GPU_LATEST_FLUSH_ID */

/* GPUEB GPR (0x13c2fd1c, 0x64) + Mbox Data (0x13c2fd80, 0x280) share 4 KiB page 0x13c2f000 */
#define MTK_GPUEB_PAGE_PA                   0x13c2f000ULL
#define MTK_GPUEB_PAGE_SIZE                 0x00001000u
#define MTK_GPUEB_GPR_PAGE_OFF              0x00000d1cu /* PA 0x13c2fd1c */
#define MTK_GPUEB_MBOX_DATA_PAGE_OFF        0x00000d80u /* PA 0x13c2fd80 */

/* GPUEB GPR offsets from 0x13c2fd1c (mtk-mfg-pmdomain.c:28-31) */
#define MTK_GPUEB_GPR_LP_STATE              0x0028u     /* PA 0x13c2fd44 */
#define MTK_GPUEB_GPR_IPI_MAGIC             0x0034u     /* PA 0x13c2fd50 */
#define MTK_GPUEB_EB_ON_SUSPEND             0x0u
#define MTK_GPUEB_EB_ON_RESUME              0x1u

/* GPUEB Mailbox Data channel 1 (gpufreq) offsets from 0x13c2fd80 (mtk-gpueb-mailbox.c:292) */
#define MTK_GPUEB_MBOX_CH_GPUFREQ           1u
#define MTK_GPUEB_MBOX_GPUFREQ_BIT          (1u << MTK_GPUEB_MBOX_CH_GPUFREQ) /* 0x00000002 */
#define MTK_GPUEB_MBOX_CH1_TX_OFF           0x0010u     /* PA 0x13c2fd90 (32 B = 8 x u32) */
#define MTK_GPUEB_MBOX_CH1_RX_OFF           0x00e8u     /* PA 0x13c2fe68 (32 B = 8 x u32) */
#define MTK_GPUEB_MBOX_MSG_BYTES            32u
#define MTK_GPUEB_MBOX_MSG_DWORDS           8u

/* GPUEB Mailbox Control (mtk-gpueb-mailbox.c:22-25, degas-gpu-fdt.c:103) */
#define MTK_GPUEB_MBOX_CTL_PA               0x13c62000ULL
#define MTK_GPUEB_MBOX_CTL_SIZE             0x00001000u /* HW 0x7c */
#define MTK_GPUEB_MBOX_CTL_TX_STS           0x00u       /* PA 0x13c62000 */
#define MTK_GPUEB_MBOX_CTL_IRQ_SET          0x04u       /* PA 0x13c62004 */
#define MTK_GPUEB_MBOX_CTL_IRQ_CLR          0x74u       /* PA 0x13c62074 */
#define MTK_GPUEB_MBOX_CTL_RX_STS           0x78u       /* PA 0x13c62078 */

/* GPUEB Shared Memory (mblock-50-me_GPUEB_SHARED: ONLY first 0x4000 is MEM_ID_GPUFREQ!) */
#define MTK_GPUEB_SHMEM_PA                  0x7fe70000ULL
#define MTK_GPUEB_SHMEM_GPUFREQ_SIZE        0x00004000u /* 16 KiB ONLY (GPUEB log starts at +0x4000) */
#define MTK_GPUEB_SHMEM_DWORDS              (MTK_GPUEB_SHMEM_GPUFREQ_SIZE / 4u)

/* MT6897 GPUEB GPUFreq shared-memory offsets (mtk-mfg-pmdomain.c:46, 60, 132-136, 672-677) */
#define MTK_GF_REG_GPU_OPP_NUM              0x000cu
#define MTK_GF_REG_FREQ_CUR_GPU             0x0044u
#define MTK_GF_REG_PWR_CTL                  0x00c4u     /* MT6897_GF_REG_PWR_CTL */
#define MTK_GF_REG_SHADER_PRESENT           0x00d0u     /* MT6897_GF_REG_SHADER_PRESENT */
#define MTK_GF_REG_OPP_TABLE_GPU            0x03ecu     /* MT6897_GF_REG_OPP_TABLE_GPU */
#define MTK_GF_MAX_OPP_NUM                  70u         /* MAX_OPP_NUM */

/* Optional MT6897 Thermal SRAM (outside arm-io: thermal_interface.h:33, thermal_interface.c:44) */
#define MTK_THERM_SRAM_PA                   0x00114000ULL
#define MTK_THERM_SRAM_SIZE                 0x00001000u /* HW 0x400 */
#define MTK_THERM_GPU_TEMP_OFF              0x00000180u /* GPU_TEMP_OFFSET (signed mC) */
#define MTK_THERM_CSRAM_INIT_VAL            0x27bc86aau /* CSRAM_INIT_VAL sentinel */
#define MTK_THERM_GPU_ABORT_MC              80000       /* Conservative Phase 1 safety ceiling (80 C) */
#define MTK_THERM_MIN_VALID_MC              (-40000)
#define MTK_THERM_MAX_VALID_MC              200000

/* GPUEB IPI Commands & Targets (mtk-mfg-pmdomain.c:136, 149-170) */
#define MTK_GPUEB_CMD_INIT_SHARED_MEM       0u
#define MTK_GPUEB_CMD_POWER_CONTROL         6u
#define MTK_GPUEB_CMD_ACTIVE_SLEEP_CONTROL  7u
#define MTK_GPUEB_CMD_COMMIT                8u
#define MTK_GPUEB_TARGET_DEFAULT            0u
#define MTK_GPUEB_TARGET_GPU                1u          /* GPUEB_TARGET_GPU */

/* Timeouts & polling cadence (mtk-mfg-pmdomain.c:138-139,468; panthor_gpu.c:287,317,394) */
#define MTK_GPUEB_TX_TIMEOUT_US             10000u      /* 10 ms */
#define MTK_GPUEB_RX_TIMEOUT_US             500000u     /* 500 ms */
#define MTK_GPUEB_POLL_STEP_US              50u
#define MTK_MALI_RESET_TIMEOUT_US           100000u     /* 100 ms */
#define MTK_MALI_L2_TIMEOUT_US              20000u      /* 20 ms */
#define MTK_MALI_POLL_STEP_US               100u

/* --------------------------------------------------------------------------
 * Mali-G615 CSF Register Map (Base = 0x13000000)
 * Verified: panthor_gpu_regs.h, panthor_fw_regs.h, panthor_mmu_regs.h, panthor_device.h
 * -------------------------------------------------------------------------- */
#define MALI_GPU_ID                         0x0000u
#define MALI_GPU_L2_FEATURES                0x0004u
#define MALI_GPU_CORE_FEATURES              0x0008u
#define MALI_GPU_TILER_FEATURES             0x000cu
#define MALI_GPU_MEM_FEATURES               0x0010u
#define MALI_GPU_MMU_FEATURES               0x0014u
#define MALI_GPU_AS_PRESENT                 0x0018u
#define MALI_GPU_CSF_ID                     0x001cu

#define MALI_GPU_INT_BASE                   0x0020u
#define MALI_INT_RAWSTAT_OFF                0x0000u     /* panthor_device.h:494 */
#define MALI_INT_CLEAR_OFF                  0x0004u     /* panthor_device.h:495 */
#define MALI_INT_MASK_OFF                   0x0008u     /* panthor_device.h:496 */
#define MALI_INT_STAT_OFF                   0x000cu     /* panthor_device.h:497 */

#define MALI_GPU_INT_RAWSTAT                (MALI_GPU_INT_BASE + MALI_INT_RAWSTAT_OFF)
#define MALI_GPU_INT_CLEAR                  (MALI_GPU_INT_BASE + MALI_INT_CLEAR_OFF)
#define MALI_GPU_INT_MASK                   (MALI_GPU_INT_BASE + MALI_INT_MASK_OFF)
#define MALI_GPU_INT_STAT                   (MALI_GPU_INT_BASE + MALI_INT_STAT_OFF)

#define MALI_GPU_IRQ_FAULT                  (1u << 0)
#define MALI_GPU_IRQ_PROTM_FAULT            (1u << 1)
#define MALI_GPU_IRQ_RESET_COMPLETED        (1u << 8)   /* panthor_gpu_regs.h:36 */
#define MALI_GPU_IRQ_POWER_CHANGED          (1u << 9)
#define MALI_GPU_IRQ_POWER_CHANGED_ALL      (1u << 10)
#define MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED (1u << 17)
#define MALI_GPU_IRQ_DOORBELL_MIRROR        (1u << 18)
#define MALI_GPU_IRQ_MCU_STATUS_CHANGED     (1u << 19)

#define MALI_GPU_CMD                        0x0030u     /* panthor_gpu_regs.h:42-45 */
#define MALI_GPU_CMD_DEF(type, payload)     ((uint32_t)(type) | ((uint32_t)(payload) << 8))
#define MALI_GPU_CMD_SOFT_RESET             MALI_GPU_CMD_DEF(1u, 1u) /* 0x00000101 */
#define MALI_GPU_CMD_HARD_RESET             MALI_GPU_CMD_DEF(1u, 2u) /* 0x00000201 */

#define MALI_GPU_STATUS                     0x0034u
#define MALI_GPU_FAULT_STATUS               0x003cu
#define MALI_GPU_FAULT_ADDR                 0x0040u     /* 64-bit */
#define MALI_GPU_FEATURES                   0x0060u     /* 64-bit (Arch >= 11.x) */
#define MALI_GPU_FEATURES_RAY_INTERSECTION  (1ULL << 2)
#define MALI_GPU_FEATURES_RAY_TRAVERSAL     (1ULL << 5)

#define MALI_GPU_THREAD_MAX_THREADS         0x00a0u
#define MALI_GPU_THREAD_MAX_WORKGROUP_SIZE  0x00a4u
#define MALI_GPU_THREAD_MAX_BARRIER_SIZE    0x00a8u
#define MALI_GPU_THREAD_FEATURES            0x00acu

#define MALI_GPU_SHADER_PRESENT             0x0100u     /* 64-bit */
#define MALI_GPU_TILER_PRESENT              0x0110u     /* 64-bit */
#define MALI_GPU_L2_PRESENT                 0x0120u     /* 64-bit */

#define MALI_SHADER_READY                   0x0140u     /* 64-bit */
#define MALI_TILER_READY                    0x0150u     /* 64-bit */
#define MALI_L2_READY                       0x0160u     /* 64-bit */

#define MALI_SHADER_PWRON                   0x0180u     /* 64-bit */
#define MALI_TILER_PWRON                    0x0190u     /* 64-bit */
#define MALI_L2_PWRON                       0x01a0u     /* 64-bit */

#define MALI_SHADER_PWROFF                  0x01c0u     /* 64-bit */
#define MALI_TILER_PWROFF                   0x01d0u     /* 64-bit */
#define MALI_L2_PWROFF                      0x01e0u     /* 64-bit */

#define MALI_SHADER_PWRTRANS                0x0200u     /* 64-bit */
#define MALI_TILER_PWRTRANS                 0x0210u     /* 64-bit */
#define MALI_L2_PWRTRANS                    0x0220u     /* 64-bit */

#define MALI_GPU_REVID                      0x0280u
#define MALI_GPU_COHERENCY_FEATURES         0x0300u
#define MALI_GPU_COHERENCY_PROTOCOL         0x0304u
#define MALI_GPU_COHERENCY_ACE_LITE         0u
#define MALI_GPU_COHERENCY_ACE              1u
#define MALI_GPU_COHERENCY_NONE             31u         /* panthor_gpu_regs.h:117 */

#define MALI_MCU_CONTROL_BASE               0x0700u     /* panthor_fw_regs.h:7-18 */
#define MALI_MCU_CONTROL                    0x0700u
#define MALI_MCU_CONTROL_DISABLE            0u
#define MALI_MCU_CONTROL_ENABLE             1u
#define MALI_MCU_CONTROL_AUTO               2u
#define MALI_MCU_STATUS                     0x0704u
#define MALI_MCU_STATUS_DISABLED            0u
#define MALI_MCU_STATUS_ENABLED             1u
#define MALI_MCU_STATUS_HALT                2u
#define MALI_MCU_STATUS_FATAL               3u

#define MALI_JOB_INT_BASE                   0x1000u     /* panthor_fw_regs.h:20 */
#define MALI_JOB_INT_RAWSTAT                (MALI_JOB_INT_BASE + MALI_INT_RAWSTAT_OFF)
#define MALI_JOB_INT_CLEAR                  (MALI_JOB_INT_BASE + MALI_INT_CLEAR_OFF)
#define MALI_JOB_INT_MASK                   (MALI_JOB_INT_BASE + MALI_INT_MASK_OFF)
#define MALI_JOB_INT_STAT                   (MALI_JOB_INT_BASE + MALI_INT_STAT_OFF)

#define MALI_MMU_INT_BASE                   0x2000u     /* panthor_mmu_regs.h:9 */
#define MALI_MMU_INT_RAWSTAT                (MALI_MMU_INT_BASE + MALI_INT_RAWSTAT_OFF)
#define MALI_MMU_INT_CLEAR                  (MALI_MMU_INT_BASE + MALI_INT_CLEAR_OFF)
#define MALI_MMU_INT_MASK                   (MALI_MMU_INT_BASE + MALI_INT_MASK_OFF)
#define MALI_MMU_INT_STAT                   (MALI_MMU_INT_BASE + MALI_INT_STAT_OFF)

#define MALI_CSF_GPU_LATEST_FLUSH_ID        0x10000u    /* panthor_fw_regs.h:24 */

/* Expected MT6897 architecture major (Valhall 4th Gen / Mali-G615 = Arch 11) */
#define MALI_MT6897_EXPECTED_ARCH_MAJOR     11u

/* --------------------------------------------------------------------------
 * Bitfield Decode Helpers (panthor_gpu_regs.h:10-29, panthor_drm.h:289-307)
 * -------------------------------------------------------------------------- */
#define MALI_GPU_ARCH_MAJOR(x)              (((uint32_t)(x) >> 28) & 0x0fu)
#define MALI_GPU_ARCH_MINOR(x)              (((uint32_t)(x) >> 24) & 0x0fu)
#define MALI_GPU_ARCH_REV(x)                (((uint32_t)(x) >> 20) & 0x0fu)
#define MALI_GPU_PROD_MAJOR(x)              (((uint32_t)(x) >> 16) & 0x0fu)
#define MALI_GPU_VER_MAJOR(x)               (((uint32_t)(x) >> 12) & 0x0fu)
#define MALI_GPU_VER_MINOR(x)               (((uint32_t)(x) >> 4)  & 0xffu)
#define MALI_GPU_VER_STATUS(x)              ((uint32_t)(x) & 0x0fu)

#define MALI_CSF_CSHW_MAJOR(x)              (((uint32_t)(x) >> 26) & 0x3fu)
#define MALI_CSF_CSHW_MINOR(x)              (((uint32_t)(x) >> 20) & 0x3fu)
#define MALI_CSF_CSHW_REV(x)                (((uint32_t)(x) >> 16) & 0x0fu)
#define MALI_CSF_MCU_MAJOR(x)               (((uint32_t)(x) >> 10) & 0x3fu)
#define MALI_CSF_MCU_MINOR(x)               (((uint32_t)(x) >> 4)  & 0x3fu)
#define MALI_CSF_MCU_REV(x)                 ((uint32_t)(x) & 0x0fu)

#define MALI_MMU_VA_BITS(x)                 ((uint32_t)(x) & 0xffu)
#define MALI_MMU_PA_BITS(x)                 (((uint32_t)(x) >> 8) & 0xffu)
#define MALI_L2_LINE_SIZE(x)                (1u << ((uint32_t)(x) & 0x1fu))

#define MALI_GPU_PROD_ID_MAKE(arch, prod)   ((((uint32_t)(arch)) << 24) | ((uint32_t)(prod)))

/* --------------------------------------------------------------------------
 * GPUEB Firmware ABI Structs (verbatim layout: mtk-mfg-pmdomain.c:179-257)
 * -------------------------------------------------------------------------- */
struct __attribute__((packed)) mt6897_gpueb_ipi_msg {
	uint32_t magic;
	uint32_t cmd;
	uint32_t target;
	uint32_t reserved;
	union {
		int32_t  oppidx;
		int32_t  return_value;
		uint32_t freq;
		uint32_t volt;
		uint32_t power;
		uint32_t power_state;
		uint32_t mode;
		uint32_t value;
		struct __attribute__((packed)) {
			uint64_t base;
			uint32_t size;
		} shared_mem;
		uint32_t raw[4];
	} u;
};

_Static_assert(sizeof(struct mt6897_gpueb_ipi_msg) == 32,
    "mt6897_gpueb_ipi_msg must be 32 bytes (8 x uint32_t)");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, magic) == 0, "magic offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, cmd) == 4, "cmd offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, target) == 8, "target offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, reserved) == 12, "reserved offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, u) == 16, "u offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, u.shared_mem.base) == 16, "base offset");
_Static_assert(offsetof(struct mt6897_gpueb_ipi_msg, u.shared_mem.size) == 24, "size offset");

struct __attribute__((packed)) mt6897_mfg_opp_entry {
	uint32_t freq_khz;
	uint32_t voltage_core;   /* in 10 uV units (uV = voltage_core * 10) */
	uint32_t voltage_sram;   /* in 10 uV units */
	uint32_t posdiv;
	uint32_t voltage_margin; /* in 10 uV units */
	uint32_t power_mw;
};

_Static_assert(sizeof(struct mt6897_mfg_opp_entry) == 24,
    "mt6897_mfg_opp_entry must be 24 bytes (6 x uint32_t)");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, freq_khz) == 0, "freq_khz offset");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, voltage_core) == 4, "voltage_core offset");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, voltage_sram) == 8, "voltage_sram offset");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, posdiv) == 12, "posdiv offset");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, voltage_margin) == 16, "voltage_margin offset");
_Static_assert(offsetof(struct mt6897_mfg_opp_entry, power_mw) == 20, "power_mw offset");

/* --------------------------------------------------------------------------
 * Status, Error Codes, and Telemetry Snapshot
 * -------------------------------------------------------------------------- */
enum mtk_mali_csf_status_code {
	MTK_MALI_STATUS_DISABLED        = 0,
	MTK_MALI_STATUS_PHASE1_PASS     = 4,
	MTK_MALI_STATUS_PHASE2_PASS     = 5,
	MTK_MALI_STATUS_PHASE3_READY    = 6,
	MTK_MALI_STATUS_ERR_GATE1       = -1,
	MTK_MALI_STATUS_ERR_GATE2       = -2,
	MTK_MALI_STATUS_ERR_GATE3       = -3,
	MTK_MALI_STATUS_ERR_GATE4       = -4,
	MTK_MALI_STATUS_ERR_GATE5       = -5,
	MTK_MALI_STATUS_ERR_GATE6       = -6,
	MTK_MALI_STATUS_ERR_PHASE2      = -7,
	MTK_MALI_STATUS_ERR_PHASE3      = -8,
};

enum mtk_mali_csf_error {
	MTK_MALI_ERR_NONE               = 0,
	MTK_MALI_ERR_MAP_FAILED         = 1,
	MTK_MALI_ERR_GPUEB_ABSENT       = 2,
	MTK_MALI_ERR_TX_TIMEOUT         = 3,
	MTK_MALI_ERR_RX_TIMEOUT         = 4,
	MTK_MALI_ERR_IPI_PROTO          = 5,
	MTK_MALI_ERR_MBOX_FAILED        = 6,
	MTK_MALI_ERR_SHMEM_NO_PWR_CTL   = 7,
	MTK_MALI_ERR_SHMEM_NO_SHADER    = 8,
	MTK_MALI_ERR_BAD_OPP_COUNT      = 9,
	MTK_MALI_ERR_EMPTY_OPP          = 10,
	MTK_MALI_ERR_POWER_ON           = 11,
	MTK_MALI_ERR_COMMIT             = 12,
	MTK_MALI_ERR_ZERO_FREQ          = 13,
	MTK_MALI_ERR_OVERTEMP           = 14,
	MTK_MALI_ERR_BAD_GPU_ID         = 15,
	MTK_MALI_ERR_RESET_TIMEOUT      = 16,
	MTK_MALI_ERR_L2_ON_TIMEOUT      = 17,
	MTK_MALI_ERR_L2_OFF_TIMEOUT     = 18,
	MTK_MALI_ERR_POWER_OFF          = 19,
	MTK_MALI_ERR_QUIESCED           = 20,
	MTK_MALI_ERR_PHASE2_FAILED      = 21,
	MTK_MALI_ERR_PHASE3_FAILED      = 22,
};

struct mtk_mali_csf_info {
	uint32_t mode;
	int32_t  status;
	uint32_t reached_gate;
	enum mtk_mali_csf_error last_error;

	/* Gate 1..3 GPUEB state */
	uint32_t ipi_magic;
	uint32_t lp_state;
	uint32_t pwr_ctl;
	uint32_t gpueb_shader_present;
	uint32_t num_opps;
	uint32_t safe_opp_idx;
	struct mt6897_mfg_opp_entry opp_max;
	struct mt6897_mfg_opp_entry opp_min;
	uint32_t cur_khz;
	int32_t  gpu_temp_mc;
	bool     gpu_temp_valid;

	/* Gate 4 Mali-G615 identification & features */
	uint32_t gpu_id;
	uint32_t gpu_revid;
	uint32_t csf_id;
	uint32_t l2_features;
	uint32_t core_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
	uint32_t va_bits;
	uint32_t pa_bits;
	uint32_t as_present;
	uint64_t gpu_features;
	uint32_t coherency_features;
	uint64_t raw_shader_present;
	uint64_t effective_shader_present;
	uint64_t tiler_present;
	uint64_t l2_present;
	uint32_t thread_max_threads;
	uint32_t thread_max_workgroup;
	uint32_t thread_max_barrier;
	uint32_t thread_features;
	uint32_t mcu_status;
	uint32_t latest_flush_id;

	/* Gate 5..6 reset, L2 & unwind telemetry */
	bool     reset_completed;
	uint64_t l2_ready_on;
	uint64_t shader_ready_on;
	uint64_t tiler_ready_on;
	uint64_t l2_ready_off;
	bool     unwind_attempted;
	bool     unwind_ok;

	/* Phase 2 CSF MCU + 48-bit LPAE MMU + SYNC_ADD64 telemetry */
	bool     phase2_attempted;
	bool     phase2_pass;
	int32_t  phase2_err;
	int32_t  phase2_sub_err;
	uint32_t phase2_stage;
	uint32_t fw_iface_version;
	uint32_t fw_group_num;
	uint32_t fw_stream_num;
	uint64_t fence_before;
	uint64_t fence_after;
	uint64_t cs_insert;
	uint64_t cs_extract;
	uint32_t cs_fault;
	uint32_t cs_fatal;
	uint32_t phase2_mcu_status;

	/* Phase 3 Panthor IOKit + Scheduler + GICv3 IRQ + Metal bridge telemetry */
	bool     phase3_attempted;
	bool     phase3_ready;
	int32_t  phase3_err;
	bool     phase3_irqs_attached;
	bool     phase3_metal_published;
	uint32_t phase3_mcu_status;
	uint64_t phase3_jobs_submitted;
	uint64_t phase3_jobs_completed;
	uint64_t phase3_jobs_failed;
	uint64_t phase3_irqs_handled;
	uint64_t phase3_mmu_faults;
	uint64_t phase3_cs_faults;
	uint64_t phase3_cs_fatals;
	uint64_t phase3_tiler_oom_events;
	uint64_t phase3_gpu_resets;
	uint64_t phase3_opp_idle_drops;
	uint64_t phase3_opp_boosts;
};

static inline uint32_t
mtk_mali_popcount64(uint64_t v)
{
	return (uint32_t)__builtin_popcountll((unsigned long long)v);
}

/* Model classification matching upstream panthor_hw.c:120-174 */
static inline const char *
mtk_mali_csf_model_name(uint32_t gpu_id, uint64_t shader_present, uint64_t gpu_features)
{
	uint32_t prod = MALI_GPU_PROD_ID_MAKE(MALI_GPU_ARCH_MAJOR(gpu_id),
	    MALI_GPU_PROD_MAJOR(gpu_id));
	uint32_t cores = mtk_mali_popcount64(shader_present);
	bool ray = (gpu_features & MALI_GPU_FEATURES_RAY_INTERSECTION) != 0ULL;

	switch (prod) {
	case MALI_GPU_PROD_ID_MAKE(10u, 2u):
		return "Mali-G710";
	case MALI_GPU_PROD_ID_MAKE(10u, 3u):
		return "Mali-G510";
	case MALI_GPU_PROD_ID_MAKE(10u, 4u):
		return "Mali-G310";
	case MALI_GPU_PROD_ID_MAKE(10u, 7u):
		return "Mali-G610";
	case MALI_GPU_PROD_ID_MAKE(11u, 2u):
		if (cores >= 10u && ray) {
			return "Mali-G715-Immortalis";
		}
		if (cores >= 7u) {
			return "Mali-G715";
		}
		return "Mali-G615";
	case MALI_GPU_PROD_ID_MAKE(11u, 3u):
		return "Mali-G615";
	case MALI_GPU_PROD_ID_MAKE(12u, 0u):
		if (cores >= 10u && ray) {
			return "Mali-G720-Immortalis";
		}
		if (cores >= 6u) {
			return "Mali-G720";
		}
		return "Mali-G620";
	case MALI_GPU_PROD_ID_MAKE(12u, 1u):
		return "Mali-G620";
	case MALI_GPU_PROD_ID_MAKE(13u, 0u):
		if (cores >= 10u && ray) {
			return "Mali-G925-Immortalis";
		}
		if (cores >= 6u) {
			return "Mali-G725";
		}
		return "Mali-G625";
	case MALI_GPU_PROD_ID_MAKE(13u, 1u):
		return "Mali-G625";
	default:
		return "(Unknown Mali GPU)";
	}
}

#if defined(KERNEL) || defined(MTK_MALI_CSF_HOST_TEST)
void hakios_mtk_mali_csf_init(void);
void hakios_mtk_mali_csf_quiesce(void);
void hakios_mtk_mali_hint_boost(void);
int32_t hakios_mtk_mali_csf_status(void);
uint32_t hakios_mtk_mali_csf_gpu_id(void);
const struct mtk_mali_csf_info *hakios_mtk_mali_csf_info(void);
#endif

#ifdef MTK_MALI_CSF_HOST_TEST
struct mtk_mali_host_ops {
	const char *board_name;
	uint32_t boot_arg_mtk_mali;
	bool boot_arg_present;
	uintptr_t (*map_io)(uint64_t pa, size_t size);
	uint32_t (*rd32)(uintptr_t va);
	void (*wr32)(uintptr_t va, uint32_t val);
	void (*delay_us)(uint32_t us, bool spin);
	uint64_t (*now_us)(void);
	void (*log_line)(const char *line);
};

void mtk_mali_csf_host_set_ops(const struct mtk_mali_host_ops *ops);
void mtk_mali_csf_host_reset_state(void);
#endif

#endif /* _HAKIOS_MTK_MALI_CSF_H_ */
