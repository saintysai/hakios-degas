/* SPDX-License-Identifier: MIT */
/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 3 Kernel Scheduler Backend
 *
 * Implements the complete struct mtk_panthor_backend_ops vtable bridging BoardPanthor.cpp
 * (IOKit HakiosPanthor IOUserClient) to Mali-G615 CSF hardware via Stages 2 & 3
 * (mtk_mali_csf, mtk_mali_mmu, mtk_mali_fw).
 *
 * Dual-mode compilable:
 *   - Real XNU 12377 arm64 kernel (-DKERNEL)
 *   - Standalone host ASan+LSan+UBSan tests (-DMTK_MALI_SCHED_HOST_TEST)
 *
 * CRITICAL ARM64 XNU SAFETY INVARIANTS:
 *   1. ZERO ARM64 LSE/LDXR/STXR atomics on uncached/WC CSF interface pages (or anywhere
 *      in generated driver object code — always kernel locks + plain rd32/wr32 + dsb sy).
 *   2. ZERO hakios_normal_nc_lo/hi touches (exclusively owned by mtk_ufs.c).
 *   3. Explicit PoC D-cache maintenance (FlushPoC_DcacheRegion) before GPU DMA submission
 *      and after GPU completion on non-coherent MT6897 (GPU_COHERENCY_NONE = 31).
 *   4. Conservative safe OPP clamping strictly within GPUEB OPP table + <80 C thermal gate.
 */
#ifndef _HAKIOS_MTK_MALI_SCHED_H_
#define _HAKIOS_MTK_MALI_SCHED_H_

#if defined(MTK_MALI_SCHED_HOST_TEST) && !defined(MTK_MALI_P2_HOST_TEST)
#define MTK_MALI_P2_HOST_TEST 1
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef MTK_MALI_SCHED_HOST_TEST
#include <stdlib.h>
#include <string.h>
#endif

#if defined(__cplusplus)
extern "C" {
#endif

#include "mtk_panthor_ops.h"
#include "mtk_mali_fw.h"

/* --------------------------------------------------------------------------
 * MT6897 / Xiaomi 14T (degas) Mali-G615 GICv3 SPI & INTID assignments
 * Verified: degas-gpu-fdt.c / mt6897_mali_hw_spec.md (level-high, edge=false)
 * Note descending SPI order: JOB(586) > MMU(585) > GPU(584).
 * -------------------------------------------------------------------------- */
#define MTK_MALI_IRQ_SPI_GPU                   584u
#define MTK_MALI_IRQ_SPI_MMU                   585u
#define MTK_MALI_IRQ_SPI_JOB                   586u
#define MTK_MALI_IRQ_INTID_GPU                 (MTK_MALI_IRQ_SPI_GPU + 32u) /* 616 (0x268) */
#define MTK_MALI_IRQ_INTID_MMU                 (MTK_MALI_IRQ_SPI_MMU + 32u) /* 617 (0x269) */
#define MTK_MALI_IRQ_INTID_JOB                 (MTK_MALI_IRQ_SPI_JOB + 32u) /* 618 (0x26A) */

/* --------------------------------------------------------------------------
 * Mali-G615 GPU_CONTROL / MMU_INT / CS Event Registers (verbatim panthor_*_regs.h)
 * -------------------------------------------------------------------------- */
#define MALI_SCHED_GPU_ID                      0x0000u
#define MALI_SCHED_GPU_L2_FEATURES             0x0004u
#define MALI_SCHED_GPU_L2_LINE_SIZE(x)         (1u << ((x) & 0xFFu))
#define MALI_SCHED_GPU_CORE_FEATURES           0x0008u
#define MALI_SCHED_GPU_TILER_FEATURES          0x000Cu
#define MALI_SCHED_GPU_MEM_FEATURES            0x0010u
#define MALI_SCHED_GPU_CSF_ID                  0x001Cu

#define MALI_SCHED_GPU_IRQ_FAULT               (1u << 0)
#define MALI_SCHED_GPU_IRQ_PROTM_FAULT         (1u << 1)
#define MALI_SCHED_GPU_IRQ_RESET_COMPLETED     (1u << 8)
#define MALI_SCHED_GPU_IRQ_POWER_CHANGED       (1u << 9)
#define MALI_SCHED_GPU_IRQ_POWER_CHANGED_ALL   (1u << 10)
#define MALI_SCHED_GPU_IRQ_DOORBELL_MIRROR     (1u << 18)
#define MALI_SCHED_GPU_IRQ_MCU_STATUS_CHANGED  (1u << 19)
#define MALI_SCHED_GPU_IRQ_DEFAULT_MASK        \
	(MALI_SCHED_GPU_IRQ_FAULT | MALI_SCHED_GPU_IRQ_PROTM_FAULT | \
	 MALI_SCHED_GPU_IRQ_RESET_COMPLETED | MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED | \
	 MALI_SCHED_GPU_IRQ_MCU_STATUS_CHANGED)

#define MALI_SCHED_GPU_CMD_SOFT_RESET          MALI_GPU_CMD_DEF(1u, 1u)
#define MALI_SCHED_GPU_CMD_HARD_RESET          MALI_GPU_CMD_DEF(1u, 2u)
#define MALI_SCHED_GPU_STATUS                  0x0034u
#define MALI_SCHED_GPU_FAULT_STATUS            0x003Cu
#define MALI_SCHED_GPU_FAULT_ADDR              0x0040u
#define MALI_SCHED_GPU_FEATURES                0x0060u
#define MALI_SCHED_GPU_TIMESTAMP_OFFSET        0x0088u
#define MALI_SCHED_GPU_CYCLE_COUNT             0x0090u
#define MALI_SCHED_GPU_TIMESTAMP               0x0098u
#define MALI_SCHED_GPU_THREAD_MAX_THREADS      0x00A0u
#define MALI_SCHED_GPU_THREAD_MAX_WORKGROUP    0x00A4u
#define MALI_SCHED_GPU_THREAD_MAX_BARRIER      0x00A8u
#define MALI_SCHED_GPU_THREAD_FEATURES         0x00ACu
#define MALI_SCHED_GPU_TEXTURE_FEATURES(n)     (0x00B0u + ((uint32_t)(n) * 4u))
#define MALI_SCHED_GPU_SHADER_PRESENT          0x0100u
#define MALI_SCHED_GPU_TILER_PRESENT           0x0110u
#define MALI_SCHED_GPU_L2_PRESENT              0x0120u
#define MALI_SCHED_GPU_REVID                   0x0280u
#define MALI_SCHED_GPU_COHERENCY_FEATURES      0x0300u

#define MALI_SCHED_MMU_INT_RAWSTAT             0x2000u
#define MALI_SCHED_MMU_INT_CLEAR               0x2004u
#define MALI_SCHED_MMU_INT_MASK                0x2008u
#define MALI_SCHED_MMU_INT_STAT                0x200Cu
#define MALI_SCHED_MMU_FAULT_MASK(val)         ((val) & 0xFFFFu)

/* CS event bits supplementing mtk_mali_fw.h (verbatim panthor_fw.h:45-58) */
#define MALI_CS_TILER_OOM                      (1u << 26)
#define MALI_CS_PROTM_PENDING                  (1u << 27)
#define MALI_CS_EVT_MASK                       \
	(MALI_CS_TILER_OOM | MALI_CS_PROTM_PENDING | MALI_CS_FATAL | MALI_CS_FAULT)
#define MALI_CSG_EVT_MASK                      \
	(MALI_CSG_SYNC_UPDATE | MALI_CSG_IDLE | MALI_CSG_PROGRESS_TIMER_EVENT)

/* --------------------------------------------------------------------------
 * Valhall Arch 10/11 CSF 64-bit Ringbuffer Instruction Encodings
 * Verbatim: upstream panthor_sched.c:3221-3267 & Mesa src/panfrost/genxml/v10.xml
 * -------------------------------------------------------------------------- */
#define MALI_SCHED_CSF_OP_NOP                  0u
#define MALI_SCHED_CSF_OP_MOVE48               1u
#define MALI_SCHED_CSF_OP_MOVE32               2u
#define MALI_SCHED_CSF_OP_WAIT                 3u
#define MALI_SCHED_CSF_OP_CALL                 32u
#define MALI_SCHED_CSF_OP_FLUSH_CACHE2         36u
#define MALI_SCHED_CSF_OP_ERROR_BARRIER        47u
#define MALI_SCHED_CSF_OP_SYNC_ADD64           51u

#define MALI_SCHED_CSF_FLUSH_CLEAN_INV_ALL     0x233u /* L2=3(CI), LSC=3(CI), OTHER=2(I) */

static inline uint64_t
mtk_mali_csf_insn_nop(void)
{
	return 0ULL;
}

static inline uint64_t
mtk_mali_csf_insn_move48(uint8_t dst_reg, uint64_t imm48)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_MOVE48 << 56) |
	       ((uint64_t)dst_reg << 48) |
	       (imm48 & 0x0000FFFFFFFFFFFFULL);
}

static inline uint64_t
mtk_mali_csf_insn_move32(uint8_t dst_reg, uint32_t imm32)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_MOVE32 << 56) |
	       ((uint64_t)dst_reg << 48) |
	       (uint64_t)imm32;
}

static inline uint64_t
mtk_mali_csf_insn_wait(uint16_t wait_mask)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_WAIT << 56) |
	       ((uint64_t)wait_mask << 16);
}

static inline uint64_t
mtk_mali_csf_insn_call(uint8_t addr_reg, uint8_t size_reg)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_CALL << 56) |
	       ((uint64_t)addr_reg << 40) |
	       ((uint64_t)size_reg << 32);
}

static inline uint64_t
mtk_mali_csf_insn_flush_cache2(uint8_t flush_id_reg, uint8_t signal_slot,
    uint16_t wait_mask, uint16_t flush_flags)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_FLUSH_CACHE2 << 56) |
	       (((uint64_t)signal_slot & 0xFULL) << 48) |
	       ((uint64_t)flush_id_reg << 40) |
	       ((uint64_t)wait_mask << 16) |
	       (uint64_t)(flush_flags & 0xFFFu);
}

static inline uint64_t
mtk_mali_csf_insn_sync_add64(uint8_t addr_reg, uint8_t val_reg, uint8_t signal_slot,
    uint16_t wait_mask, uint8_t scope, bool propagate_err)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_SYNC_ADD64 << 56) |
	       (((uint64_t)signal_slot & 0xFULL) << 48) |
	       ((uint64_t)addr_reg << 40) |
	       ((uint64_t)val_reg << 32) |
	       ((uint64_t)wait_mask << 16) |
	       (((uint64_t)scope & 0x3ULL) << 1) |
	       (propagate_err ? 1ULL : 0ULL);
}

static inline uint64_t
mtk_mali_csf_insn_error_barrier(void)
{
	return ((uint64_t)MALI_SCHED_CSF_OP_ERROR_BARRIER << 56);
}

/* --------------------------------------------------------------------------
 * Valhall v10/v11 Tiler Heap Layout (verbatim upstream panthor_heap.c)
 * -------------------------------------------------------------------------- */
#define MTK_MALI_HEAP_CONTEXT_SIZE             32u
#define MTK_MALI_HEAP_CHUNK_MIN                (128u * 1024u)
#define MTK_MALI_HEAP_CHUNK_MAX                (8u * 1024u * 1024u)
#define MTK_MALI_MAX_HEAPS_PER_VM              64u

struct mtk_mali_heap_chunk_header {
	uint64_t next;        /* (next_chunk_gpu_va & ~0xFFFULL) | (chunk_size >> 12) */
	uint32_t unknown[14]; /* MBZ (total 64 bytes) */
};

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct mtk_mali_heap_chunk_header) == 64u,
    "Valhall tiler heap chunk header must be 64 bytes");

/* --------------------------------------------------------------------------
 * Scheduler Limits, VA Layout & Thermal/OPP Safety Constants
 * -------------------------------------------------------------------------- */
#define MTK_MALI_SCHED_RINGBUF_DEFAULT         4096u
#define MTK_MALI_SCHED_RINGBUF_MAX             (64u * 1024u)
#define MTK_MALI_SCHED_JOB_INSNS               16u  /* 2 x 64 B cachelines */
#define MTK_MALI_SCHED_JOB_BYTES               (MTK_MALI_SCHED_JOB_INSNS * 8u) /* 128 B */
#define MTK_MALI_SCHED_MAX_PENDING_FENCES      512u
#define MTK_MALI_SCHED_MAX_AS                  8u   /* AS0 (MCU) + AS1..AS7 (user LRU) */
#define MTK_MALI_SCHED_KERNEL_VA_RESERVE       (4ULL << 30) /* 4 GiB top VA reserve min */
#define MTK_MALI_SCHED_MCU_VA_BASE             0x04010000ULL
#define MTK_MALI_SCHED_MCU_VA_END              0x08000000ULL
#define MTK_MALI_SCHED_THERM_ABORT_MC          80000 /* 80.0 C hard safety ceiling */
#define MTK_MALI_SCHED_DEFAULT_TIMEOUT_US      1000000u
#define MTK_MALI_SCHED_L2_TIMEOUT_US           20000u

/* --------------------------------------------------------------------------
 * Configuration, Telemetry & Public API
 * -------------------------------------------------------------------------- */
struct mtk_mali_sched;

struct mtk_mali_sched_config {
	const struct mtk_mali_p2_ops *ops;
	const uint8_t                *fw_data;
	size_t                        fw_size;

	/* GPUEB shmem (+0x00d0) fused shader core override (0x00130013 on degas MC6) */
	uint64_t                      gpueb_shader_present;
	uint32_t                      cntfrq_hz;      /* 0 -> 13000000 Hz */
	uint32_t                      timeout_us;     /* 0 -> 1000000 us */

	/* Safe OPP policy: num_opps from GPUEB (e.g., 65); requested_opp < 0 = safe mid-low */
	uint32_t                      num_opps;
	int32_t                       requested_opp;
	/* Run 9A dynamic idle OPP cooling: 0 = disabled; idle_opp_idx < 0 -> num_opps - 1 (265 MHz) */
	uint64_t                      idle_opp_delay_ns;
	int32_t                       idle_opp_idx;

	/*
	 * false (default): group_submit waits/retires via JOB_INT (with polled fallback)
	 *   before returning to BoardPanthor so timeline syncobjs signal strictly after GPU completion.
	 * true: group_submit rings doorbell and returns seq immediately; caller uses wait_seq / IRQ.
	 */
	bool                          async_submit;
	uint64_t                      thermal_check_interval_ns; /* 0 -> 100ms in kernel, 0 in host tests */

	/* Optional platform / test hooks */
	void                         *cb_ctx;
	int  (*set_opp_cb)(void *cb_ctx, uint32_t opp_idx);
	int  (*read_temp_mc_cb)(void *cb_ctx, int32_t *out_temp_mc);
	void (*completion_cb)(void *cb_ctx, uint64_t seq, int status);
	int  (*irq_attach_cb)(void *cb_ctx, uint32_t intid, bool edge,
	                      void (*handler)(void *ctx, uint32_t intid), void *handler_ctx);
	void (*irq_detach_cb)(void *cb_ctx, uint32_t intid);
	void (*bo_register_cb)(void *cb_ctx, const uint64_t *phys_pages,
	                       uint32_t page_count, void *kva);
	void (*bo_unregister_cb)(void *cb_ctx, const uint64_t *phys_pages,
	                         uint32_t page_count);
};

struct mtk_mali_sched_stats {
	uint64_t as_activations;
	uint64_t as_evictions;
	uint64_t csg_rotations;
	uint64_t jobs_submitted;
	uint64_t jobs_completed;
	uint64_t jobs_failed;
	uint64_t job_irqs;
	uint64_t mmu_irqs;
	uint64_t gpu_irqs;
	uint64_t glb_irqs;
	uint64_t tiler_oom_events;
	uint64_t tiler_oom_grows;
	uint64_t tiler_oom_denied;
	uint64_t mmu_faults;
	uint64_t gpu_faults;
	uint64_t cs_fatals;
	uint64_t cs_faults;
	uint64_t bo_syncs;
	uint64_t thermal_aborts;
	uint64_t completed_seq;
	uint64_t last_submitted_seq;
	uint32_t active_opp_idx;
	int32_t  last_temp_mc;
	bool     last_temp_valid;
	uint32_t last_mmu_fault_as;
	uint32_t last_mmu_fault_status;
	uint64_t last_mmu_fault_addr;
	uint32_t last_gpu_fault_status;
	uint64_t last_gpu_fault_addr;
	bool     irqs_attached;
	bool     quiesced;
	bool     l2_powered_off;
	bool     gpueb_powered_off;
	bool     mcu_halted;
	uint64_t gpu_resets;
	uint64_t opp_idle_drops;
	uint64_t opp_boosts;
	uint64_t opp_hint_boosts;
	uint32_t base_opp_idx;
	uint32_t idle_opp_idx;
};

/* Lifecycle: initialize hardware/FW/scheduler, attach GICv3 IRQs, quiesce & destroy */
int  mtk_mali_sched_init(struct mtk_mali_sched **out_sched,
                         const struct mtk_mali_sched_config *cfg);
int  mtk_mali_sched_attach_irqs(struct mtk_mali_sched *sched);
int  mtk_mali_sched_quiesce(struct mtk_mali_sched *sched);
void mtk_mali_sched_emergency_quiesce_irqoff(struct mtk_mali_sched *sched);
void mtk_mali_sched_destroy(struct mtk_mali_sched *sched);

/* Complete BoardPanthor backend vtable provider */
void mtk_mali_sched_get_ops(struct mtk_mali_sched *sched,
                            struct mtk_panthor_backend_ops *out_ops);

/* Safe OPP selection, dynamic idle cooling & thermal watchdog (< 80 C) */
int  mtk_mali_sched_set_opp(struct mtk_mali_sched *sched, uint32_t opp_idx);
int  mtk_mali_sched_check_thermal(struct mtk_mali_sched *sched, int32_t *out_temp_mc);
int  mtk_mali_sched_poll_idle_opp(struct mtk_mali_sched *sched);
void mtk_mali_sched_hint_boost(struct mtk_mali_sched *sched);

/* GICv3 IRQ entrypoints (616 = GPU_INT, 617 = MMU_INT, 618 = JOB_INT) */
void mtk_mali_sched_dispatch_irq(void *ctx, uint32_t intid);
void mtk_mali_sched_handle_gpu_irq(struct mtk_mali_sched *sched);
void mtk_mali_sched_handle_mmu_irq(struct mtk_mali_sched *sched);
void mtk_mali_sched_handle_job_irq(struct mtk_mali_sched *sched);

/* Diagnostics & inspection helpers */
void     mtk_mali_sched_get_stats(struct mtk_mali_sched *sched,
                                  struct mtk_mali_sched_stats *out_stats);
void     mtk_mali_sched_get_stats_unlocked(const struct mtk_mali_sched *sched,
                                           struct mtk_mali_sched_stats *out_stats);
int32_t  mtk_mali_sched_vm_get_as_id(struct mtk_mali_sched *sched, const void *vm_handle);
int32_t  mtk_mali_sched_group_get_csg_slot(struct mtk_mali_sched *sched, const void *group_handle);
uint32_t mtk_mali_sched_tiler_heap_chunk_count(struct mtk_mali_sched *sched,
                                               const void *heap_handle);

#if defined(__cplusplus)
}
#endif

#endif /* _HAKIOS_MTK_MALI_SCHED_H_ */
