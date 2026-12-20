/* SPDX-License-Identifier: MIT */
/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 3 Kernel Scheduler Backend
 *
 * Implements the full struct mtk_panthor_backend_ops vtable for BoardPanthor.cpp
 * using Stages 2 & 3 (mtk_mali_mmu, mtk_mali_fw) and verbatim upstream Panthor
 * Valhall v10/v11 CSF semantics.
 *
 * ARM64 XNU SAFETY:
 *   - ZERO ARM64 LSE/LDXR/STXR atomics anywhere in this file.
 *   - ZERO hakios_normal_nc* references.
 *   - Explicit PoC D-cache maintenance before GPU DMA submission and after completion.
 *   - Safe OPP policy + <80 C thermal watchdog check on init and before GPU submission.
 */

#include "mtk_mali_sched.h"

#ifdef MTK_MALI_SCHED_HOST_TEST
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#elif defined(KERNEL)
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_kern_xnu.h>
#include "kernel.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

static LCK_GRP_DECLARE(mtk_mali_sched_lck_grp, "mtk-mali-sched");
#endif

/* =========================================================================
 * Internal Data Structures
 * ========================================================================= */

#define SCHED_IRQ_BIT_GPU   (1u << 0)
#define SCHED_IRQ_BIT_MMU   (1u << 1)
#define SCHED_IRQ_BIT_JOB   (1u << 2)
#define SCHED_FAILED_RING   64u
#define SCHED_COMP_INLINE   16u
#define SCHED_COMP_BATCH    64u

struct sched_va_node {
	uint64_t              start;
	uint64_t              size;
	struct sched_va_node *next;
};

struct sched_va_pool {
	struct sched_va_node *head;
};

struct sched_completion_item {
	uint64_t seq;
	int      status;
};

struct sched_completion_batch {
	struct sched_completion_item  inline_items[SCHED_COMP_INLINE];
	struct sched_completion_item *overflow;
	uint32_t                      count;
	uint32_t                      overflow_cap;
};

struct mtk_mali_sched_bo {
	bool      owns_wired;
	bool      imported;
	bool      read_only;
	uint32_t  surface_id;
	uint64_t  size;
	uint32_t  page_count;
	void     *wired_kva;
	size_t    wired_alloc_size;
	uint64_t *owned_phys_pages;
};

struct mtk_mali_sched_heap_chunk {
	struct mtk_mali_sched_heap_chunk *next;
	void                             *kva;
	size_t                            alloc_size;
	uint64_t                          gpu_va;
	uint32_t                          map_size;
};

struct mtk_mali_sched_tiler_heap {
	struct mtk_mali_sched_vm         *vm;
	uint32_t                          slot_id;
	uint32_t                          chunk_size;
	uint32_t                          max_chunks;
	uint32_t                          target_in_flight;
	uint32_t                          chunk_count;
	uint64_t                          ctx_gpu_va;
	struct mtk_mali_sched_heap_chunk *chunks;
};

struct mtk_mali_sched_vm {
	struct mtk_mali_sched            *sched;
	struct mtk_mali_sched_vm         *next;
	struct mtk_mali_mmu_vm           *mmu_vm;
	uint64_t                          user_va_range;
	uint64_t                          kernel_va_base;
	uint64_t                          va_limit;
	struct sched_va_pool              k_va_pool;
	int32_t                           as_id;
	bool                              unusable;
	bool                              unhandled_fault;
	uint32_t                          fault_status;
	uint64_t                          fault_addr;

	/* Per-VM tiler heap context pool */
	void                             *heap_pool_kva;
	size_t                            heap_pool_alloc_size;
	uint64_t                          heap_pool_gpu_va;
	uint32_t                          heap_pool_map_size;
	uint32_t                          heap_ctx_stride;
	uint32_t                          active_heaps;
	struct mtk_mali_sched_tiler_heap *heaps[MTK_MALI_MAX_HEAPS_PER_VM];
};

struct mtk_mali_pending_fence {
	uint64_t seq;
	uint64_t target_sync;
	bool     is_sync_only;
};

struct mtk_mali_sched_queue {
	uint32_t                             index;
	uint8_t                              priority;
	uint32_t                             ringbuf_size;

	void                                *ringbuf_kva;
	size_t                               ringbuf_alloc_size;
	uint64_t                             ringbuf_gpu_va;

	void                                *sync_kva;
	size_t                               sync_alloc_size;
	uint64_t                             sync_gpu_va;

	void                                *qiface_kva;
	size_t                               qiface_alloc_size;
	uint64_t                             mcu_input_va;
	uint64_t                             mcu_output_va;
	struct mtk_mali_fw_ringbuf_input    *kcs_input;
	const struct mtk_mali_fw_ringbuf_output *kcs_output;

	uint64_t                             insert;
	uint64_t                             extract;
	uint64_t                             expected_sync;
	uint64_t                             last_retired_sync;

	struct mtk_mali_pending_fence        pending[MTK_MALI_SCHED_MAX_PENDING_FENCES];
	uint32_t                             pending_head;
	uint32_t                             pending_tail;
	uint32_t                             pending_count;
};

enum mtk_mali_group_hw_state {
	GROUP_HW_CREATED    = 0,
	GROUP_HW_ACTIVE     = 1,
	GROUP_HW_SUSPENDED  = 2,
	GROUP_HW_TERMINATED = 3,
};

struct mtk_mali_sched_group {
	struct mtk_mali_sched         *sched;
	struct mtk_mali_sched_group   *next;
	struct mtk_mali_sched_vm      *vm;
	uint32_t                       queue_count;
	struct mtk_mali_sched_queue   *queues;

	uint8_t                        max_compute_cores;
	uint8_t                        max_fragment_cores;
	uint8_t                        max_tiler_cores;
	uint8_t                        priority;
	uint64_t                       compute_core_mask;
	uint64_t                       fragment_core_mask;
	uint64_t                       tiler_core_mask;

	void                          *suspend_kva;
	size_t                         suspend_alloc_size;
	uint32_t                       suspend_map_size;
	uint64_t                       suspend_mcu_va;

	int32_t                        csg_slot;
	enum mtk_mali_group_hw_state   hw_state;
	uint32_t                       state_flags;
	uint32_t                       fatal_queues;
	bool                           destroyed;
	bool                           csg_activating;
	bool                           csg_suspending;
	int                            pending_abort_err;
	int32_t                        owner_pid;
	char                           owner_name[32];
};

struct mtk_mali_as_slot {
	struct mtk_mali_sched_vm *vm;
	uint32_t                  active_refs;
	uint64_t                  lru_stamp;
	bool                      pinned_mcu;
	bool                      faulty;
};

struct mtk_mali_csg_slot {
	struct mtk_mali_sched_group *group;
	uint64_t                     lru_stamp;
};

struct mtk_mali_sched {
	struct mtk_mali_sched_config cfg;
	const struct mtk_mali_p2_ops *ops;
	struct mtk_mali_fw_ctx        fw;
	struct drm_panthor_gpu_info   gpu_info;
	uint32_t                      va_bits;
	uint32_t                      pa_bits;
	uint32_t                      cntfrq_hz;
	uint32_t                      timeout_us;
	uint32_t                      num_opps;
	uint32_t                      active_opp_idx;
	uint32_t                      base_opp_idx;
	uint32_t                      idle_opp_idx;
	uint64_t                      idle_opp_delay_ns;
	uint64_t                      last_idle_ns;
	bool                          idle_opp_active;
	bool                          hint_boost_pending;

	bool                          ready;
	bool                          quiescing;
	bool                          quiesced;
	bool                          recovering;
	bool                          irqs_attached;
	uint32_t                      mmu_int_mask;

	/* Shared RO zero dummy page for SPARSE VM bindings */
	void                         *dummy_page_kva;
	uint64_t                      dummy_page_pa;

	/* MCU AS0 shared VA allocator [0x04010000 .. 0x08000000) */
	struct sched_va_pool          mcu_va_pool;

	/* Hardware AS0..AS7 slot table (AS0 permanently pinned to MCU) */
	struct mtk_mali_as_slot       as_slots[MTK_MALI_SCHED_MAX_AS];
	uint64_t                      as_lru_clock;

	/* Hardware CSG slot table (0..fw.group_num-1) */
	struct mtk_mali_csg_slot      csg_slots[MALI_CSF_MAX_CSGS];
	uint64_t                      csg_lru_clock;
	uint32_t                      csg_rr_cursor;

	/* Linked lists of live VMs & Groups */
	struct mtk_mali_sched_vm     *vms;
	struct mtk_mali_sched_group  *groups;

	/* Monotonic hardware fence sequencing */
	uint64_t                      next_seq;
	uint64_t                      completed_seq;
	uint64_t                      failed_seqs[SCHED_FAILED_RING];
	uint32_t                      failed_seq_cursor;

	/* Thermal check throttling */
	uint64_t                      thermal_interval_ns;
	uint64_t                      last_thermal_check_ns;
	bool                          last_thermal_overtemp;

	/* Telemetry */
	struct mtk_mali_sched_stats   stats;

	/* Pending IRQ state (shared between GICv3 hard-IRQ & thread context) */
	uint32_t                      pending_irq_bits;
	bool                          irq_thread_stop;
	bool                          irq_thread_exited;
	uint32_t                      irq_event;
	uint32_t                      seq_event;

#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_mutex_t               mtx;
	pthread_cond_t                seq_cond;
	pthread_mutex_t               irq_mtx;
	bool                          locks_inited;
#elif defined(KERNEL)
	lck_mtx_t                     mtx;
	lck_spin_t                    irq_spin;
	thread_t                      irq_thread;
	bool                          locks_inited;
#endif
};

/* =========================================================================
 * Platform Lock / Sleep / Clock Wrappers (Zero LSE/LDXR/STXR Atomics)
 * ========================================================================= */

static bool
sched_locks_init(struct mtk_mali_sched *sched)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_condattr_t cattr;
	if (pthread_mutex_init(&sched->mtx, NULL) != 0) {
		return false;
	}
	if (pthread_mutex_init(&sched->irq_mtx, NULL) != 0) {
		pthread_mutex_destroy(&sched->mtx);
		return false;
	}
	if (pthread_condattr_init(&cattr) != 0) {
		pthread_mutex_destroy(&sched->irq_mtx);
		pthread_mutex_destroy(&sched->mtx);
		return false;
	}
	(void)pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	if (pthread_cond_init(&sched->seq_cond, &cattr) != 0) {
		pthread_condattr_destroy(&cattr);
		pthread_mutex_destroy(&sched->irq_mtx);
		pthread_mutex_destroy(&sched->mtx);
		return false;
	}
	pthread_condattr_destroy(&cattr);
	sched->locks_inited = true;
	return true;
#elif defined(KERNEL)
	lck_mtx_init(&sched->mtx, &mtk_mali_sched_lck_grp, LCK_ATTR_NULL);
	lck_spin_init(&sched->irq_spin, &mtk_mali_sched_lck_grp, LCK_ATTR_NULL);
	sched->irq_thread = THREAD_NULL;
	sched->locks_inited = true;
	return true;
#else
	(void)sched;
	return true;
#endif
}

static void
sched_locks_destroy(struct mtk_mali_sched *sched)
{
	if (!sched->locks_inited) {
		return;
	}
#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_cond_destroy(&sched->seq_cond);
	pthread_mutex_destroy(&sched->irq_mtx);
	pthread_mutex_destroy(&sched->mtx);
#elif defined(KERNEL)
	lck_spin_destroy(&sched->irq_spin, &mtk_mali_sched_lck_grp);
	lck_mtx_destroy(&sched->mtx, &mtk_mali_sched_lck_grp);
#endif
	sched->locks_inited = false;
}

static inline void
sched_lock(struct mtk_mali_sched *sched)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_mutex_lock(&sched->mtx);
#elif defined(KERNEL)
	lck_mtx_lock(&sched->mtx);
#else
	(void)sched;
#endif
}

static inline void
sched_unlock(struct mtk_mali_sched *sched)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_mutex_unlock(&sched->mtx);
#elif defined(KERNEL)
	lck_mtx_unlock(&sched->mtx);
#else
	(void)sched;
#endif
}

static inline void
sched_wake_seq_waiters_locked(struct mtk_mali_sched *sched)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	pthread_cond_broadcast(&sched->seq_cond);
#elif defined(KERNEL)
	thread_wakeup((event_t)&sched->seq_event);
#else
	(void)sched;
#endif
}

static uint64_t
sched_now_monotonic_ns(const struct mtk_mali_sched *sched)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	struct timespec ts;
	(void)sched;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#elif defined(KERNEL)
	uint64_t abstime = 0ULL;
	uint64_t ns = 0ULL;
	(void)sched;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns;
#else
	return mtk_mali_p2_now_us(sched->ops) * 1000ULL;
#endif
}

static void
sched_sleep_seq_us_locked(struct mtk_mali_sched *sched, uint32_t wait_us)
{
#ifdef MTK_MALI_SCHED_HOST_TEST
	uint64_t target_ns = sched_now_monotonic_ns(sched) + (uint64_t)wait_us * 1000ULL;
	struct timespec ts;
	ts.tv_sec = (time_t)(target_ns / 1000000000ULL);
	ts.tv_nsec = (long)(target_ns % 1000000000ULL);
	(void)pthread_cond_timedwait(&sched->seq_cond, &sched->mtx, &ts);
#elif defined(KERNEL)
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(wait_us, NSEC_PER_USEC, &deadline);
	(void)lck_mtx_sleep_deadline(&sched->mtx, LCK_SLEEP_DEFAULT,
	    (event_t)&sched->seq_event, THREAD_UNINT, deadline);
#else
	(void)sched;
	(void)wait_us;
#endif
}

/* =========================================================================
 * Helper Utilities (MMIO 64-bit counter, Completion Batch, VA Allocator)
 * ========================================================================= */

static uint32_t
sched_popcount64(uint64_t v)
{
	return (uint32_t)__builtin_popcountll((unsigned long long)v);
}

static bool
sched_is_pow2_u32(uint32_t v)
{
	return v != 0u && (v & (v - 1u)) == 0u;
}

static uint64_t
sched_rd64_counter(const struct mtk_mali_p2_ops *ops, uint32_t offset)
{
	uint32_t hi1;
	uint32_t lo;
	uint32_t hi2;
	uint32_t tries;

	for (tries = 0u; tries < 16u; tries++) {
		hi1 = mtk_mali_p2_rd32(ops, offset + 4u);
		lo = mtk_mali_p2_rd32(ops, offset);
		hi2 = mtk_mali_p2_rd32(ops, offset + 4u);
		if (hi1 == hi2) {
			return ((uint64_t)hi1 << 32) | (uint64_t)lo;
		}
	}
	return ((uint64_t)hi2 << 32) | (uint64_t)lo;
}

static int
sched_mmu_err_to_status(int mmu_rc)
{
	switch (mmu_rc) {
	case MTK_MALI_MMU_OK:
		return MTK_PANTHOR_OK;
	case MTK_MALI_MMU_ERR_NOMEM:
		return MTK_PANTHOR_ERR_NOMEM;
	case MTK_MALI_MMU_ERR_TIMEOUT:
		return MTK_PANTHOR_ERR_TIMEDOUT;
	case MTK_MALI_MMU_ERR_HW_FAULT:
		return MTK_PANTHOR_ERR_FAULT;
	default:
		return MTK_PANTHOR_ERR_INVAL;
	}
}

static inline void
sched_comp_init(struct sched_completion_batch *batch)
{
	batch->overflow = NULL;
	batch->count = 0u;
	batch->overflow_cap = 0u;
}

static inline bool
sched_comp_can_push(const struct mtk_mali_sched *sched,
    const struct sched_completion_batch *batch)
{
	if (batch == NULL || sched == NULL || sched->cfg.completion_cb == NULL) {
		return true;
	}
	return batch->count < SCHED_COMP_BATCH;
}

static void
sched_comp_push(struct mtk_mali_sched *sched, struct sched_completion_batch *batch,
    uint64_t seq, int status)
{
	if (batch == NULL || batch->count >= SCHED_COMP_BATCH) {
		return;
	}
	if (sched != NULL && sched->cfg.completion_cb == NULL) {
		return;
	}
	if (batch->count < SCHED_COMP_INLINE) {
		batch->inline_items[batch->count].seq = seq;
		batch->inline_items[batch->count].status = status;
		batch->count++;
		return;
	}
	if (batch->overflow == NULL && sched != NULL) {
		uint32_t cap = SCHED_COMP_BATCH - SCHED_COMP_INLINE;
		batch->overflow = (struct sched_completion_item *)mtk_mali_p2_zalloc_meta(
		    sched->ops, (size_t)cap * sizeof(struct sched_completion_item));
		if (batch->overflow != NULL) {
			batch->overflow_cap = cap;
		}
	}
	if (batch->overflow != NULL) {
		uint32_t idx = batch->count - SCHED_COMP_INLINE;
		if (idx < batch->overflow_cap) {
			batch->overflow[idx].seq = seq;
			batch->overflow[idx].status = status;
			batch->count++;
		}
	}
}

static void
sched_comp_flush_unlocked(struct mtk_mali_sched *sched,
    struct sched_completion_batch *batch)
{
	uint32_t i;

	if (batch == NULL) {
		return;
	}
	if (sched != NULL && sched->cfg.completion_cb != NULL) {
		for (i = 0u; i < batch->count; i++) {
			const struct sched_completion_item *it =
			    (i < SCHED_COMP_INLINE) ? &batch->inline_items[i] :
			    &batch->overflow[i - SCHED_COMP_INLINE];
			sched->cfg.completion_cb(sched->cfg.cb_ctx, it->seq, it->status);
		}
	}
	if (batch->overflow != NULL && sched != NULL) {
		mtk_mali_p2_free_meta(sched->ops, batch->overflow,
		    (size_t)batch->overflow_cap * sizeof(struct sched_completion_item));
	}
	batch->overflow = NULL;
	batch->count = 0u;
	batch->overflow_cap = 0u;
}

static void
sched_record_failed_seq_locked(struct mtk_mali_sched *sched, uint64_t seq)
{
	sched->failed_seqs[sched->failed_seq_cursor] = seq;
	sched->failed_seq_cursor = (sched->failed_seq_cursor + 1u) % SCHED_FAILED_RING;
}

static bool
sched_is_failed_seq_locked(const struct mtk_mali_sched *sched, uint64_t seq)
{
	uint32_t i;

	if (seq == 0ULL) {
		return false;
	}
	for (i = 0u; i < SCHED_FAILED_RING; i++) {
		if (sched->failed_seqs[i] == seq) {
			return true;
		}
	}
	return false;
}

/* ---- Coalescing Extent VA Allocator ---- */

static int
va_pool_init(struct sched_va_pool *pool, const struct mtk_mali_p2_ops *ops,
    uint64_t base, uint64_t size)
{
	struct sched_va_node *n;

	pool->head = NULL;
	if (size == 0ULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	n = (struct sched_va_node *)mtk_mali_p2_zalloc_meta(ops, sizeof(*n));
	if (n == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	n->start = base;
	n->size = size;
	n->next = NULL;
	pool->head = n;
	return MTK_PANTHOR_OK;
}

static void
va_pool_destroy(struct sched_va_pool *pool, const struct mtk_mali_p2_ops *ops)
{
	struct sched_va_node *cur = pool->head;

	while (cur != NULL) {
		struct sched_va_node *nxt = cur->next;
		mtk_mali_p2_free_meta(ops, cur, sizeof(*cur));
		cur = nxt;
	}
	pool->head = NULL;
}

static uint64_t
va_pool_alloc(struct sched_va_pool *pool, const struct mtk_mali_p2_ops *ops,
    uint64_t size, uint64_t align)
{
	struct sched_va_node **pp = &pool->head;
	uint64_t mask;

	if (size == 0ULL) {
		return 0ULL;
	}
	if (align < MTK_MALI_GPU_PAGE_SIZE) {
		align = MTK_MALI_GPU_PAGE_SIZE;
	}
	mask = align - 1ULL;

	while (*pp != NULL) {
		struct sched_va_node *cur = *pp;
		uint64_t aligned = (cur->start + mask) & ~mask;
		uint64_t pad = aligned - cur->start;

		if (aligned >= cur->start && pad <= cur->size && size <= cur->size - pad) {
			uint64_t rem = cur->size - pad - size;
			uint64_t res = aligned;

			if (pad == 0ULL && rem == 0ULL) {
				*pp = cur->next;
				mtk_mali_p2_free_meta(ops, cur, sizeof(*cur));
			} else if (pad == 0ULL) {
				cur->start = aligned + size;
				cur->size = rem;
			} else if (rem == 0ULL) {
				cur->size = pad;
			} else {
				struct sched_va_node *tail =
				    (struct sched_va_node *)mtk_mali_p2_zalloc_meta(ops, sizeof(*tail));
				if (tail == NULL) {
					return 0ULL;
				}
				tail->start = aligned + size;
				tail->size = rem;
				tail->next = cur->next;
				cur->size = pad;
				cur->next = tail;
			}
			return res;
		}
		pp = &cur->next;
	}
	return 0ULL;
}

static void
va_pool_free(struct sched_va_pool *pool, const struct mtk_mali_p2_ops *ops,
    uint64_t start, uint64_t size)
{
	struct sched_va_node **pp = &pool->head;
	struct sched_va_node *prev = NULL;
	struct sched_va_node *cur;

	if (size == 0ULL) {
		return;
	}

	while (*pp != NULL && (*pp)->start < start) {
		prev = *pp;
		pp = &(*pp)->next;
	}
	cur = *pp;

	/* Coalesce with prev and/or cur if contiguous */
	if (prev != NULL && prev->start + prev->size == start) {
		prev->size += size;
		if (cur != NULL && prev->start + prev->size == cur->start) {
			prev->size += cur->size;
			prev->next = cur->next;
			mtk_mali_p2_free_meta(ops, cur, sizeof(*cur));
		}
		return;
	}

	if (cur != NULL && start + size == cur->start) {
		cur->start = start;
		cur->size += size;
		return;
	}

	{
		struct sched_va_node *n =
		    (struct sched_va_node *)mtk_mali_p2_zalloc_meta(ops, sizeof(*n));
		if (n == NULL) {
			return;
		}
		n->start = start;
		n->size = size;
		n->next = cur;
		*pp = n;
	}
}

/* =========================================================================
 * Safe OPP Policy & Thermal Watchdog (< 80 C)
 * ========================================================================= */

static uint32_t
sched_pick_safe_opp(uint32_t num_opps, int32_t requested_opp)
{
	uint32_t safe_default;

	if (num_opps == 0u) {
		return 0u;
	}

	/*
	 * MT6897 GPUEB OPP table orders index 0 = max freq/voltage and
	 * index (num_opps - 1) = min freq/voltage. Default to a balanced
	 * upper-mid OPP (40% down the table: OPP[26] = 981 MHz for 65 OPPs,
	 * guarded by the <80 C thermal SRAM gate) unless explicitly configured.
	 */
	safe_default = (num_opps >= 5u) ? ((num_opps * 2u) / 5u) : (num_opps - 1u);

#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
	{
		int32_t boot_opp = -1;
		if (PE_parse_boot_argn("mtk_mali_opp", &boot_opp, sizeof(boot_opp))) {
			requested_opp = boot_opp;
		}
	}
#endif

	if (requested_opp < 0) {
		return safe_default;
	}
	if ((uint32_t)requested_opp >= num_opps) {
		return num_opps - 1u;
	}
	return (uint32_t)requested_opp;
}

static int
sched_check_thermal_locked(struct mtk_mali_sched *sched, int32_t *out_temp_mc)
{
	int32_t temp_mc = 0;

	if (sched->cfg.read_temp_mc_cb != NULL) {
		if (sched->cfg.read_temp_mc_cb(sched->cfg.cb_ctx, &temp_mc) == 0) {
			sched->stats.last_temp_mc = temp_mc;
			sched->stats.last_temp_valid = true;
			sched->last_thermal_check_ns = sched_now_monotonic_ns(sched);
			sched->last_thermal_overtemp = (temp_mc >= MTK_MALI_SCHED_THERM_ABORT_MC);
			if (out_temp_mc != NULL) {
				*out_temp_mc = temp_mc;
			}
			if (sched->last_thermal_overtemp) {
				sched->stats.thermal_aborts++;
				return MTK_PANTHOR_ERR_BUSY;
			}
			return MTK_PANTHOR_OK;
		} else if (sched->last_thermal_overtemp) {
			/* Fail-closed if thermal SRAM read errors while already overtemp */
			return MTK_PANTHOR_ERR_BUSY;
		}
	}
	if (out_temp_mc != NULL) {
		*out_temp_mc = sched->stats.last_temp_mc;
	}
	return MTK_PANTHOR_OK;
}

static int
sched_check_thermal_throttled_locked(struct mtk_mali_sched *sched)
{
	if (sched->thermal_interval_ns > 0ULL &&
	    sched->stats.last_temp_valid &&
	    !sched->last_thermal_overtemp) {
		uint64_t now_ns = sched_now_monotonic_ns(sched);
		if (now_ns >= sched->last_thermal_check_ns &&
		    (now_ns - sched->last_thermal_check_ns) < sched->thermal_interval_ns) {
			return MTK_PANTHOR_OK;
		}
	}
	return sched_check_thermal_locked(sched, NULL);
}

int
mtk_mali_sched_check_thermal(struct mtk_mali_sched *sched, int32_t *out_temp_mc)
{
	int rc;

	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	sched_lock(sched);
	rc = sched_check_thermal_locked(sched, out_temp_mc);
	sched_unlock(sched);
	return rc;
}

/*
 * Unified OPP commit helper (caller holds sched->mtx).
 * MT6897 GPUEB table: OPP[0] = highest freq/volt, OPP[num_opps-1] = lowest (265 MHz).
 * Directional thermal rule: raising frequency (opp_idx < active_opp_idx) requires <80 C;
 * cooling drops (opp_idx > active_opp_idx) are NEVER blocked by overtemp.
 */
static int
sched_apply_opp_locked(struct mtk_mali_sched *sched, uint32_t opp_idx)
{
	if (sched->quiescing || sched->quiesced || sched->recovering) {
		return MTK_PANTHOR_ERR_BUSY;
	}
	if (sched->num_opps == 0u || opp_idx >= sched->num_opps) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (opp_idx == sched->active_opp_idx) {
		return MTK_PANTHOR_OK;
	}
	if (opp_idx < sched->active_opp_idx) {
		int rc = sched_check_thermal_locked(sched, NULL);
		if (rc != MTK_PANTHOR_OK) {
			return rc;
		}
	}
	if (sched->cfg.set_opp_cb != NULL) {
		if (sched->cfg.set_opp_cb(sched->cfg.cb_ctx, opp_idx) != 0) {
			return MTK_PANTHOR_ERR_IO;
		}
	}
	sched->active_opp_idx = opp_idx;
	sched->stats.active_opp_idx = opp_idx;
	return MTK_PANTHOR_OK;
}

static bool
sched_has_pending_work_locked(const struct mtk_mali_sched *sched)
{
	const struct mtk_mali_sched_group *g;

	for (g = sched->groups; g != NULL; g = g->next) {
		uint32_t q;
		if (g->queues == NULL) {
			continue;
		}
		for (q = 0u; q < g->queue_count; q++) {
			if (g->queues[q].pending_count > 0u) {
				return true;
			}
		}
	}
	return false;
}

static void
sched_wake_irq_worker(struct mtk_mali_sched *sched)
{
#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
	if (sched != NULL && sched->irqs_attached) {
		thread_wakeup((event_t)&sched->irq_event);
	}
#else
	(void)sched;
#endif
}

int
mtk_mali_sched_set_opp(struct mtk_mali_sched *sched, uint32_t opp_idx)
{
	int rc;

	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	sched_lock(sched);
	rc = sched_apply_opp_locked(sched, opp_idx);
	if (rc == MTK_PANTHOR_OK) {
		sched->base_opp_idx = opp_idx;
		sched->stats.base_opp_idx = opp_idx;
		if (sched->idle_opp_idx < sched->base_opp_idx) {
			sched->idle_opp_idx = sched->base_opp_idx;
			sched->stats.idle_opp_idx = sched->idle_opp_idx;
		}
		sched->idle_opp_active = false;
	}
	sched_unlock(sched);
	return rc;
}

int
mtk_mali_sched_poll_idle_opp(struct mtk_mali_sched *sched)
{
	uint64_t now_ns;
	int rc = MTK_PANTHOR_OK;

	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	sched_lock(sched);
	if (!sched->ready || sched->quiescing || sched->quiesced || sched->recovering ||
	    sched->idle_opp_delay_ns == 0ULL || sched->num_opps == 0u ||
	    sched->idle_opp_idx <= sched->base_opp_idx || sched->idle_opp_active) {
		sched_unlock(sched);
		return MTK_PANTHOR_OK;
	}
	if (sched_has_pending_work_locked(sched)) {
		sched->last_idle_ns = 0ULL;
		sched_unlock(sched);
		return MTK_PANTHOR_OK;
	}
	now_ns = sched_now_monotonic_ns(sched);
	if (sched->last_idle_ns == 0ULL) {
		sched->last_idle_ns = now_ns;
		sched_unlock(sched);
		return MTK_PANTHOR_OK;
	}
	if (now_ns >= sched->last_idle_ns &&
	    (now_ns - sched->last_idle_ns) >= sched->idle_opp_delay_ns) {
		rc = sched_apply_opp_locked(sched, sched->idle_opp_idx);
		if (rc == MTK_PANTHOR_OK) {
			sched->idle_opp_active = true;
			sched->stats.opp_idle_drops++;
		}
	}
	sched_unlock(sched);
	return rc;
}

static void
sched_do_hint_boost_locked(struct mtk_mali_sched *sched)
{
	if (!sched->ready || sched->quiescing || sched->quiesced || sched->recovering ||
	    sched->num_opps == 0u) {
		return;
	}
	if (sched->idle_opp_active || sched->active_opp_idx > sched->base_opp_idx) {
		if (sched_apply_opp_locked(sched, sched->base_opp_idx) == MTK_PANTHOR_OK) {
			sched->idle_opp_active = false;
			sched->last_idle_ns = sched_now_monotonic_ns(sched);
			sched->stats.opp_boosts++;
			sched->stats.opp_hint_boosts++;
		}
	} else if (!sched_has_pending_work_locked(sched)) {
		/* Refresh idle timer on touch so GPU stays warm for another idle window */
		sched->last_idle_ns = sched_now_monotonic_ns(sched);
	}
}

void
mtk_mali_sched_hint_boost(struct mtk_mali_sched *sched)
{
	if (sched == NULL) {
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
	if (!sched->ready || sched->quiescing || sched->quiesced || !sched->irqs_attached ||
	    sched->idle_opp_delay_ns == 0ULL) {
		return;
	}
	/* Non-blocking handoff to mtk-mali-irq worker so touch path never sleeps on GPUEB IPI */
	{
		boolean_t istate = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&sched->irq_spin);
		sched->hint_boost_pending = true;
		lck_spin_unlock(&sched->irq_spin);
		ml_set_interrupts_enabled(istate);
		thread_wakeup((event_t)&sched->irq_event);
	}
#else
	sched_lock(sched);
	sched_do_hint_boost_locked(sched);
	sched_unlock(sched);
#endif
}

/* =========================================================================
 * Forward Declarations (CSG / AS / IRQ mutual helpers)
 * ========================================================================= */

static int sched_csg_suspend_slot_locked(struct mtk_mali_sched *sched, uint32_t slot);
static int sched_csg_terminate_slot_locked(struct mtk_mali_sched *sched, uint32_t slot);
static bool sched_retire_group_fences_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp, struct sched_completion_batch *batch);
static bool sched_abort_group_fences_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp, int err_status, struct sched_completion_batch *batch);
static int sched_wait_seq_internal(struct mtk_mali_sched *sched,
    uint64_t target_seq, int64_t timeout_ns);
static uint64_t sched_group_last_pending_seq_locked(const struct mtk_mali_sched_group *grp);
static void sched_update_completed_watermark_locked(struct mtk_mali_sched *sched);
static void sched_reset_group_queues_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp);
static int sched_recover_gpu_locked(struct mtk_mali_sched *sched,
    const char *reason, uint64_t target_seq, struct sched_completion_batch *batch);

/* =========================================================================
 * Dynamic LRU AS1..AS7 Hardware Slot Allocator (AS0 Permanently Pinned to MCU)
 * ========================================================================= */

static void
sched_mmu_write_mask_locked(struct mtk_mali_sched *sched)
{
	if (!sched->quiesced && sched->irqs_attached) {
		mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, sched->mmu_int_mask);
		mtk_mali_dsb_sy();
	}
}

static void
sched_vm_unpin_as_locked(struct mtk_mali_sched *sched, struct mtk_mali_sched_vm *vm)
{
	if (vm == NULL || vm->as_id < 1 || vm->as_id >= (int32_t)MTK_MALI_SCHED_MAX_AS) {
		return;
	}
	if (sched->as_slots[vm->as_id].vm == vm &&
	    sched->as_slots[vm->as_id].active_refs > 0u) {
		sched->as_slots[vm->as_id].active_refs--;
	}
}

static int
sched_evict_one_csg_for_as_locked(struct mtk_mali_sched *sched,
    const struct mtk_mali_sched_group *exclude_grp)
{
	uint32_t attempt;

	for (attempt = 0u; attempt < 8u; attempt++) {
		uint32_t best_slot = MALI_CSF_MAX_CSGS;
		uint64_t best_score = UINT64_MAX;
		uint32_t s;

		for (s = 0u; s < sched->fw.group_num; s++) {
			struct mtk_mali_sched_group *g = sched->csg_slots[s].group;
			uint64_t last_seq;
			uint64_t score;

			if (g == NULL || g == exclude_grp || g->csg_activating || g->csg_suspending) {
				continue;
			}
			last_seq = sched_group_last_pending_seq_locked(g);
			score = ((uint64_t)(last_seq != 0ULL ? 1u : 0u) << 62) |
			    (sched->csg_slots[s].lru_stamp & 0x3FFFFFFFFFFFFFFFULL);
			if (score < best_score) {
				best_score = score;
				best_slot = s;
			}
		}
		if (best_slot >= sched->fw.group_num) {
			return MTK_PANTHOR_ERR_BUSY;
		}
		{
			struct mtk_mali_sched_group *victim = sched->csg_slots[best_slot].group;
			uint64_t wait_seq = sched_group_last_pending_seq_locked(victim);
			if (wait_seq != 0ULL) {
				sched_unlock(sched);
				(void)sched_wait_seq_internal(sched, wait_seq, -1);
				sched_lock(sched);
				if (sched->quiescing || sched->quiesced) {
					return MTK_PANTHOR_ERR_IO;
				}
				continue;
			}
		}
		return sched_csg_suspend_slot_locked(sched, best_slot);
	}
	return MTK_PANTHOR_ERR_BUSY;
}

static int
sched_vm_ensure_as_locked(struct mtk_mali_sched *sched, struct mtk_mali_sched_vm *vm,
    bool pin_active, const struct mtk_mali_sched_group *exclude_grp)
{
	uint32_t as_present;
	uint32_t chosen = 0u;
	uint32_t a;
	int mmu_rc;

	if (vm == NULL || vm->mmu_vm == NULL || vm->unusable) {
		return MTK_PANTHOR_ERR_FAULT;
	}
	if (sched->quiesced) {
		return MTK_PANTHOR_ERR_IO;
	}

	/* Already loaded in a user AS1..AS7 slot */
	if (vm->as_id >= 1 && vm->as_id < (int32_t)MTK_MALI_SCHED_MAX_AS &&
	    sched->as_slots[vm->as_id].vm == vm) {
		sched->as_slots[vm->as_id].lru_stamp = ++sched->as_lru_clock;
		if (pin_active) {
			sched->as_slots[vm->as_id].active_refs++;
		}
		return MTK_PANTHOR_OK;
	}

	as_present = sched->gpu_info.as_present;

	/* 1. Try to find a free user AS slot (strictly AS1..AS7; AS0 is pinned to MCU) */
	for (a = 1u; a < MTK_MALI_SCHED_MAX_AS; a++) {
		if ((as_present & (1u << a)) != 0u &&
		    !sched->as_slots[a].pinned_mcu &&
		    sched->as_slots[a].vm == NULL) {
			chosen = a;
			break;
		}
	}

	/* 2. LRU eviction of an unpinned user AS slot if all AS1..AS7 are occupied */
	if (chosen == 0u) {
		uint64_t best_stamp = UINT64_MAX;

		for (a = 1u; a < MTK_MALI_SCHED_MAX_AS; a++) {
			if ((as_present & (1u << a)) == 0u || sched->as_slots[a].pinned_mcu) {
				continue;
			}
			if (sched->as_slots[a].active_refs == 0u &&
			    sched->as_slots[a].lru_stamp < best_stamp) {
				best_stamp = sched->as_slots[a].lru_stamp;
				chosen = a;
			}
		}

		/* If every user AS is pinned by an active CSG, suspend the LRU CSG first */
		if (chosen == 0u) {
			int ev_rc = sched_evict_one_csg_for_as_locked(sched, exclude_grp);
			if (ev_rc != MTK_PANTHOR_OK) {
				return ev_rc;
			}
			for (a = 1u; a < MTK_MALI_SCHED_MAX_AS; a++) {
				if ((as_present & (1u << a)) == 0u || sched->as_slots[a].pinned_mcu) {
					continue;
				}
				if (sched->as_slots[a].active_refs == 0u &&
				    sched->as_slots[a].lru_stamp < best_stamp) {
					best_stamp = sched->as_slots[a].lru_stamp;
					chosen = a;
				}
			}
		}

		if (chosen == 0u) {
			return MTK_PANTHOR_ERR_BUSY;
		}

		/* Evict victim VM from chosen AS slot (flushes GPU caches + TLB) */
		{
			struct mtk_mali_sched_vm *victim = sched->as_slots[chosen].vm;
			sched->mmu_int_mask &= ~(1u << chosen);
			sched_mmu_write_mask_locked(sched);

			mmu_rc = mtk_mali_mmu_as_disable(sched->ops, chosen,
			    victim != NULL ? victim->mmu_vm : NULL, true, sched->timeout_us);
			if (mmu_rc != MTK_MALI_MMU_OK) {
				return sched_mmu_err_to_status(mmu_rc);
			}
			if (victim != NULL) {
				victim->as_id = -1;
			}
			sched->as_slots[chosen].vm = NULL;
			sched->as_slots[chosen].active_refs = 0u;
			sched->as_slots[chosen].faulty = false;
			sched->stats.as_evictions++;
		}
	}

	/* 3. Program target VM into chosen AS slot */
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, (1u << chosen));
	sched->mmu_int_mask |= (1u << chosen);
	sched_mmu_write_mask_locked(sched);

	mmu_rc = mtk_mali_mmu_as_enable(sched->ops, chosen, vm->mmu_vm, sched->timeout_us);
	if (mmu_rc != MTK_MALI_MMU_OK) {
		sched->mmu_int_mask &= ~(1u << chosen);
		sched_mmu_write_mask_locked(sched);
		return sched_mmu_err_to_status(mmu_rc);
	}

	vm->as_id = (int32_t)chosen;
	sched->as_slots[chosen].vm = vm;
	sched->as_slots[chosen].active_refs = pin_active ? 1u : 0u;
	sched->as_slots[chosen].lru_stamp = ++sched->as_lru_clock;
	sched->as_slots[chosen].faulty = false;
	sched->stats.as_activations++;
	return MTK_PANTHOR_OK;
}

static void
sched_vm_release_as_locked(struct mtk_mali_sched *sched, struct mtk_mali_sched_vm *vm)
{
	int32_t as_id;

	if (vm == NULL || vm->as_id < 1 || vm->as_id >= (int32_t)MTK_MALI_SCHED_MAX_AS) {
		return;
	}
	as_id = vm->as_id;
	if (sched->as_slots[as_id].vm != vm) {
		vm->as_id = -1;
		return;
	}
	sched->mmu_int_mask &= ~(1u << (uint32_t)as_id);
	sched_mmu_write_mask_locked(sched);
	if (!sched->quiesced) {
		(void)mtk_mali_mmu_as_disable(sched->ops, (uint32_t)as_id, vm->mmu_vm,
		    true, sched->timeout_us);
	}
	sched->as_slots[as_id].vm = NULL;
	sched->as_slots[as_id].active_refs = 0u;
	sched->as_slots[as_id].faulty = false;
	vm->as_id = -1;
}

/* =========================================================================
 * CSG Slot Programming, Suspend, Resume, Terminate & Rotation
 * ========================================================================= */

static void
sched_ring_glb_doorbell_unlocked_swap(struct mtk_mali_sched *sched, uint32_t csg_mask)
{
	/* Toggle GLB doorbell_req under lock, then ring hardware DB0 unlocked */
	mtk_mali_fw_toggle_reqs32(sched->ops,
	    &sched->fw.glb.input->doorbell_req,
	    &sched->fw.glb.output->doorbell_ack,
	    csg_mask);
	sched_unlock(sched);
	mtk_mali_fw_ring_doorbell(sched->ops, MALI_CSF_GLB_DOORBELL_ID);
	sched_lock(sched);
}

static int
sched_csg_wait_ack_unlocked_swap(struct mtk_mali_sched *sched,
    struct mtk_mali_fw_csg_iface *csg, uint32_t req_mask)
{
	uint32_t acked = 0u;
	int fw_rc;

	fw_rc = mtk_mali_fw_wait_acks32(sched->ops,
	    &csg->input->req, &csg->output->ack,
	    req_mask, &acked, sched->timeout_us);
	return (fw_rc == MTK_MALI_FW_OK) ? MTK_PANTHOR_OK : MTK_PANTHOR_ERR_TIMEDOUT;
}

static int
sched_csg_suspend_slot_locked(struct mtk_mali_sched *sched, uint32_t slot)
{
	struct mtk_mali_sched_group *grp;
	struct mtk_mali_fw_csg_iface *csg;
	uint32_t q;
	int rc;

	if (slot >= sched->fw.group_num) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	grp = sched->csg_slots[slot].group;
	if (grp == NULL) {
		return MTK_PANTHOR_OK;
	}
	csg = &sched->fw.groups[slot];
	grp->csg_suspending = true;

	if (!sched->quiesced && sched->fw.mcu_booted) {
		mtk_mali_fw_update_reqs32(sched->ops, &csg->input->req,
		    MALI_CSG_STATE_SUSPEND, MALI_CSG_STATE_MASK);
		sched_ring_glb_doorbell_unlocked_swap(sched, (1u << slot));
		rc = sched_csg_wait_ack_unlocked_swap(sched, csg, MALI_CSG_STATE_MASK);
		if (rc != MTK_PANTHOR_OK) {
			grp->csg_suspending = false;
			return sched_csg_terminate_slot_locked(sched, slot);
		}
	}

	/* Sync queue extract pointers before detaching slot */
	for (q = 0u; q < grp->queue_count; q++) {
		mtk_mali_p2_cache_inv_poc(sched->ops, grp->queues[q].kcs_output,
		    sizeof(*grp->queues[q].kcs_output));
		grp->queues[q].extract = mtk_mali_plain_rd64(&grp->queues[q].kcs_output->extract);
	}

	sched_vm_unpin_as_locked(sched, grp->vm);
	grp->csg_slot = -1;
	grp->hw_state = GROUP_HW_SUSPENDED;
	grp->csg_suspending = false;
	sched->csg_slots[slot].group = NULL;
	sched->stats.csg_rotations++;
	sched_wake_seq_waiters_locked(sched);
	return MTK_PANTHOR_OK;
}

static int
sched_csg_terminate_slot_locked(struct mtk_mali_sched *sched, uint32_t slot)
{
	struct mtk_mali_sched_group *grp;
	struct mtk_mali_fw_csg_iface *csg;
	uint32_t q;
	int rc = MTK_PANTHOR_OK;

	if (slot >= sched->fw.group_num) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	grp = sched->csg_slots[slot].group;
	if (grp == NULL) {
		return MTK_PANTHOR_OK;
	}
	csg = &sched->fw.groups[slot];

	if (!sched->quiesced && sched->fw.mcu_booted) {
		for (q = 0u; q < grp->queue_count; q++) {
			struct mtk_mali_fw_cs_iface *cs = &csg->streams[q];
			mtk_mali_fw_update_reqs32(sched->ops, &cs->input->req,
			    MALI_CS_STATE_STOP, MALI_CS_STATE_MASK);
		}
		mtk_mali_fw_update_reqs32(sched->ops, &csg->input->req,
		    MALI_CSG_STATE_TERMINATE, MALI_CSG_STATE_MASK);
		sched_ring_glb_doorbell_unlocked_swap(sched, (1u << slot));
		rc = sched_csg_wait_ack_unlocked_swap(sched, csg, MALI_CSG_STATE_MASK);
	}

	sched_vm_unpin_as_locked(sched, grp->vm);
	grp->csg_slot = -1;
	grp->hw_state = GROUP_HW_TERMINATED;
	sched->csg_slots[slot].group = NULL;
	return rc;
}

static int
sched_group_schedule_locked(struct mtk_mali_sched *sched, struct mtk_mali_sched_group *grp)
{
	uint32_t slot;
	uint32_t i;
	uint32_t q;
	uint32_t queue_mask;
	uint32_t state_cmd;
	uint32_t csg_prio;
	uint64_t ep_req;
	struct mtk_mali_fw_csg_iface *csg;
	int rc;

	for (;;) {
		if (grp->destroyed || sched->quiescing || sched->quiesced) {
			return MTK_PANTHOR_ERR_IO;
		}
		if (grp->csg_activating || grp->csg_suspending) {
			sched_sleep_seq_us_locked(sched, 100u);
			continue;
		}
		if (grp->csg_slot >= 0 && (uint32_t)grp->csg_slot < sched->fw.group_num &&
		    sched->csg_slots[grp->csg_slot].group == grp) {
			sched->csg_slots[grp->csg_slot].lru_stamp = ++sched->csg_lru_clock;
			if (grp->vm->as_id >= 1 && grp->vm->as_id < (int32_t)MTK_MALI_SCHED_MAX_AS) {
				sched->as_slots[grp->vm->as_id].lru_stamp = ++sched->as_lru_clock;
			}
			return MTK_PANTHOR_OK;
		}

		/* 1. Find a free CSG slot using round-robin cursor */
		slot = MALI_CSF_MAX_CSGS;
		for (i = 0u; i < sched->fw.group_num; i++) {
			uint32_t cand = (sched->csg_rr_cursor + i) % sched->fw.group_num;
			if (sched->csg_slots[cand].group == NULL) {
				slot = cand;
				sched->csg_rr_cursor = (cand + 1u) % sched->fw.group_num;
				break;
			}
		}

		/* 2. If all CSG slots are occupied, evict LRU (preferring idle, draining busy victims first) */
		if (slot >= sched->fw.group_num) {
			uint64_t best_score = UINT64_MAX;
			for (i = 0u; i < sched->fw.group_num; i++) {
				struct mtk_mali_sched_group *cand_g = sched->csg_slots[i].group;
				uint64_t last_seq;
				uint64_t score;

				if (cand_g == NULL) {
					slot = i;
					break;
				}
				if (cand_g == grp || cand_g->csg_activating || cand_g->csg_suspending) {
					continue;
				}
				last_seq = sched_group_last_pending_seq_locked(cand_g);
				score = ((uint64_t)(last_seq != 0ULL ? 1u : 0u) << 62) |
				        ((uint64_t)cand_g->priority << 56) |
				        (sched->csg_slots[i].lru_stamp & 0x00FFFFFFFFFFFFFFULL);
				if (score < best_score) {
					best_score = score;
					slot = i;
				}
			}
			if (slot >= sched->fw.group_num) {
				sched_sleep_seq_us_locked(sched, 100u);
				continue;
			}
			if (sched->csg_slots[slot].group != NULL) {
				uint64_t victim_seq = sched_group_last_pending_seq_locked(
				    sched->csg_slots[slot].group);
				if (victim_seq != 0ULL) {
					sched_unlock(sched);
					(void)sched_wait_seq_internal(sched, victim_seq, -1);
					sched_lock(sched);
					continue;
				}
				rc = sched_csg_suspend_slot_locked(sched, slot);
				if (rc != MTK_PANTHOR_OK) {
					return rc;
				}
				if (sched->csg_slots[slot].group != NULL) {
					continue;
				}
			}
		}

		/*
		 * Reserve csg_slots[slot] BEFORE any unlock (AS eviction or GLB doorbell)
		 * so concurrent async submitters can never claim the same slot.
		 */
		sched->csg_slots[slot].group = grp;
		sched->csg_slots[slot].lru_stamp = ++sched->csg_lru_clock;
		grp->csg_slot = (int32_t)slot;
		grp->csg_activating = true;
		break;
	}

	/* 3. Ensure & pin the group's VM in hardware AS1..AS7 (never touching AS0!) */
	rc = sched_vm_ensure_as_locked(sched, grp->vm, true, grp);
	if (rc != MTK_PANTHOR_OK) {
		grp->csg_activating = false;
		grp->csg_slot = -1;
		sched->csg_slots[slot].group = NULL;
		sched_wake_seq_waiters_locked(sched);
		return rc;
	}

	csg = &sched->fw.groups[slot];
	queue_mask = 0u;

	/* 4. Program all CS queues in this group */
	for (q = 0u; q < grp->queue_count; q++) {
		struct mtk_mali_sched_queue *sq = &grp->queues[q];
		struct mtk_mali_fw_cs_iface *cs = &csg->streams[q];

		mtk_mali_plain_wr64(&sq->kcs_input->insert, sq->insert);
		mtk_mali_plain_wr64(&sq->kcs_input->extract, sq->extract);
		mtk_mali_p2_cache_flush_poc(sched->ops, sq->kcs_input, sizeof(*sq->kcs_input));

		mtk_mali_plain_wr64(&cs->input->ringbuf_base, sq->ringbuf_gpu_va);
		mtk_mali_plain_wr32(&cs->input->ringbuf_size, sq->ringbuf_size);
		mtk_mali_plain_wr64(&cs->input->ringbuf_input, sq->mcu_input_va);
		mtk_mali_plain_wr64(&cs->input->ringbuf_output, sq->mcu_output_va);
		mtk_mali_plain_wr32(&cs->input->config,
		    MALI_CS_CONFIG_PRIORITY(sq->priority) |
		    MALI_CS_CONFIG_DOORBELL(slot + 1u));
		mtk_mali_plain_wr32(&cs->input->ack_irq_mask, 0xFFFFFFFFu);
		mtk_mali_p2_cache_flush_poc(sched->ops, cs->input, sizeof(*cs->input));

		mtk_mali_fw_update_reqs32(sched->ops, &cs->input->req,
		    MALI_CS_IDLE_SYNC_WAIT | MALI_CS_IDLE_EMPTY | MALI_CS_STATE_START,
		    MALI_CS_IDLE_SYNC_WAIT | MALI_CS_IDLE_EMPTY | MALI_CS_STATE_MASK);

		queue_mask |= (1u << q);
	}

	/* 5. Program CSG endpoint config, AS slot, suspend buffer & START/RESUME */
	csg_prio = (grp->priority <= 3u) ? ((uint32_t)grp->priority * 4u) : 0u;
	ep_req = (uint64_t)(
	    MALI_CSG_EP_REQ_COMPUTE(grp->max_compute_cores) |
	    MALI_CSG_EP_REQ_FRAGMENT(grp->max_fragment_cores) |
	    MALI_CSG_EP_REQ_TILER(grp->max_tiler_cores) |
	    MALI_CSG_EP_REQ_PRIORITY(csg_prio));

	mtk_mali_plain_wr64(&csg->input->allow_compute, grp->compute_core_mask);
	mtk_mali_plain_wr64(&csg->input->allow_fragment, grp->fragment_core_mask);
	mtk_mali_plain_wr32(&csg->input->allow_other, (uint32_t)grp->tiler_core_mask);
	mtk_mali_fw_csg_set_endpoint_req(&sched->fw, csg, ep_req);
	mtk_mali_plain_wr64(&csg->input->suspend_buf, grp->suspend_mcu_va);
	mtk_mali_plain_wr64(&csg->input->protm_suspend_buf, 0ULL);
	mtk_mali_plain_wr32(&csg->input->config, (uint32_t)grp->vm->as_id);
	mtk_mali_plain_wr32(&csg->input->ack_irq_mask, 0xFFFFFFFFu);
	mtk_mali_p2_cache_flush_poc(sched->ops, csg->input, sizeof(*csg->input));

	mtk_mali_fw_toggle_reqs32(sched->ops,
	    &csg->input->doorbell_req, &csg->output->doorbell_ack, queue_mask);

	state_cmd = (grp->hw_state == GROUP_HW_SUSPENDED) ?
	    MALI_CSG_STATE_RESUME : MALI_CSG_STATE_START;
	mtk_mali_fw_update_reqs32(sched->ops, &csg->input->req, state_cmd, MALI_CSG_STATE_MASK);
	mtk_mali_fw_toggle_reqs32(sched->ops, &csg->input->req, &csg->output->ack,
	    MALI_CSG_ENDPOINT_CONFIG);

	sched_ring_glb_doorbell_unlocked_swap(sched, (1u << slot));

	rc = sched_csg_wait_ack_unlocked_swap(sched, csg,
	    MALI_CSG_STATE_MASK | MALI_CSG_ENDPOINT_CONFIG);
	if (rc != MTK_PANTHOR_OK) {
		sched_vm_unpin_as_locked(sched, grp->vm);
		grp->csg_activating = false;
		grp->csg_slot = -1;
		sched->csg_slots[slot].group = NULL;
		sched_wake_seq_waiters_locked(sched);
		return rc;
	}

	grp->csg_activating = false;
	grp->hw_state = GROUP_HW_ACTIVE;
	sched->csg_slots[slot].lru_stamp = ++sched->csg_lru_clock;
	sched_wake_seq_waiters_locked(sched);
	return MTK_PANTHOR_OK;
}

/* =========================================================================
 * Valhall v10/v11 Tiler Heap Chunk Allocation & CS_TILER_OOM Handler
 * ========================================================================= */

static int
sched_heap_alloc_chunk_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_tiler_heap *heap, bool initial_chunk,
    uint64_t *out_encoded_va)
{
	struct mtk_mali_sched_vm *vm = heap->vm;
	struct mtk_mali_sched_heap_chunk *chunk;
	struct mtk_mali_heap_chunk_header *hdr;
	size_t alloc_size;
	uint64_t gpu_va;
	int mmu_rc;

	if (vm == NULL || vm->mmu_vm == NULL || vm->unusable) {
		return MTK_PANTHOR_ERR_FAULT;
	}

	alloc_size = mtk_mali_round_up_size((size_t)heap->chunk_size, MTK_MALI_HOST_PAGE_SIZE);
	if (alloc_size == 0u) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	chunk = (struct mtk_mali_sched_heap_chunk *)mtk_mali_p2_zalloc_meta(
	    sched->ops, sizeof(*chunk));
	if (chunk == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}

	chunk->kva = mtk_mali_p2_alloc_wired(sched->ops, alloc_size);
	if (chunk->kva == NULL) {
		mtk_mali_p2_free_meta(sched->ops, chunk, sizeof(*chunk));
		return MTK_PANTHOR_ERR_NOMEM;
	}
	chunk->alloc_size = alloc_size;
	chunk->map_size = heap->chunk_size;

	gpu_va = va_pool_alloc(&vm->k_va_pool, sched->ops,
	    (uint64_t)heap->chunk_size, MTK_MALI_GPU_PAGE_SIZE);
	if (gpu_va == 0ULL) {
		mtk_mali_p2_free_wired(sched->ops, chunk->kva, alloc_size);
		mtk_mali_p2_free_meta(sched->ops, chunk, sizeof(*chunk));
		return MTK_PANTHOR_ERR_NOMEM;
	}
	chunk->gpu_va = gpu_va;

	/* Initialize Valhall v10/v11 heap chunk header verbatim from panthor_heap.c */
	hdr = (struct mtk_mali_heap_chunk_header *)chunk->kva;
	memset(hdr, 0, sizeof(*hdr));
	if (initial_chunk && heap->chunks != NULL) {
		uint64_t prev_gpuva = heap->chunks->gpu_va;
		uint64_t next_encoded = (prev_gpuva & ~0xFFFULL) |
		    ((uint64_t)heap->chunk_size >> 12);
		mtk_mali_plain_wr64(&hdr->next, next_encoded);
	}
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(sched->ops, hdr, sizeof(*hdr));

	mmu_rc = mtk_mali_mmu_vm_map_kva(vm->mmu_vm, gpu_va, chunk->kva,
	    (uint64_t)heap->chunk_size,
	    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC);
	if (mmu_rc != MTK_MALI_MMU_OK) {
		va_pool_free(&vm->k_va_pool, sched->ops, gpu_va, (uint64_t)heap->chunk_size);
		mtk_mali_p2_free_wired(sched->ops, chunk->kva, alloc_size);
		mtk_mali_p2_free_meta(sched->ops, chunk, sizeof(*chunk));
		return sched_mmu_err_to_status(mmu_rc);
	}

	if (vm->as_id >= 1 && !sched->quiesced) {
		(void)mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
		    gpu_va, (uint64_t)heap->chunk_size, MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
	}

	chunk->next = heap->chunks;
	heap->chunks = chunk;
	heap->chunk_count++;

	if (out_encoded_va != NULL) {
		*out_encoded_va = (gpu_va & ~0xFFFULL) | ((uint64_t)heap->chunk_size >> 12);
	}
	return MTK_PANTHOR_OK;
}

static void
sched_heap_free_chunks_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_tiler_heap *heap)
{
	struct mtk_mali_sched_vm *vm = heap->vm;
	struct mtk_mali_sched_heap_chunk *cur = heap->chunks;

	while (cur != NULL) {
		struct mtk_mali_sched_heap_chunk *nxt = cur->next;

		if (vm != NULL && vm->mmu_vm != NULL) {
			(void)mtk_mali_mmu_vm_unmap_pages(vm->mmu_vm, cur->gpu_va,
			    (uint64_t)cur->map_size, NULL);
			if (vm->as_id >= 1 && !sched->quiesced) {
				(void)mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
				    cur->gpu_va, (uint64_t)cur->map_size,
				    MALI_AS_CMD_FLUSH_MEM, sched->timeout_us);
			}
			va_pool_free(&vm->k_va_pool, sched->ops, cur->gpu_va,
			    (uint64_t)cur->map_size);
		}
		if (cur->kva != NULL) {
			mtk_mali_p2_free_wired(sched->ops, cur->kva, cur->alloc_size);
		}
		mtk_mali_p2_free_meta(sched->ops, cur, sizeof(*cur));
		cur = nxt;
	}
	heap->chunks = NULL;
	heap->chunk_count = 0u;
}

static void
sched_handle_tiler_oom_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp, uint32_t csg_id, uint32_t cs_id)
{
	struct mtk_mali_fw_csg_iface *csg = &sched->fw.groups[csg_id];
	struct mtk_mali_fw_cs_iface *cs = &csg->streams[cs_id];
	struct mtk_mali_sched_tiler_heap *heap = NULL;
	uint64_t heap_address;
	uint32_t vt_start;
	uint32_t vt_end;
	uint32_t frag_end;
	uint32_t renderpasses_in_flight;
	uint64_t new_chunk_va = 0ULL;
	uint32_t i;

	sched->stats.tiler_oom_events++;

	mtk_mali_p2_cache_inv_poc(sched->ops, cs->output, sizeof(*cs->output));
	heap_address = mtk_mali_plain_rd64(&cs->output->heap_address);
	vt_start = mtk_mali_plain_rd32(&cs->output->heap_vt_start);
	vt_end = mtk_mali_plain_rd32(&cs->output->heap_vt_end);
	frag_end = mtk_mali_plain_rd32(&cs->output->heap_frag_end);

	if (grp != NULL && grp->vm != NULL) {
		for (i = 0u; i < MTK_MALI_MAX_HEAPS_PER_VM; i++) {
			if (grp->vm->heaps[i] != NULL &&
			    grp->vm->heaps[i]->ctx_gpu_va == heap_address) {
				heap = grp->vm->heaps[i];
				break;
			}
		}
	}

	if (heap == NULL || frag_end > vt_end || vt_end >= vt_start) {
		if (grp != NULL) {
			grp->fatal_queues |= (1u << cs_id);
			grp->state_flags |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
		}
		sched->stats.tiler_oom_denied++;
	} else {
		renderpasses_in_flight = vt_start - frag_end;
		if (renderpasses_in_flight > heap->target_in_flight ||
		    heap->chunk_count >= heap->max_chunks) {
			new_chunk_va = 0ULL;
			sched->stats.tiler_oom_denied++;
		} else {
			int grow_rc = sched_heap_alloc_chunk_locked(sched, heap, false, &new_chunk_va);
			if (grow_rc == MTK_PANTHOR_OK) {
				sched->stats.tiler_oom_grows++;
			} else {
				new_chunk_va = 0ULL;
				sched->stats.tiler_oom_denied++;
			}
		}
	}

	if (sched->stats.tiler_oom_events <= 16ULL) {
		mtk_mali_p2_logf(sched->ops,
		    "mtk-mali-sched: CS_TILER_OOM #%llu csg=%u cs=%u heap=0x%016llx vt=%u..%u frag=%u new=0x%016llx",
		    (unsigned long long)sched->stats.tiler_oom_events,
		    (unsigned int)csg_id, (unsigned int)cs_id,
		    (unsigned long long)heap_address,
		    (unsigned int)vt_start, (unsigned int)vt_end,
		    (unsigned int)frag_end, (unsigned long long)new_chunk_va);
	}

	/* Reply to FW with new chunk (or 0) and acknowledge CS_TILER_OOM */
	mtk_mali_plain_wr64(&cs->input->heap_start, new_chunk_va);
	mtk_mali_plain_wr64(&cs->input->heap_end, new_chunk_va);
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(sched->ops, cs->input, sizeof(*cs->input));

	mtk_mali_fw_update_reqs32(sched->ops, &cs->input->req,
	    mtk_mali_plain_rd32(&cs->output->ack), MALI_CS_TILER_OOM);
	mtk_mali_fw_toggle_reqs32(sched->ops,
	    &csg->input->doorbell_req, &csg->output->doorbell_ack, (1u << cs_id));

	sched_ring_glb_doorbell_unlocked_swap(sched, (1u << csg_id));
}

/* =========================================================================
 * Queue Fence Retirement & Fault Abort Helpers
 * ========================================================================= */

static uint64_t
sched_group_last_pending_seq_locked(const struct mtk_mali_sched_group *grp)
{
	uint64_t max_seq = 0ULL;
	uint32_t q;

	if (grp == NULL || grp->queues == NULL) {
		return 0ULL;
	}
	for (q = 0u; q < grp->queue_count; q++) {
		const struct mtk_mali_sched_queue *sq = &grp->queues[q];
		if (sq->pending_count > 0u) {
			uint32_t last_idx = (sq->pending_head + sq->pending_count - 1u) %
			    MTK_MALI_SCHED_MAX_PENDING_FENCES;
			if (sq->pending[last_idx].seq > max_seq) {
				max_seq = sq->pending[last_idx].seq;
			}
		}
	}
	return max_seq;
}

static bool
sched_is_seq_pending_locked(const struct mtk_mali_sched *sched, uint64_t target_seq)
{
	const struct mtk_mali_sched_group *g;

	for (g = sched->groups; g != NULL; g = g->next) {
		uint32_t q;
		if (g->queues == NULL) {
			continue;
		}
		for (q = 0u; q < g->queue_count; q++) {
			const struct mtk_mali_sched_queue *sq = &g->queues[q];
			uint32_t k;
			for (k = 0u; k < sq->pending_count; k++) {
				uint32_t idx = (sq->pending_head + k) % MTK_MALI_SCHED_MAX_PENDING_FENCES;
				if (sq->pending[idx].seq == target_seq) {
					return true;
				}
			}
		}
	}
	return false;
}

static void
sched_update_completed_watermark_locked(struct mtk_mali_sched *sched)
{
	uint64_t min_pending = UINT64_MAX;
	const struct mtk_mali_sched_group *g;
	uint64_t watermark;

	for (g = sched->groups; g != NULL; g = g->next) {
		uint32_t q;
		if (g->queues == NULL) {
			continue;
		}
		for (q = 0u; q < g->queue_count; q++) {
			const struct mtk_mali_sched_queue *sq = &g->queues[q];
			if (sq->pending_count > 0u) {
				uint64_t hseq = sq->pending[sq->pending_head].seq;
				if (hseq < min_pending) {
					min_pending = hseq;
				}
			}
		}
	}
	watermark = (min_pending == UINT64_MAX) ? sched->next_seq :
	    ((min_pending > 0ULL) ? (min_pending - 1ULL) : 0ULL);
	sched->completed_seq = watermark;
	sched->stats.completed_seq = watermark;
	if (min_pending == UINT64_MAX) {
		if (sched->last_idle_ns == 0ULL) {
			sched->last_idle_ns = sched_now_monotonic_ns(sched);
		}
	} else {
		sched->last_idle_ns = 0ULL;
	}
}

static bool
sched_is_seq_done_locked(const struct mtk_mali_sched *sched, uint64_t target_seq)
{
	if (target_seq == 0ULL) {
		return true;
	}
	if (target_seq > sched->next_seq) {
		return false;
	}
	if (target_seq <= sched->completed_seq) {
		return true;
	}
	return !sched_is_seq_pending_locked(sched, target_seq);
}

static bool
sched_retire_group_fences_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp, struct sched_completion_batch *batch)
{
	uint32_t q;
	bool more = false;

	if (grp == NULL || grp->queues == NULL) {
		return false;
	}
	for (q = 0u; q < grp->queue_count; q++) {
		struct mtk_mali_sched_queue *sq = &grp->queues[q];
		uint64_t cur_sync;
		uint64_t cur_extract;

		mtk_mali_p2_cache_inv_poc(sched->ops, sq->kcs_output, sizeof(*sq->kcs_output));
		cur_extract = mtk_mali_plain_rd64(&sq->kcs_output->extract);
		sq->extract = cur_extract;

		if (sq->pending_count == 0u) {
			continue;
		}

		mtk_mali_p2_cache_inv_poc(sched->ops, sq->sync_kva, 64u);
		cur_sync = mtk_mali_plain_rd64((const volatile uint64_t *)sq->sync_kva);

		while (sq->pending_count > 0u) {
			struct mtk_mali_pending_fence pf = sq->pending[sq->pending_head];
			if (cur_sync < pf.target_sync) {
				break;
			}
			if (!sched_comp_can_push(sched, batch)) {
				more = true;
				break;
			}
			sq->pending_head = (sq->pending_head + 1u) % MTK_MALI_SCHED_MAX_PENDING_FENCES;
			sq->pending_count--;
			sq->last_retired_sync = pf.target_sync;
			if (!pf.is_sync_only) {
				sched->stats.jobs_completed++;
			}
			sched_comp_push(sched, batch, pf.seq, MTK_PANTHOR_OK);
		}
	}
	sched_update_completed_watermark_locked(sched);
	return more;
}

static bool
sched_abort_group_fences_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp, int err_status, struct sched_completion_batch *batch)
{
	uint32_t q;
	bool more = false;

	if (grp == NULL || grp->queues == NULL) {
		return false;
	}
	for (q = 0u; q < grp->queue_count; q++) {
		struct mtk_mali_sched_queue *sq = &grp->queues[q];
		while (sq->pending_count > 0u) {
			struct mtk_mali_pending_fence pf;
			if (!sched_comp_can_push(sched, batch)) {
				grp->pending_abort_err = err_status;
				more = true;
				break;
			}
			pf = sq->pending[sq->pending_head];
			sq->pending_head = (sq->pending_head + 1u) % MTK_MALI_SCHED_MAX_PENDING_FENCES;
			sq->pending_count--;
			sched_record_failed_seq_locked(sched, pf.seq);
			if (!pf.is_sync_only) {
				sched->stats.jobs_failed++;
			}
			sched_comp_push(sched, batch, pf.seq, err_status);
		}
	}
	if (!more) {
		grp->pending_abort_err = 0;
	}
	sched_update_completed_watermark_locked(sched);
	return more;
}

static bool
sched_drain_fences_chunk_locked(struct mtk_mali_sched *sched,
    struct sched_completion_batch *batch)
{
	struct mtk_mali_sched_group *g;
	bool more = false;

	for (g = sched->groups; g != NULL; g = g->next) {
		if (g->pending_abort_err != 0) {
			if (sched_abort_group_fences_locked(sched, g, g->pending_abort_err, batch)) {
				more = true;
			}
		} else if (g->csg_slot >= 0 && !g->csg_activating) {
			if (sched_retire_group_fences_locked(sched, g, batch)) {
				more = true;
			}
		}
	}
	return more;
}

/* =========================================================================
 * GICv3 IRQ Handlers: GPU_INT (616), MMU_INT (617), JOB_INT (618)
 * ========================================================================= */

static void
sched_process_gpu_irq_locked(struct mtk_mali_sched *sched)
{
	uint32_t stat;

	if (sched->quiesced || sched->recovering) {
		return;
	}
	stat = mtk_mali_p2_rd32(sched->ops, MALI_GPU_INT_STAT);
	if (stat == 0u) {
		stat = mtk_mali_p2_rd32(sched->ops, MALI_GPU_INT_RAWSTAT) &
		    MALI_SCHED_GPU_IRQ_DEFAULT_MASK;
	}
	if (stat == 0u) {
		return;
	}
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, stat);
	sched->stats.gpu_irqs++;

	if ((stat & (MALI_SCHED_GPU_IRQ_FAULT | MALI_SCHED_GPU_IRQ_PROTM_FAULT)) != 0u) {
		uint32_t fstat = mtk_mali_p2_rd32(sched->ops, MALI_SCHED_GPU_FAULT_STATUS);
		uint64_t faddr = mtk_mali_p2_rd64(sched->ops, MALI_SCHED_GPU_FAULT_ADDR);
		sched->stats.gpu_faults++;
		sched->stats.last_gpu_fault_status = fstat;
		sched->stats.last_gpu_fault_addr = faddr;
	}
	sched_wake_seq_waiters_locked(sched);
}

static void
sched_process_mmu_irq_locked(struct mtk_mali_sched *sched,
    struct sched_completion_batch *batch)
{
	uint32_t stat;
	uint32_t faults;
	uint32_t as;

	if (sched->quiesced || sched->recovering) {
		return;
	}
	stat = mtk_mali_p2_rd32(sched->ops, MALI_SCHED_MMU_INT_STAT);
	if (stat == 0u) {
		stat = mtk_mali_p2_rd32(sched->ops, MALI_SCHED_MMU_INT_RAWSTAT) &
		    sched->mmu_int_mask;
	}
	faults = MALI_SCHED_MMU_FAULT_MASK(stat);
	if (faults == 0u) {
		return;
	}
	sched->stats.mmu_irqs++;

	for (as = 0u; as < MTK_MALI_SCHED_MAX_AS; as++) {
		uint32_t bit = (1u << as);
		uint32_t fstat;
		uint64_t faddr;

		if ((faults & bit) == 0u) {
			continue;
		}

		fstat = mtk_mali_p2_rd32(sched->ops, MALI_AS_FAULTSTATUS(as));
		faddr = mtk_mali_p2_rd64(sched->ops, MALI_AS_FAULTADDRESS(as));

		mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, bit);
		sched->mmu_int_mask &= ~bit;
		sched_mmu_write_mask_locked(sched);

		sched->stats.mmu_faults++;
		sched->stats.last_mmu_fault_as = as;
		sched->stats.last_mmu_fault_status = fstat;
		sched->stats.last_mmu_fault_addr = faddr;
		if (sched->stats.mmu_faults <= 16ULL) {
			mtk_mali_p2_logf(sched->ops,
			    "mtk-mali-sched: MMU_FAULT #%llu as=%u status=0x%08x addr=0x%016llx",
			    (unsigned long long)sched->stats.mmu_faults,
			    (unsigned int)as, (unsigned int)fstat,
			    (unsigned long long)faddr);
		}

		/* Isolate ONLY the offending user AS1..AS7 VM & its groups (never panic XNU!) */
		if (as >= 1u && sched->as_slots[as].vm != NULL) {
			struct mtk_mali_sched_vm *vm = sched->as_slots[as].vm;
			struct mtk_mali_sched_group *grp;

			vm->unusable = true;
			vm->unhandled_fault = true;
			vm->fault_status = fstat;
			vm->fault_addr = faddr;
			sched->as_slots[as].faulty = true;

			/* Terminate & fault ONLY groups bound to this offending VM */
			for (grp = sched->groups; grp != NULL; grp = grp->next) {
				if (grp->vm != vm) {
					continue;
				}
				grp->state_flags |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
				if (grp->queue_count > 0u) {
					grp->fatal_queues |= (uint32_t)((1ULL << grp->queue_count) - 1ULL);
				}
				if (grp->csg_slot >= 0) {
					(void)sched_csg_terminate_slot_locked(sched,
					    (uint32_t)grp->csg_slot);
				}
				sched_abort_group_fences_locked(sched, grp,
				    MTK_PANTHOR_ERR_FAULT, batch);
			}

			/* Disable faulty AS to prevent any further hardware accesses */
			(void)mtk_mali_mmu_as_disable(sched->ops, as, vm->mmu_vm,
			    true, sched->timeout_us);
			sched->as_slots[as].vm = NULL;
			sched->as_slots[as].active_refs = 0u;
			vm->as_id = -1;
		}
	}

	sched_wake_seq_waiters_locked(sched);
}

static void
sched_process_job_irq_locked(struct mtk_mali_sched *sched,
    struct sched_completion_batch *batch)
{
	uint32_t stat;
	uint32_t s;

	if (sched->quiesced || sched->recovering || !sched->fw.mcu_booted) {
		return;
	}
	stat = mtk_mali_p2_rd32(sched->ops, MALI_JOB_INT_STAT);
	if (stat == 0u) {
		stat = mtk_mali_p2_rd32(sched->ops, MALI_JOB_INT_RAWSTAT);
	}
	if (stat == 0u) {
		return;
	}

	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, stat);
	sched->stats.job_irqs++;

	if ((stat & MALI_JOB_INT_GLOBAL_IF) != 0u) {
		sched->stats.glb_irqs++;
	}

	for (s = 0u; s < sched->fw.group_num; s++) {
		struct mtk_mali_fw_csg_iface *csg;
		struct mtk_mali_sched_group *grp;
		uint32_t csg_req;
		uint32_t csg_ack;
		uint32_t csg_evts;
		uint32_t cs_irq_req;
		uint32_t cs_irq_ack;
		uint32_t cs_irqs;
		uint32_t c;

		if ((stat & MALI_JOB_INT_CSG_IF(s)) == 0u) {
			continue;
		}

		csg = &sched->fw.groups[s];
		grp = sched->csg_slots[s].group;

		mtk_mali_p2_cache_inv_poc(sched->ops, csg->output, sizeof(*csg->output));
		csg_req = mtk_mali_plain_rd32(&csg->input->req);
		csg_ack = mtk_mali_plain_rd32(&csg->output->ack);
		csg_evts = (csg_req ^ csg_ack) & MALI_CSG_EVT_MASK;

		cs_irq_req = mtk_mali_plain_rd32(&csg->output->cs_irq_req);
		cs_irq_ack = mtk_mali_plain_rd32(&csg->input->cs_irq_ack);
		cs_irqs = cs_irq_req ^ cs_irq_ack;

		if (cs_irqs != 0u) {
			mtk_mali_plain_wr32(&csg->input->cs_irq_ack, cs_irq_req);
			mtk_mali_dsb_sy();
			mtk_mali_p2_cache_flush_poc(sched->ops, csg->input, sizeof(*csg->input));
		}
		if (csg_evts != 0u) {
			mtk_mali_fw_update_reqs32(sched->ops, &csg->input->req, csg_ack, csg_evts);
		}

		for (c = 0u; c < sched->fw.stream_num; c++) {
			struct mtk_mali_fw_cs_iface *cs;
			uint32_t creq;
			uint32_t cack;
			uint32_t cevt;

			if ((cs_irqs & (1u << c)) == 0u) {
				continue;
			}
			cs = &csg->streams[c];
			mtk_mali_p2_cache_inv_poc(sched->ops, cs->output, sizeof(*cs->output));
			creq = mtk_mali_plain_rd32(&cs->input->req);
			cack = mtk_mali_plain_rd32(&cs->output->ack);
			cevt = (creq ^ cack) & MALI_CS_EVT_MASK;

			if ((cevt & MALI_CS_FATAL) != 0u) {
				uint32_t fatal = mtk_mali_plain_rd32(&cs->output->fatal);
				uint64_t fatal_info = mtk_mali_plain_rd64(&cs->output->fatal_info);
				sched->stats.cs_fatals++;
				if (sched->stats.cs_fatals <= 16ULL) {
					mtk_mali_p2_logf(sched->ops,
					    "mtk-mali-sched: CS_FATAL #%llu csg=%u cs=%u fatal=0x%08x info=0x%016llx",
					    (unsigned long long)sched->stats.cs_fatals,
					    (unsigned int)s, (unsigned int)c,
					    (unsigned int)fatal, (unsigned long long)fatal_info);
				}
				if (grp != NULL) {
					grp->state_flags |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
					grp->fatal_queues |= (1u << c);
					sched_abort_group_fences_locked(sched, grp,
					    MTK_PANTHOR_ERR_FAULT, batch);
				}
				mtk_mali_fw_update_reqs32(sched->ops, &cs->input->req,
				    cack, MALI_CS_FATAL);
			}
			if ((cevt & MALI_CS_FAULT) != 0u) {
				uint32_t fault = mtk_mali_plain_rd32(&cs->output->fault);
				uint64_t fault_info = mtk_mali_plain_rd64(&cs->output->fault_info);
				sched->stats.cs_faults++;
				if (sched->stats.cs_faults <= 16ULL) {
					mtk_mali_p2_logf(sched->ops,
					    "mtk-mali-sched: CS_FAULT #%llu csg=%u cs=%u fault=0x%08x info=0x%016llx",
					    (unsigned long long)sched->stats.cs_faults,
					    (unsigned int)s, (unsigned int)c,
					    (unsigned int)fault, (unsigned long long)fault_info);
				}
				mtk_mali_fw_update_reqs32(sched->ops, &cs->input->req,
				    cack, MALI_CS_FAULT);
			}
			if ((cevt & MALI_CS_TILER_OOM) != 0u) {
				sched_handle_tiler_oom_locked(sched, grp, s, c);
			}
		}

		if ((csg_evts & MALI_CSG_PROGRESS_TIMER_EVENT) != 0u && grp != NULL) {
			int32_t as_id = (grp->vm != NULL) ? grp->vm->as_id : -1;
			uint32_t as_st = (as_id >= 1 && as_id < (int32_t)MTK_MALI_SCHED_MAX_AS) ?
			    mtk_mali_p2_rd32(sched->ops, MALI_AS_STATUS((uint32_t)as_id)) : 0u;
			mtk_mali_p2_logf(sched->ops,
			    "mtk-mali-sched: CSG_PROGRESS_TIMER csg=%u as=%d pid=%d(%s) as_st=0x%x gpu_st=0x%x",
			    (unsigned int)s, (int)as_id,
			    (int)grp->owner_pid,
			    grp->owner_name[0] != '\0' ? grp->owner_name : "?",
			    (unsigned int)as_st,
			    (unsigned int)mtk_mali_p2_rd32(sched->ops, MALI_SCHED_GPU_STATUS));
			if (sched_csg_terminate_slot_locked(sched, s) != MTK_PANTHOR_OK ||
			    (as_id >= 1 && (mtk_mali_p2_rd32(sched->ops, MALI_AS_STATUS((uint32_t)as_id)) & MALI_AS_STATUS_ACTIVE) != 0u)) {
				if (sched_recover_gpu_locked(sched, "progress_timer", 0ULL, batch) != MTK_PANTHOR_OK) {
					grp->state_flags |= DRM_PANTHOR_GROUP_STATE_TIMEDOUT;
					sched_abort_group_fences_locked(sched, grp, MTK_PANTHOR_ERR_TIMEDOUT, batch);
				}
				break;
			} else {
				sched_abort_group_fences_locked(sched, grp, MTK_PANTHOR_ERR_TIMEDOUT, batch);
				sched_reset_group_queues_locked(sched, grp);
				grp->hw_state = GROUP_HW_CREATED;
			}
		}

		/* Re-fetch slot group pointer in case OOM ring unlocked briefly */
		grp = sched->csg_slots[s].group;
		if (grp != NULL) {
			sched_retire_group_fences_locked(sched, grp, batch);
		}
	}

	sched_wake_seq_waiters_locked(sched);
}

void
mtk_mali_sched_handle_gpu_irq(struct mtk_mali_sched *sched)
{
	if (sched == NULL) {
		return;
	}
	sched_lock(sched);
	sched_process_gpu_irq_locked(sched);
	sched_unlock(sched);
}

__attribute__((noinline))
void
mtk_mali_sched_handle_mmu_irq(struct mtk_mali_sched *sched)
{
	struct sched_completion_batch batch;
	bool more;

	if (sched == NULL) {
		return;
	}
	sched_comp_init(&batch);
	sched_lock(sched);
	sched_process_mmu_irq_locked(sched, &batch);
	more = sched_drain_fences_chunk_locked(sched, &batch);
	sched_unlock(sched);
	sched_comp_flush_unlocked(sched, &batch);

	while (more) {
		sched_comp_init(&batch);
		sched_lock(sched);
		more = sched_drain_fences_chunk_locked(sched, &batch);
		sched_wake_seq_waiters_locked(sched);
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &batch);
	}
}

__attribute__((noinline))
void
mtk_mali_sched_handle_job_irq(struct mtk_mali_sched *sched)
{
	struct sched_completion_batch batch;
	bool more;

	if (sched == NULL) {
		return;
	}
	sched_comp_init(&batch);
	sched_lock(sched);
	sched_process_job_irq_locked(sched, &batch);
	more = sched_drain_fences_chunk_locked(sched, &batch);
	sched_unlock(sched);
	sched_comp_flush_unlocked(sched, &batch);

	while (more) {
		sched_comp_init(&batch);
		sched_lock(sched);
		more = sched_drain_fences_chunk_locked(sched, &batch);
		sched_wake_seq_waiters_locked(sched);
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &batch);
	}
}

#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
static void
sched_irq_worker_thread(void *param, wait_result_t wres)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)param;
	(void)wres;

	thread_set_thread_name(current_thread(), "mtk-mali-irq");

	for (;;) {
		uint32_t pending = 0u;
		bool stop = false;
		bool boost_req = false;
		bool use_idle_timer = (sched->idle_opp_delay_ns > 0ULL &&
		    sched->idle_opp_idx > sched->base_opp_idx &&
		    !sched->idle_opp_active);
		uint64_t deadline = 0ULL;
		boolean_t istate;

		if (use_idle_timer) {
			clock_interval_to_deadline(50u, NSEC_PER_MSEC, &deadline);
		}

		istate = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&sched->irq_spin);
		pending = sched->pending_irq_bits;
		sched->pending_irq_bits = 0u;
		boost_req = sched->hint_boost_pending;
		sched->hint_boost_pending = false;
		stop = sched->irq_thread_stop;
		if (pending == 0u && !boost_req && !stop) {
			if (use_idle_timer) {
				assert_wait_deadline((event_t)&sched->irq_event, THREAD_UNINT, deadline);
			} else {
				assert_wait((event_t)&sched->irq_event, THREAD_UNINT);
			}
		}
		lck_spin_unlock(&sched->irq_spin);
		ml_set_interrupts_enabled(istate);

		if (stop) {
			break;
		}
		if (pending == 0u && !boost_req) {
			wait_result_t bw = thread_block(THREAD_CONTINUE_NULL);
			if (bw == THREAD_TIMED_OUT) {
				(void)mtk_mali_sched_poll_idle_opp(sched);
			}
			continue;
		}
		if (boost_req) {
			sched_lock(sched);
			sched_do_hint_boost_locked(sched);
			sched_unlock(sched);
		}

		if ((pending & SCHED_IRQ_BIT_MMU) != 0u) {
			mtk_mali_sched_handle_mmu_irq(sched);
			gic_v3_spi_unmask(MTK_MALI_IRQ_INTID_MMU);
		}
		if ((pending & SCHED_IRQ_BIT_GPU) != 0u) {
			mtk_mali_sched_handle_gpu_irq(sched);
			gic_v3_spi_unmask(MTK_MALI_IRQ_INTID_GPU);
		}
		if ((pending & SCHED_IRQ_BIT_JOB) != 0u) {
			mtk_mali_sched_handle_job_irq(sched);
			gic_v3_spi_unmask(MTK_MALI_IRQ_INTID_JOB);
		}
	}

	sched_lock(sched);
	sched->irq_thread_exited = true;
	thread_wakeup((event_t)&sched->irq_thread_exited);
	sched_unlock(sched);

	(void)thread_terminate(current_thread());
}
#endif

void
mtk_mali_sched_dispatch_irq(void *ctx, uint32_t intid)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;

	if (sched == NULL) {
		return;
	}

#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
	{
		uint32_t bit = 0u;

		if (intid == MTK_MALI_IRQ_INTID_GPU) {
			bit = SCHED_IRQ_BIT_GPU;
		} else if (intid == MTK_MALI_IRQ_INTID_MMU) {
			bit = SCHED_IRQ_BIT_MMU;
		} else if (intid == MTK_MALI_IRQ_INTID_JOB) {
			bit = SCHED_IRQ_BIT_JOB;
		} else {
			return;
		}

		/* Level-triggered GICv3 SPI: mask at GIC until worker clears Mali *_INT_CLEAR */
		gic_v3_spi_mask(intid);
		lck_spin_lock(&sched->irq_spin);
		sched->pending_irq_bits |= bit;
		lck_spin_unlock(&sched->irq_spin);
		thread_wakeup((event_t)&sched->irq_event);
	}
#else
	if (intid == MTK_MALI_IRQ_INTID_GPU) {
		mtk_mali_sched_handle_gpu_irq(sched);
	} else if (intid == MTK_MALI_IRQ_INTID_MMU) {
		mtk_mali_sched_handle_mmu_irq(sched);
	} else if (intid == MTK_MALI_IRQ_INTID_JOB) {
		mtk_mali_sched_handle_job_irq(sched);
	}
#endif
}

/* =========================================================================
 * Fence Wait Engine (GICv3 JOB_INT IRQ + Polled Fallback)
 * ========================================================================= */

static int
sched_wait_seq_internal(struct mtk_mali_sched *sched, uint64_t target_seq, int64_t timeout_ns)
{
	uint64_t start_ns;
	uint64_t limit_ns;
	struct sched_completion_batch batch;
	int ret = MTK_PANTHOR_OK;

	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (target_seq == 0ULL) {
		return MTK_PANTHOR_OK;
	}

	if (timeout_ns < 0) {
		limit_ns = (uint64_t)sched->timeout_us * 1000ULL;
	} else {
		limit_ns = (uint64_t)timeout_ns;
	}

	start_ns = sched_now_monotonic_ns(sched);
	sched_comp_init(&batch);

	sched_lock(sched);
	for (;;) {
		uint64_t now_ns;
		uint64_t rem_ns;
		uint32_t step_us;
		bool more = false;

		if (sched_is_failed_seq_locked(sched, target_seq)) {
			ret = MTK_PANTHOR_ERR_FAULT;
			break;
		}
		if (sched_is_seq_done_locked(sched, target_seq)) {
			ret = MTK_PANTHOR_OK;
			break;
		}
		if (sched->quiescing || sched->quiesced) {
			ret = MTK_PANTHOR_ERR_IO;
			break;
		}
		if (sched->recovering) {
			sched_sleep_seq_us_locked(sched, 100u);
			continue;
		}

		/* Polled fallback: drain pending HW IRQs & scan active CSG sync counters */
		sched_process_mmu_irq_locked(sched, &batch);
		sched_process_gpu_irq_locked(sched);
		sched_process_job_irq_locked(sched, &batch);
		more = sched_drain_fences_chunk_locked(sched, &batch);

		/* Flush accrued chunk BEFORE checking exit or sleeping so completion_cb never lags */
		if (batch.count > 0u || more) {
			sched_wake_seq_waiters_locked(sched);
			sched_unlock(sched);
			sched_comp_flush_unlocked(sched, &batch);
			sched_lock(sched);
			continue;
		}

		if (sched_is_failed_seq_locked(sched, target_seq)) {
			ret = MTK_PANTHOR_ERR_FAULT;
			break;
		}
		if (sched_is_seq_done_locked(sched, target_seq)) {
			ret = MTK_PANTHOR_OK;
			break;
		}

		now_ns = sched_now_monotonic_ns(sched);
		{
			uint64_t elapsed_ns = now_ns - start_ns;
			uint64_t min_hang_ns = (uint64_t)sched->timeout_us * 1000ULL;
			uint64_t max_hang_ns = min_hang_ns * 3ULL;
			uint64_t hang_ns = (limit_ns < max_hang_ns) ? limit_ns : max_hang_ns;

			if (min_hang_ns > 0ULL && limit_ns >= min_hang_ns &&
			    elapsed_ns >= hang_ns && !sched->quiescing && !sched->quiesced &&
			    !sched->recovering && sched_is_seq_pending_locked(sched, target_seq)) {
				(void)sched_recover_gpu_locked(sched, "wait_seq_timeout", target_seq, &batch);
				ret = MTK_PANTHOR_ERR_TIMEDOUT;
				break;
			}
			if (limit_ns == 0ULL || elapsed_ns >= limit_ns) {
				ret = MTK_PANTHOR_ERR_TIMEDOUT;
				break;
			}
		}

		rem_ns = limit_ns - (now_ns - start_ns);
		step_us = (rem_ns > 100000ULL) ? 100u : (uint32_t)((rem_ns + 999ULL) / 1000ULL);
		if (step_us == 0u) {
			step_us = 1u;
		}
		sched_sleep_seq_us_locked(sched, step_us);
	}
	sched_unlock(sched);

	sched_comp_flush_unlocked(sched, &batch);
	return ret;
}

/* =========================================================================
 * struct mtk_panthor_backend_ops Implementation
 * ========================================================================= */

static bool
sched_op_is_ready(void *ctx)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	bool rdy;

	if (sched == NULL) {
		return false;
	}
	sched_lock(sched);
	rdy = sched->ready && !sched->quiescing && !sched->quiesced;
	sched_unlock(sched);
	return rdy;
}

static int
sched_op_dev_query(void *ctx, uint32_t query_type, void *out_buf, uint32_t *in_out_size)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;

	if (sched == NULL || in_out_size == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	switch (query_type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO: {
		uint32_t sz = (uint32_t)sizeof(struct drm_panthor_gpu_info);
		if (out_buf == NULL) {
			*in_out_size = sz;
			return MTK_PANTHOR_OK;
		}
		if (*in_out_size < sz) {
			return MTK_PANTHOR_ERR_INVAL;
		}
		sched_lock(sched);
		memcpy(out_buf, &sched->gpu_info, sz);
		sched_unlock(sched);
		*in_out_size = sz;
		return MTK_PANTHOR_OK;
	}

	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO: {
		struct drm_panthor_csif_info ci;
		uint32_t sz = (uint32_t)sizeof(ci);
		if (out_buf == NULL) {
			*in_out_size = sz;
			return MTK_PANTHOR_OK;
		}
		if (*in_out_size < sz) {
			return MTK_PANTHOR_ERR_INVAL;
		}
		memset(&ci, 0, sizeof(ci));
		sched_lock(sched);
		ci.csg_slot_count = sched->fw.group_num;
		ci.cs_slot_count = sched->fw.stream_num;
		ci.cs_reg_count = sched->fw.cs_reg_count;
		ci.scoreboard_slot_count = sched->fw.cs_scoreboard_count;
		ci.unpreserved_cs_reg_count = MALI_CSF_UNPRESERVED_REG_COUNT;
		sched_unlock(sched);
		memcpy(out_buf, &ci, sz);
		*in_out_size = sz;
		return MTK_PANTHOR_OK;
	}

	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO: {
		struct drm_panthor_timestamp_info ti;
		uint32_t sz = (uint32_t)sizeof(ti);
		uint32_t req_flags = 0u;
		uint64_t t0_ns = 0ULL;
		const uint32_t known_flags =
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU |
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK |
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU_OFFSET |
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT |
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_FREQ |
		    (uint32_t)DRM_PANTHOR_TIMESTAMP_DURATION;

		if (out_buf == NULL) {
			*in_out_size = sz;
			return MTK_PANTHOR_OK;
		}
		if (*in_out_size < sz) {
			return MTK_PANTHOR_ERR_INVAL;
		}
		memcpy(&ti, out_buf, sz);
		req_flags = ti.flags;
		if ((req_flags & ~known_flags) != 0u) {
			return MTK_PANTHOR_ERR_INVAL;
		}

		memset(&ti, 0, sizeof(ti));
		ti.flags = req_flags;

		sched_lock(sched);
		if (req_flags == 0u) {
			ti.timestamp_frequency = (uint64_t)sched->cntfrq_hz;
			if (!sched->quiesced) {
				ti.current_timestamp = sched_rd64_counter(sched->ops,
				    MALI_SCHED_GPU_TIMESTAMP);
				ti.timestamp_offset = mtk_mali_p2_rd64(sched->ops,
				    MALI_SCHED_GPU_TIMESTAMP_OFFSET);
				ti.cycle_count = sched_rd64_counter(sched->ops,
				    MALI_SCHED_GPU_CYCLE_COUNT);
			}
		} else {
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_FREQ) != 0u) {
				ti.timestamp_frequency = (uint64_t)sched->cntfrq_hz;
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU_OFFSET) != 0u &&
			    !sched->quiesced) {
				ti.timestamp_offset = mtk_mali_p2_rd64(sched->ops,
				    MALI_SCHED_GPU_TIMESTAMP_OFFSET);
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_DURATION) != 0u) {
				t0_ns = sched_now_monotonic_ns(sched);
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU) != 0u &&
			    !sched->quiesced) {
				ti.current_timestamp = sched_rd64_counter(sched->ops,
				    MALI_SCHED_GPU_TIMESTAMP);
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK) != 0u) {
				uint64_t cns = sched_now_monotonic_ns(sched);
				ti.cpu_timestamp_sec = cns / 1000000000ULL;
				ti.cpu_timestamp_nsec = cns % 1000000000ULL;
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT) != 0u &&
			    !sched->quiesced) {
				ti.cycle_count = sched_rd64_counter(sched->ops,
				    MALI_SCHED_GPU_CYCLE_COUNT);
			}
			if ((req_flags & (uint32_t)DRM_PANTHOR_TIMESTAMP_DURATION) != 0u) {
				uint64_t dt = sched_now_monotonic_ns(sched) - t0_ns;
				ti.duration_nsec = (dt > UINT32_MAX) ? UINT32_MAX : (uint32_t)dt;
			}
		}
		sched_unlock(sched);

		memcpy(out_buf, &ti, sz);
		*in_out_size = sz;
		return MTK_PANTHOR_OK;
	}

	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO: {
		struct drm_panthor_group_priorities_info pi;
		uint32_t sz = (uint32_t)sizeof(pi);
		if (out_buf == NULL) {
			*in_out_size = sz;
			return MTK_PANTHOR_OK;
		}
		if (*in_out_size < sz) {
			return MTK_PANTHOR_ERR_INVAL;
		}
		memset(&pi, 0, sizeof(pi));
		pi.allowed_mask =
		    (uint8_t)((1u << PANTHOR_GROUP_PRIORITY_LOW) |
		              (1u << PANTHOR_GROUP_PRIORITY_MEDIUM) |
		              (1u << PANTHOR_GROUP_PRIORITY_HIGH) |
		              (1u << PANTHOR_GROUP_PRIORITY_REALTIME));
		memcpy(out_buf, &pi, sz);
		*in_out_size = sz;
		return MTK_PANTHOR_OK;
	}

	case DRM_PANTHOR_DEV_QUERY_MMU_INFO: {
		struct drm_panthor_mmu_info mi;
		uint32_t sz = (uint32_t)sizeof(mi);
		if (out_buf == NULL) {
			*in_out_size = sz;
			return MTK_PANTHOR_OK;
		}
		if (*in_out_size < sz) {
			return MTK_PANTHOR_ERR_INVAL;
		}
		memset(&mi, 0, sizeof(mi));
		mi.page_size_bitmap = MTK_PANTHOR_GPU_PAGE_SIZE;
		memcpy(out_buf, &mi, sz);
		*in_out_size = sz;
		return MTK_PANTHOR_OK;
	}

	default:
		return MTK_PANTHOR_ERR_INVAL;
	}
}

static int
sched_op_vm_create(void *ctx, uint64_t *in_out_user_va_range, void **out_vm)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm;
	uint64_t full_va_limit;
	uint64_t max_user_va;
	uint64_t user_va;
	int rc;

	if (sched == NULL || in_out_user_va_range == NULL || out_vm == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	sched_lock(sched);
	if (sched->quiescing || sched->quiesced) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_IO;
	}

	full_va_limit = 1ULL << sched->va_bits;
	max_user_va = full_va_limit - MTK_MALI_SCHED_KERNEL_VA_RESERVE;
	user_va = *in_out_user_va_range;
	if (user_va == 0ULL) {
		user_va = (sched->va_bits >= 48u) ?
		    MTK_PANTHOR_DEFAULT_USER_VA_RANGE : (full_va_limit / 2ULL);
	}
	if ((user_va & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (user_va > max_user_va) {
		user_va = max_user_va;
	}

	vm = (struct mtk_mali_sched_vm *)mtk_mali_p2_zalloc_meta(sched->ops, sizeof(*vm));
	if (vm == NULL) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}

	vm->mmu_vm = mtk_mali_mmu_vm_create(sched->ops, false, sched->va_bits, sched->pa_bits);
	if (vm->mmu_vm == NULL) {
		mtk_mali_p2_free_meta(sched->ops, vm, sizeof(*vm));
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}

	vm->sched = sched;
	vm->user_va_range = user_va;
	vm->kernel_va_base = user_va;
	vm->va_limit = full_va_limit;
	vm->as_id = -1;

	rc = va_pool_init(&vm->k_va_pool, sched->ops,
	    vm->kernel_va_base, vm->va_limit - vm->kernel_va_base);
	if (rc != MTK_PANTHOR_OK) {
		mtk_mali_mmu_vm_destroy(vm->mmu_vm);
		mtk_mali_p2_free_meta(sched->ops, vm, sizeof(*vm));
		sched_unlock(sched);
		return rc;
	}

	vm->next = sched->vms;
	sched->vms = vm;
	sched_unlock(sched);

	*in_out_user_va_range = user_va;
	*out_vm = vm;
	return MTK_PANTHOR_OK;
}

static void
sched_op_vm_destroy(void *ctx, void *vm_handle)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm = (struct mtk_mali_sched_vm *)vm_handle;
	struct mtk_mali_sched_vm **pp;
	uint32_t i;

	if (sched == NULL || vm == NULL) {
		return;
	}

	sched_lock(sched);
	while (sched->recovering) {
		sched_sleep_seq_us_locked(sched, 100u);
	}

	/* Clean up any remaining tiler heaps / pool attached to this VM */
	for (i = 0u; i < MTK_MALI_MAX_HEAPS_PER_VM; i++) {
		if (vm->heaps[i] != NULL) {
			sched_heap_free_chunks_locked(sched, vm->heaps[i]);
			mtk_mali_p2_free_meta(sched->ops, vm->heaps[i],
			    sizeof(*vm->heaps[i]));
			vm->heaps[i] = NULL;
		}
	}
	vm->active_heaps = 0u;
	if (vm->heap_pool_kva != NULL) {
		if (vm->mmu_vm != NULL && vm->heap_pool_gpu_va != 0ULL) {
			(void)mtk_mali_mmu_vm_unmap_pages(vm->mmu_vm,
			    vm->heap_pool_gpu_va, (uint64_t)vm->heap_pool_map_size, NULL);
			va_pool_free(&vm->k_va_pool, sched->ops,
			    vm->heap_pool_gpu_va, (uint64_t)vm->heap_pool_map_size);
		}
		mtk_mali_p2_free_wired(sched->ops, vm->heap_pool_kva, vm->heap_pool_alloc_size);
		vm->heap_pool_kva = NULL;
		vm->heap_pool_gpu_va = 0ULL;
	}

	sched_vm_release_as_locked(sched, vm);

	pp = &sched->vms;
	while (*pp != NULL) {
		if (*pp == vm) {
			*pp = vm->next;
			break;
		}
		pp = &(*pp)->next;
	}

	va_pool_destroy(&vm->k_va_pool, sched->ops);
	if (vm->mmu_vm != NULL) {
		mtk_mali_mmu_vm_destroy(vm->mmu_vm);
		vm->mmu_vm = NULL;
	}
	mtk_mali_p2_free_meta(sched->ops, vm, sizeof(*vm));
	sched_unlock(sched);
}

static int
sched_op_vm_bind(void *ctx, void *vm_handle, const struct mtk_panthor_vm_bind_req *req)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm = (struct mtk_mali_sched_vm *)vm_handle;
	struct sched_completion_batch vm_batch;
	int rc = MTK_PANTHOR_OK;

	if (sched == NULL || vm == NULL || req == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	if (req->op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
		return MTK_PANTHOR_OK;
	}

	if (req->size == 0ULL ||
	    (req->va & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    (req->size & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	sched_comp_init(&vm_batch);
	sched_lock(sched);
	while (sched->recovering && !sched->quiescing && !sched->quiesced) {
		sched_sleep_seq_us_locked(sched, 100u);
	}
	if (req->va > vm->user_va_range || req->size > vm->user_va_range - req->va) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_INVAL;
	}

	if (req->op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
		bool is_sparse = (req->map_flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) != 0u;
		uint64_t page_count = req->size / MTK_MALI_GPU_PAGE_SIZE;
		uint64_t mapped = 0ULL;
		uint32_t mmu_flags = MTK_MALI_MAP_READ;
		uint64_t i;

		if (vm->unusable) {
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_FAULT;
		}
		if (sched->quiesced) {
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_IO;
		}

		if (is_sparse) {
			mmu_flags = MTK_MALI_MAP_READ | MTK_MALI_MAP_NOEXEC;
			for (i = 0ULL; i < page_count; i++) {
				int mrc = mtk_mali_mmu_vm_map_pages(vm->mmu_vm,
				    req->va + i * MTK_MALI_GPU_PAGE_SIZE,
				    sched->dummy_page_pa, MTK_MALI_GPU_PAGE_SIZE, mmu_flags);
				if (mrc != MTK_MALI_MMU_OK) {
					rc = sched_mmu_err_to_status(mrc);
					break;
				}
				mapped++;
			}
		} else {
			const struct mtk_panthor_bo_backing *bo = req->bo;
			uint64_t start_pg;

			if (bo == NULL || bo->phys_pages == NULL ||
			    (req->bo_offset & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
			    req->bo_offset > bo->size ||
			    req->size > bo->size - req->bo_offset) {
				sched_unlock(sched);
				return MTK_PANTHOR_ERR_INVAL;
			}

			if ((req->map_flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_READONLY) == 0u &&
			    !bo->read_only) {
				mmu_flags |= MTK_MALI_MAP_WRITE;
			}
			if ((req->map_flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0u) {
				mmu_flags |= MTK_MALI_MAP_NOEXEC;
			}
			if ((req->map_flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED) != 0u) {
				mmu_flags |= MTK_MALI_MAP_UNCACHED;
			}

			start_pg = req->bo_offset / MTK_MALI_GPU_PAGE_SIZE;
			if (start_pg + page_count > (uint64_t)bo->page_count) {
				sched_unlock(sched);
				return MTK_PANTHOR_ERR_INVAL;
			}

			for (i = 0ULL; i < page_count; i++) {
				uint64_t pa = bo->phys_pages[start_pg + i];
				int mrc = mtk_mali_mmu_vm_map_pages(vm->mmu_vm,
				    req->va + i * MTK_MALI_GPU_PAGE_SIZE,
				    pa, MTK_MALI_GPU_PAGE_SIZE, mmu_flags);
				if (mrc != MTK_MALI_MMU_OK) {
					rc = sched_mmu_err_to_status(mrc);
					break;
				}
				mapped++;
			}

			if (rc == MTK_PANTHOR_OK && bo->kva != NULL) {
				mtk_mali_p2_cache_flush_poc(sched->ops,
				    (const uint8_t *)bo->kva + (size_t)req->bo_offset,
				    (size_t)req->size);
			}
		}

		if (rc != MTK_PANTHOR_OK) {
			if (mapped > 0ULL) {
				(void)mtk_mali_mmu_vm_unmap_pages(vm->mmu_vm, req->va,
				    mapped * MTK_MALI_GPU_PAGE_SIZE, NULL);
			}
			sched_unlock(sched);
			return rc;
		}

		if ((req->batch_flags & MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH) != 0u) {
			sched_unlock(sched);
			return MTK_PANTHOR_OK;
		}

		/* Activate (or refresh LRU on) AS1..AS7 and perform LOCK -> FLUSH_PT -> UNLOCK */
		rc = sched_vm_ensure_as_locked(sched, vm, false, NULL);
		if (rc == MTK_PANTHOR_OK && vm->as_id >= 1) {
			int mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
			    req->va, req->size, MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
			if (mrc != MTK_MALI_MMU_OK) {
				rc = sched_mmu_err_to_status(mrc);
			}
		}
		if (rc == MTK_PANTHOR_ERR_TIMEDOUT && !sched->quiescing && !sched->quiesced) {
			if (sched_recover_gpu_locked(sched, "vm_bind_map_mmu_timeout", 0ULL, &vm_batch) == MTK_PANTHOR_OK) {
				rc = sched_vm_ensure_as_locked(sched, vm, false, NULL);
				if (rc == MTK_PANTHOR_OK && vm->as_id >= 1) {
					int mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
					    req->va, req->size, MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
					rc = sched_mmu_err_to_status(mrc);
				}
			}
		}
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &vm_batch);
		return rc;
	}

	if (req->op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
		int mrc = mtk_mali_mmu_vm_unmap_pages(vm->mmu_vm, req->va, req->size, NULL);
		if (mrc != MTK_MALI_MMU_OK) {
			sched_unlock(sched);
			return sched_mmu_err_to_status(mrc);
		}
		if ((req->batch_flags & MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH) != 0u) {
			sched_unlock(sched);
			return MTK_PANTHOR_OK;
		}
		if (vm->as_id >= 1 && !sched->quiesced) {
			mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
			    req->va, req->size, MALI_AS_CMD_FLUSH_MEM, sched->timeout_us);
			if (mrc != MTK_MALI_MMU_OK) {
				rc = sched_mmu_err_to_status(mrc);
			}
		}
		if (rc == MTK_PANTHOR_ERR_TIMEDOUT && !sched->quiescing && !sched->quiesced) {
			if (sched_recover_gpu_locked(sched, "vm_bind_unmap_mmu_timeout", 0ULL, &vm_batch) == MTK_PANTHOR_OK) {
				if (vm->as_id >= 1 && !sched->quiesced) {
					mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
					    req->va, req->size, MALI_AS_CMD_FLUSH_MEM, sched->timeout_us);
					rc = sched_mmu_err_to_status(mrc);
				} else {
					rc = MTK_PANTHOR_OK;
				}
			}
		}
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &vm_batch);
		return rc;
	}

	if (req->op_type == (uint32_t)MTK_PANTHOR_VM_BIND_OP_FLUSH_RANGE) {
		uint32_t fcmd = ((req->batch_flags & MTK_PANTHOR_VM_BIND_BATCH_FLUSH_MEM) != 0u)
		    ? MALI_AS_CMD_FLUSH_MEM : MALI_AS_CMD_FLUSH_PT;
		if (!sched->quiesced) {
			if (fcmd == MALI_AS_CMD_FLUSH_PT && !vm->unusable) {
				rc = sched_vm_ensure_as_locked(sched, vm, false, NULL);
			}
			if (rc == MTK_PANTHOR_OK && vm->as_id >= 1) {
				int mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
				    req->va, req->size, fcmd, sched->timeout_us);
				if (mrc != MTK_MALI_MMU_OK) {
					rc = sched_mmu_err_to_status(mrc);
				}
			}
			if (rc == MTK_PANTHOR_ERR_TIMEDOUT && !sched->quiescing && !sched->quiesced) {
				if (sched_recover_gpu_locked(sched, "vm_bind_batch_mmu_timeout", 0ULL, &vm_batch) == MTK_PANTHOR_OK) {
					if (fcmd == MALI_AS_CMD_FLUSH_PT && !vm->unusable) {
						rc = sched_vm_ensure_as_locked(sched, vm, false, NULL);
					}
					if (rc == MTK_PANTHOR_OK && vm->as_id >= 1 && !sched->quiesced) {
						int mrc = mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
						    req->va, req->size, fcmd, sched->timeout_us);
						rc = sched_mmu_err_to_status(mrc);
					} else if (rc == MTK_PANTHOR_ERR_TIMEDOUT) {
						rc = MTK_PANTHOR_OK;
					}
				}
			}
		}
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &vm_batch);
		return rc;
	}

	sched_unlock(sched);
	return MTK_PANTHOR_ERR_INVAL;
}

static int
sched_op_vm_get_state(void *ctx, void *vm_handle, uint32_t *out_state)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm = (struct mtk_mali_sched_vm *)vm_handle;

	if (sched == NULL || vm == NULL || out_state == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	sched_lock(sched);
	*out_state = vm->unusable ?
	    (uint32_t)DRM_PANTHOR_VM_STATE_UNUSABLE :
	    (uint32_t)DRM_PANTHOR_VM_STATE_USABLE;
	sched_unlock(sched);
	return MTK_PANTHOR_OK;
}

static int
sched_op_bo_alloc_pages(void *ctx, uint64_t size, uint32_t create_flags,
    struct mtk_panthor_bo_backing *backing)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_bo *sbo;
	uint64_t pa_limit;
	uint32_t page_count;
	uint32_t i;

	(void)create_flags;
	if (sched == NULL || backing == NULL || size == 0ULL ||
	    (size & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	page_count = (uint32_t)(size / MTK_MALI_GPU_PAGE_SIZE);
	pa_limit = 1ULL << sched->pa_bits;

	sbo = (struct mtk_mali_sched_bo *)mtk_mali_p2_zalloc_meta(sched->ops, sizeof(*sbo));
	if (sbo == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	sbo->size = size;
	sbo->page_count = page_count;

	if (backing->phys_pages != NULL) {
		/* BoardPanthor already allocated wired BO memory; validate PA_BITS & sync PoC */
		if (backing->page_count != page_count) {
			mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
			return MTK_PANTHOR_ERR_INVAL;
		}
		for (i = 0u; i < page_count; i++) {
			uint64_t pa = backing->phys_pages[i];
			if (pa == 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL || pa >= pa_limit) {
				mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
				return MTK_PANTHOR_ERR_INVAL;
			}
		}
		if (backing->kva != NULL) {
			mtk_mali_p2_cache_flush_poc(sched->ops, backing->kva, (size_t)size);
		}
	} else {
		/* Direct caller mode: allocate wired 4 KiB-granular backing pages here */
		size_t alloc_sz = mtk_mali_round_up_size((size_t)size, MTK_MALI_HOST_PAGE_SIZE);
		uint64_t *pages;
		void *kva;

		if (alloc_sz == 0u) {
			mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
			return MTK_PANTHOR_ERR_INVAL;
		}
		kva = mtk_mali_p2_alloc_wired(sched->ops, alloc_sz);
		pages = (uint64_t *)mtk_mali_p2_zalloc_meta(sched->ops,
		    (size_t)page_count * sizeof(uint64_t));
		if (kva == NULL || pages == NULL) {
			mtk_mali_p2_free_wired(sched->ops, kva, alloc_sz);
			mtk_mali_p2_free_meta(sched->ops, pages,
			    (size_t)page_count * sizeof(uint64_t));
			mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
			return MTK_PANTHOR_ERR_NOMEM;
		}
		for (i = 0u; i < page_count; i++) {
			uint64_t pa = mtk_mali_p2_virt_to_phys(sched->ops,
			    (const uint8_t *)kva + (size_t)i * MTK_MALI_GPU_PAGE_SIZE);
			if (pa == 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL || pa >= pa_limit) {
				mtk_mali_p2_free_wired(sched->ops, kva, alloc_sz);
				mtk_mali_p2_free_meta(sched->ops, pages,
				    (size_t)page_count * sizeof(uint64_t));
				mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
				return MTK_PANTHOR_ERR_INVAL;
			}
			pages[i] = pa;
		}
		mtk_mali_p2_cache_flush_poc(sched->ops, kva, (size_t)size);
		sbo->owns_wired = true;
		sbo->wired_kva = kva;
		sbo->wired_alloc_size = alloc_sz;
		sbo->owned_phys_pages = pages;
		backing->size = size;
		backing->page_count = page_count;
		backing->phys_pages = pages;
		backing->kva = kva;
	}

	if (sched->cfg.bo_register_cb != NULL && backing->kva != NULL) {
		sched->cfg.bo_register_cb(sched->cfg.cb_ctx,
		    backing->phys_pages, backing->page_count, backing->kva);
	}

	backing->backend_handle = sbo;
	return MTK_PANTHOR_OK;
}

static void
sched_op_bo_free_pages(void *ctx, struct mtk_panthor_bo_backing *backing)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_bo *sbo;

	if (sched == NULL || backing == NULL) {
		return;
	}
	sbo = (struct mtk_mali_sched_bo *)backing->backend_handle;
	if (sbo == NULL) {
		return;
	}

	if (sched->cfg.bo_unregister_cb != NULL && backing->phys_pages != NULL) {
		sched->cfg.bo_unregister_cb(sched->cfg.cb_ctx,
		    backing->phys_pages, backing->page_count);
	}

	if (sbo->owns_wired) {
		if (sbo->wired_kva != NULL) {
			mtk_mali_p2_free_wired(sched->ops, sbo->wired_kva, sbo->wired_alloc_size);
		}
		if (sbo->owned_phys_pages != NULL) {
			mtk_mali_p2_free_meta(sched->ops, sbo->owned_phys_pages,
			    (size_t)sbo->page_count * sizeof(uint64_t));
		}
		backing->phys_pages = NULL;
		backing->kva = NULL;
	}

	mtk_mali_p2_free_meta(sched->ops, sbo, sizeof(*sbo));
	backing->backend_handle = NULL;
}

static int
sched_op_bo_import_iosurface_pages(void *ctx, uint32_t surface_id, uint64_t size,
    const uint64_t *phys_pages, uint32_t page_count, bool read_only,
    struct mtk_panthor_bo_backing *backing)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_bo *sbo;
	uint64_t pa_limit;
	uint32_t i;

	if (sched == NULL || backing == NULL || phys_pages == NULL ||
	    size == 0ULL || (size & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    page_count == 0u || (uint64_t)page_count * MTK_MALI_GPU_PAGE_SIZE != size) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	pa_limit = 1ULL << sched->pa_bits;
	for (i = 0u; i < page_count; i++) {
		uint64_t pa = phys_pages[i];
		if (pa == 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL || pa >= pa_limit) {
			return MTK_PANTHOR_ERR_INVAL;
		}
	}

	sbo = (struct mtk_mali_sched_bo *)mtk_mali_p2_zalloc_meta(sched->ops, sizeof(*sbo));
	if (sbo == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	sbo->imported = true;
	sbo->read_only = read_only;
	sbo->surface_id = surface_id;
	sbo->size = size;
	sbo->page_count = page_count;

	if (backing->kva != NULL) {
		mtk_mali_p2_cache_flush_poc(sched->ops, backing->kva, (size_t)size);
	}
	if (sched->cfg.bo_register_cb != NULL && backing->kva != NULL) {
		sched->cfg.bo_register_cb(sched->cfg.cb_ctx, phys_pages, page_count, backing->kva);
	}

	backing->backend_handle = sbo;
	return MTK_PANTHOR_OK;
}

static int
sched_op_bo_sync(void *ctx, struct mtk_panthor_bo_backing *backing,
    uint32_t sync_type, uint64_t offset, uint64_t size)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;

	if (sched == NULL || backing == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (offset > backing->size || size > backing->size - offset) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (sync_type != (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH &&
	    sync_type != (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (size == 0ULL) {
		return MTK_PANTHOR_OK;
	}

	if (backing->kva != NULL) {
		if (sync_type == (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH) {
			mtk_mali_p2_cache_flush_poc(sched->ops,
			    (const uint8_t *)backing->kva + (size_t)offset, (size_t)size);
		} else {
			mtk_mali_p2_cache_flush_poc(sched->ops,
			    (const uint8_t *)backing->kva + (size_t)offset, (size_t)size);
			mtk_mali_p2_cache_inv_poc(sched->ops,
			    (const uint8_t *)backing->kva + (size_t)offset, (size_t)size);
		}
	}

	sched_lock(sched);
	sched->stats.bo_syncs++;
	sched_unlock(sched);
	return MTK_PANTHOR_OK;
}

static void
sched_group_free_resources_locked(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_group *grp)
{
	uint32_t q;

	if (grp->queues != NULL) {
		for (q = 0u; q < grp->queue_count; q++) {
			struct mtk_mali_sched_queue *sq = &grp->queues[q];

			if (sq->mcu_input_va != 0ULL) {
				if (sched->fw.mcu_vm != NULL) {
					(void)mtk_mali_mmu_vm_unmap_pages(sched->fw.mcu_vm,
					    sq->mcu_input_va, 2u * MTK_MALI_GPU_PAGE_SIZE, NULL);
					if (!sched->quiesced && sched->fw.as0_enabled) {
						(void)mtk_mali_mmu_flush_region(sched->ops, 0u,
						    sq->mcu_input_va, 2u * MTK_MALI_GPU_PAGE_SIZE,
						    MALI_AS_CMD_FLUSH_MEM, sched->timeout_us);
					}
				}
				va_pool_free(&sched->mcu_va_pool, sched->ops,
				    sq->mcu_input_va, 2u * MTK_MALI_GPU_PAGE_SIZE);
			}
			if (sq->qiface_kva != NULL) {
				mtk_mali_p2_free_wired(sched->ops, sq->qiface_kva,
				    sq->qiface_alloc_size);
			}

			if (sq->sync_gpu_va != 0ULL && grp->vm != NULL && grp->vm->mmu_vm != NULL) {
				(void)mtk_mali_mmu_vm_unmap_pages(grp->vm->mmu_vm,
				    sq->sync_gpu_va, MTK_MALI_GPU_PAGE_SIZE, NULL);
				if (grp->vm->as_id >= 1 && !sched->quiesced) {
					(void)mtk_mali_mmu_flush_region(sched->ops,
					    (uint32_t)grp->vm->as_id, sq->sync_gpu_va,
					    MTK_MALI_GPU_PAGE_SIZE, MALI_AS_CMD_FLUSH_MEM,
					    sched->timeout_us);
				}
				va_pool_free(&grp->vm->k_va_pool, sched->ops,
				    sq->sync_gpu_va, MTK_MALI_GPU_PAGE_SIZE);
			}
			if (sq->sync_kva != NULL) {
				mtk_mali_p2_free_wired(sched->ops, sq->sync_kva,
				    sq->sync_alloc_size);
			}

			if (sq->ringbuf_gpu_va != 0ULL && grp->vm != NULL && grp->vm->mmu_vm != NULL) {
				(void)mtk_mali_mmu_vm_unmap_pages(grp->vm->mmu_vm,
				    sq->ringbuf_gpu_va, (uint64_t)sq->ringbuf_size, NULL);
				if (grp->vm->as_id >= 1 && !sched->quiesced) {
					(void)mtk_mali_mmu_flush_region(sched->ops,
					    (uint32_t)grp->vm->as_id, sq->ringbuf_gpu_va,
					    (uint64_t)sq->ringbuf_size, MALI_AS_CMD_FLUSH_MEM,
					    sched->timeout_us);
				}
				va_pool_free(&grp->vm->k_va_pool, sched->ops,
				    sq->ringbuf_gpu_va, (uint64_t)sq->ringbuf_size);
			}
			if (sq->ringbuf_kva != NULL) {
				mtk_mali_p2_free_wired(sched->ops, sq->ringbuf_kva,
				    sq->ringbuf_alloc_size);
			}
		}
		mtk_mali_p2_free_meta(sched->ops, grp->queues,
		    (size_t)grp->queue_count * sizeof(*grp->queues));
		grp->queues = NULL;
	}

	if (grp->suspend_mcu_va != 0ULL) {
		if (sched->fw.mcu_vm != NULL) {
			(void)mtk_mali_mmu_vm_unmap_pages(sched->fw.mcu_vm,
			    grp->suspend_mcu_va, (uint64_t)grp->suspend_map_size, NULL);
			if (!sched->quiesced && sched->fw.as0_enabled) {
				(void)mtk_mali_mmu_flush_region(sched->ops, 0u,
				    grp->suspend_mcu_va, (uint64_t)grp->suspend_map_size,
				    MALI_AS_CMD_FLUSH_MEM, sched->timeout_us);
			}
		}
		va_pool_free(&sched->mcu_va_pool, sched->ops,
		    grp->suspend_mcu_va, (uint64_t)grp->suspend_map_size);
	}
	if (grp->suspend_kva != NULL) {
		mtk_mali_p2_free_wired(sched->ops, grp->suspend_kva, grp->suspend_alloc_size);
		grp->suspend_kva = NULL;
	}
}

static int
sched_op_group_create(void *ctx, const struct mtk_panthor_group_create_req *req,
    void **out_group)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm;
	struct mtk_mali_sched_group *grp;
	uint64_t sh_present;
	uint64_t til_present;
	uint32_t suspend_sz;
	uint32_t q;
	int rc = MTK_PANTHOR_OK;

	if (sched == NULL || req == NULL || out_group == NULL ||
	    req->vm_backend == NULL || req->queues == NULL || req->queue_count == 0u) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	vm = (struct mtk_mali_sched_vm *)req->vm_backend;

	sched_lock(sched);
	if (sched->quiescing || sched->quiesced || !sched->fw.mcu_booted) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_IO;
	}
	if (vm->unusable) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_FAULT;
	}
	if (req->queue_count > sched->fw.stream_num ||
	    req->priority > (uint8_t)PANTHOR_GROUP_PRIORITY_REALTIME) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_INVAL;
	}

	sh_present = sched->gpu_info.shader_present;
	til_present = sched->gpu_info.tiler_present != 0ULL ? sched->gpu_info.tiler_present : 1ULL;

	if ((req->compute_core_mask & ~sh_present) != 0ULL ||
	    (req->fragment_core_mask & ~sh_present) != 0ULL ||
	    (req->tiler_core_mask & ~til_present) != 0ULL) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_INVAL;
	}

	grp = (struct mtk_mali_sched_group *)mtk_mali_p2_zalloc_meta(sched->ops, sizeof(*grp));
	if (grp == NULL) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}
	grp->queues = (struct mtk_mali_sched_queue *)mtk_mali_p2_zalloc_meta(sched->ops,
	    (size_t)req->queue_count * sizeof(*grp->queues));
	if (grp->queues == NULL) {
		mtk_mali_p2_free_meta(sched->ops, grp, sizeof(*grp));
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}

	grp->sched = sched;
	grp->vm = vm;
	grp->queue_count = req->queue_count;
	grp->priority = req->priority;
	grp->compute_core_mask = (req->compute_core_mask != 0ULL) ? req->compute_core_mask : sh_present;
	grp->fragment_core_mask = (req->fragment_core_mask != 0ULL) ? req->fragment_core_mask : sh_present;
	grp->tiler_core_mask = (req->tiler_core_mask != 0ULL) ? req->tiler_core_mask : til_present;
	grp->max_compute_cores = (req->max_compute_cores != 0u) ?
	    req->max_compute_cores : (uint8_t)sched_popcount64(grp->compute_core_mask);
	grp->max_fragment_cores = (req->max_fragment_cores != 0u) ?
	    req->max_fragment_cores : (uint8_t)sched_popcount64(grp->fragment_core_mask);
	grp->max_tiler_cores = (req->max_tiler_cores != 0u) ?
	    req->max_tiler_cores : (uint8_t)sched_popcount64(grp->tiler_core_mask);
	grp->csg_slot = -1;
	grp->hw_state = GROUP_HW_CREATED;
	grp->owner_pid = req->owner_pid;
	memcpy(grp->owner_name, req->owner_name, sizeof(grp->owner_name));
	grp->owner_name[sizeof(grp->owner_name) - 1] = '\0';

	/* Optional CSG suspend buffer mapped in MCU AS0 */
	suspend_sz = sched->fw.groups[0].control->suspend_size;
	if (suspend_sz > 0u) {
		uint32_t map_sz = (uint32_t)mtk_mali_round_up_size(suspend_sz, MTK_MALI_GPU_PAGE_SIZE);
		size_t alloc_sz = mtk_mali_round_up_size(map_sz, MTK_MALI_HOST_PAGE_SIZE);
		void *skva;
		uint64_t sva;
		int mrc;

		skva = mtk_mali_p2_alloc_wired(sched->ops, alloc_sz);
		if (skva == NULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		memset(skva, 0, alloc_sz);
		mtk_mali_p2_cache_flush_poc(sched->ops, skva, map_sz);

		sva = va_pool_alloc(&sched->mcu_va_pool, sched->ops,
		    (uint64_t)map_sz, MTK_MALI_GPU_PAGE_SIZE);
		if (sva == 0ULL) {
			mtk_mali_p2_free_wired(sched->ops, skva, alloc_sz);
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		mrc = mtk_mali_mmu_vm_map_kva(sched->fw.mcu_vm, sva, skva, (uint64_t)map_sz,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC);
		if (mrc != MTK_MALI_MMU_OK) {
			va_pool_free(&sched->mcu_va_pool, sched->ops, sva, (uint64_t)map_sz);
			mtk_mali_p2_free_wired(sched->ops, skva, alloc_sz);
			rc = sched_mmu_err_to_status(mrc);
			goto fail;
		}
		(void)mtk_mali_mmu_flush_region(sched->ops, 0u, sva, (uint64_t)map_sz,
		    MALI_AS_CMD_FLUSH_PT, sched->timeout_us);

		grp->suspend_kva = skva;
		grp->suspend_alloc_size = alloc_sz;
		grp->suspend_map_size = map_sz;
		grp->suspend_mcu_va = sva;
	}

	/* Allocate per-queue ringbuffer, sync page (User VM), and input/output interface (MCU AS0) */
	for (q = 0u; q < req->queue_count; q++) {
		struct mtk_mali_sched_queue *sq = &grp->queues[q];
		uint32_t rb_size = req->queues[q].ringbuf_size;
		size_t rb_alloc;
		int mrc;

		if (rb_size == 0u) {
			rb_size = MTK_MALI_SCHED_RINGBUF_DEFAULT;
		}
		if (rb_size < MTK_MALI_SCHED_RINGBUF_DEFAULT ||
		    rb_size > MTK_MALI_SCHED_RINGBUF_MAX ||
		    !sched_is_pow2_u32(rb_size)) {
			rc = MTK_PANTHOR_ERR_INVAL;
			goto fail;
		}

		sq->index = q;
		sq->priority = req->queues[q].priority;
		sq->ringbuf_size = rb_size;

		/* 1. Ringbuffer in User VM */
		rb_alloc = mtk_mali_round_up_size((size_t)rb_size, MTK_MALI_HOST_PAGE_SIZE);
		sq->ringbuf_kva = mtk_mali_p2_alloc_wired(sched->ops, rb_alloc);
		if (sq->ringbuf_kva == NULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		sq->ringbuf_alloc_size = rb_alloc;
		memset(sq->ringbuf_kva, 0, rb_alloc);
		mtk_mali_p2_cache_flush_poc(sched->ops, sq->ringbuf_kva, rb_size);

		sq->ringbuf_gpu_va = va_pool_alloc(&vm->k_va_pool, sched->ops,
		    (uint64_t)rb_size, MTK_MALI_GPU_PAGE_SIZE);
		if (sq->ringbuf_gpu_va == 0ULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		mrc = mtk_mali_mmu_vm_map_kva(vm->mmu_vm, sq->ringbuf_gpu_va, sq->ringbuf_kva,
		    (uint64_t)rb_size,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_NOEXEC | MTK_MALI_MAP_UNCACHED);
		if (mrc != MTK_MALI_MMU_OK) {
			va_pool_free(&vm->k_va_pool, sched->ops, sq->ringbuf_gpu_va, (uint64_t)rb_size);
			sq->ringbuf_gpu_va = 0ULL;
			rc = sched_mmu_err_to_status(mrc);
			goto fail;
		}

		/* 2. Per-queue 4 KiB kernel sync page in User VM */
		sq->sync_alloc_size = MTK_MALI_HOST_PAGE_SIZE;
		sq->sync_kva = mtk_mali_p2_alloc_wired(sched->ops, sq->sync_alloc_size);
		if (sq->sync_kva == NULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		memset(sq->sync_kva, 0, sq->sync_alloc_size);
		mtk_mali_plain_wr64((volatile uint64_t *)sq->sync_kva, 0ULL);
		mtk_mali_p2_cache_flush_poc(sched->ops, sq->sync_kva, MTK_MALI_GPU_PAGE_SIZE);

		sq->sync_gpu_va = va_pool_alloc(&vm->k_va_pool, sched->ops,
		    MTK_MALI_GPU_PAGE_SIZE, MTK_MALI_GPU_PAGE_SIZE);
		if (sq->sync_gpu_va == 0ULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		mrc = mtk_mali_mmu_vm_map_kva(vm->mmu_vm, sq->sync_gpu_va, sq->sync_kva,
		    MTK_MALI_GPU_PAGE_SIZE,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC |
		    MTK_MALI_MAP_UNCACHED);
		if (mrc != MTK_MALI_MMU_OK) {
			va_pool_free(&vm->k_va_pool, sched->ops, sq->sync_gpu_va,
			    MTK_MALI_GPU_PAGE_SIZE);
			sq->sync_gpu_va = 0ULL;
			rc = sched_mmu_err_to_status(mrc);
			goto fail;
		}

		if (vm->as_id >= 1) {
			(void)mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
			    sq->ringbuf_gpu_va, (uint64_t)rb_size,
			    MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
			(void)mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
			    sq->sync_gpu_va, MTK_MALI_GPU_PAGE_SIZE,
			    MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
		}

		/* 3. Per-queue kcs_input / kcs_output interface pages in MCU AS0 */
		sq->qiface_alloc_size = MTK_MALI_HOST_PAGE_SIZE;
		sq->qiface_kva = mtk_mali_p2_alloc_wired(sched->ops, sq->qiface_alloc_size);
		if (sq->qiface_kva == NULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		memset(sq->qiface_kva, 0, sq->qiface_alloc_size);
		mtk_mali_p2_cache_flush_poc(sched->ops, sq->qiface_kva,
		    2u * MTK_MALI_GPU_PAGE_SIZE);

		sq->mcu_input_va = va_pool_alloc(&sched->mcu_va_pool, sched->ops,
		    2u * MTK_MALI_GPU_PAGE_SIZE, MTK_MALI_GPU_PAGE_SIZE);
		if (sq->mcu_input_va == 0ULL) {
			rc = MTK_PANTHOR_ERR_NOMEM;
			goto fail;
		}
		sq->mcu_output_va = sq->mcu_input_va + MTK_MALI_GPU_PAGE_SIZE;

		mrc = mtk_mali_mmu_vm_map_kva(sched->fw.mcu_vm, sq->mcu_input_va, sq->qiface_kva,
		    2u * MTK_MALI_GPU_PAGE_SIZE,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC |
		    MTK_MALI_MAP_UNCACHED);
		if (mrc != MTK_MALI_MMU_OK) {
			va_pool_free(&sched->mcu_va_pool, sched->ops,
			    sq->mcu_input_va, 2u * MTK_MALI_GPU_PAGE_SIZE);
			sq->mcu_input_va = 0ULL;
			sq->mcu_output_va = 0ULL;
			rc = sched_mmu_err_to_status(mrc);
			goto fail;
		}
		(void)mtk_mali_mmu_flush_region(sched->ops, 0u, sq->mcu_input_va,
		    2u * MTK_MALI_GPU_PAGE_SIZE, MALI_AS_CMD_FLUSH_PT, sched->timeout_us);

		sq->kcs_input = (struct mtk_mali_fw_ringbuf_input *)sq->qiface_kva;
		sq->kcs_output = (const struct mtk_mali_fw_ringbuf_output *)(
		    (const uint8_t *)sq->qiface_kva + MTK_MALI_GPU_PAGE_SIZE);
	}

	grp->next = sched->groups;
	sched->groups = grp;
	sched_unlock(sched);

	*out_group = grp;
	return MTK_PANTHOR_OK;

fail:
	sched_group_free_resources_locked(sched, grp);
	mtk_mali_p2_free_meta(sched->ops, grp, sizeof(*grp));
	sched_unlock(sched);
	return rc;
}

static void
sched_op_group_destroy(void *ctx, void *group_handle)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_group *grp = (struct mtk_mali_sched_group *)group_handle;
	struct mtk_mali_sched_group **pp;
	struct sched_completion_batch batch;

	if (sched == NULL || grp == NULL) {
		return;
	}

	sched_comp_init(&batch);
	sched_lock(sched);
	while (sched->recovering) {
		sched_sleep_seq_us_locked(sched, 100u);
	}
	grp->destroyed = true;

	if (grp->csg_slot >= 0) {
		(void)sched_csg_terminate_slot_locked(sched, (uint32_t)grp->csg_slot);
	}

	/* Unlink grp before any chunk-flush unlock so no IRQ/waiter can touch it */
	pp = &sched->groups;
	while (*pp != NULL) {
		if (*pp == grp) {
			*pp = grp->next;
			break;
		}
		pp = &(*pp)->next;
	}

	while (sched_abort_group_fences_locked(sched, grp, MTK_PANTHOR_ERR_IO, &batch)) {
		sched_wake_seq_waiters_locked(sched);
		sched_unlock(sched);
		sched_comp_flush_unlocked(sched, &batch);
		sched_comp_init(&batch);
		sched_lock(sched);
	}
	sched_wake_seq_waiters_locked(sched);

	sched_group_free_resources_locked(sched, grp);
	mtk_mali_p2_free_meta(sched->ops, grp, sizeof(*grp));
	sched_unlock(sched);

	sched_comp_flush_unlocked(sched, &batch);
}

static void
sched_emit_job_packet(const struct mtk_mali_sched *sched,
    const struct mtk_mali_sched_queue *sq,
    const struct drm_panthor_queue_submit *sub,
    uint32_t latest_flush, uint64_t insns[MTK_MALI_SCHED_JOB_INSNS])
{
	uint8_t base_reg = (sched->fw.cs_reg_count >= MALI_CSF_UNPRESERVED_REG_COUNT) ?
	    (uint8_t)(sched->fw.cs_reg_count - MALI_CSF_UNPRESERVED_REG_COUNT) : 92u;
	uint8_t addr_reg = base_reg;
	uint8_t val_reg = (uint8_t)(base_reg + 2u);
	uint16_t waitall_mask = (sched->fw.cs_scoreboard_count > 0u &&
	    sched->fw.cs_scoreboard_count <= 16u) ?
	    (uint16_t)((1u << sched->fw.cs_scoreboard_count) - 1u) : 0x00FFu;
	uint32_t idx = 0u;

	memset(insns, 0, sizeof(uint64_t) * MTK_MALI_SCHED_JOB_INSNS);

	/* Valhall Arch 10/11 CSF job sequence with unconditional post-CALL cache flush to PoC */
	insns[idx++] = mtk_mali_csf_insn_move32(val_reg, latest_flush);
	insns[idx++] = mtk_mali_csf_insn_flush_cache2(val_reg, 0u, 0u,
	    MALI_SCHED_CSF_FLUSH_CLEAN_INV_ALL);
	insns[idx++] = mtk_mali_csf_insn_move48(addr_reg, sub->stream_addr);
	insns[idx++] = mtk_mali_csf_insn_move32(val_reg, sub->stream_size);
	insns[idx++] = mtk_mali_csf_insn_wait((uint16_t)(1u << 0));
	insns[idx++] = mtk_mali_csf_insn_call(addr_reg, val_reg);
	insns[idx++] = mtk_mali_csf_insn_wait(waitall_mask);
	insns[idx++] = mtk_mali_csf_insn_move32(val_reg, 0u);
	insns[idx++] = mtk_mali_csf_insn_flush_cache2(val_reg, 0u, 0u,
	    MALI_SCHED_CSF_FLUSH_CLEAN_INV_ALL);
	insns[idx++] = mtk_mali_csf_insn_wait((uint16_t)(1u << 0));
	insns[idx++] = mtk_mali_csf_insn_move48(addr_reg, sq->sync_gpu_va);
	insns[idx++] = mtk_mali_csf_insn_move48(val_reg, 1ULL);
	insns[idx++] = mtk_mali_csf_insn_sync_add64(addr_reg, val_reg, 0u, 0u, 0u, true);
	insns[idx++] = mtk_mali_csf_insn_error_barrier();

	/* Remaining instructions [14..15] stay NOP (0ULL) for 128 B = 2-cacheline alignment */
	(void)idx;
}

static inline uint64_t
sched_alloc_seq_locked(struct mtk_mali_sched *sched)
{
	uint64_t seq = ++sched->next_seq;
	uint32_t low = (uint32_t)(seq & 0xFFFFFFFFULL);
	if (low == 0u || low == 0xFFFFFFFFu) {
		seq = ++sched->next_seq;
		if ((uint32_t)(seq & 0xFFFFFFFFULL) == 0u) {
			seq = ++sched->next_seq;
		}
	}
	return seq;
}

static int
sched_op_group_submit(void *ctx, const struct mtk_panthor_group_submit_req *req)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_group *grp;
	struct sched_completion_batch batch;
	uint16_t need_jobs[MALI_CSF_MAX_CS_PER_CSG];
	uint16_t need_fences[MALI_CSF_MAX_CS_PER_CSG];
	uint32_t touched_mask = 0u;
	uint64_t sub_seqs_inline[16];
	uint64_t *sub_seqs = sub_seqs_inline;
	bool sub_seqs_heap = false;
	uint64_t last_seq = 0ULL;
	uint32_t doorbell_id = 0u;
	bool rang_hw = false;
	bool async_mode = false;
	uint32_t i;
	int rc;

	if (sched == NULL || req == NULL || req->group_backend == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (req->out_blocking_seq != NULL) {
		*req->out_blocking_seq = 0ULL;
	}
	if (req->submit_count == 0u) {
		if (req->out_seq != NULL) {
			*req->out_seq = 0ULL;
		}
		return MTK_PANTHOR_OK;
	}
	if (req->submits == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	if (req->submit_count > 16u) {
		sub_seqs = (uint64_t *)mtk_mali_p2_zalloc_meta(sched->ops,
		    (size_t)req->submit_count * sizeof(uint64_t));
		if (sub_seqs == NULL) {
			return MTK_PANTHOR_ERR_NOMEM;
		}
		sub_seqs_heap = true;
	}

	grp = (struct mtk_mali_sched_group *)req->group_backend;
	sched_comp_init(&batch);

	sched_lock(sched);
	while (sched->recovering && !sched->quiescing && !sched->quiesced) {
		sched_sleep_seq_us_locked(sched, 100u);
	}
	if (!sched->ready || sched->quiescing || sched->quiesced || !sched->fw.mcu_booted) {
		sched_unlock(sched);
		rc = MTK_PANTHOR_ERR_IO;
		goto cleanup;
	}

	/* Thermal watchdog gate (< 80 C), throttled to ~100ms on hardware */
	rc = sched_check_thermal_throttled_locked(sched);
	if (rc != MTK_PANTHOR_OK) {
		sched_unlock(sched);
		goto cleanup;
	}

	if (grp->destroyed || grp->vm == NULL || grp->vm->unusable ||
	    (grp->state_flags & ((uint32_t)DRM_PANTHOR_GROUP_STATE_TIMEDOUT |
	                         (uint32_t)DRM_PANTHOR_GROUP_STATE_FATAL_FAULT)) != 0u) {
		sched_unlock(sched);
		rc = MTK_PANTHOR_ERR_FAULT;
		goto cleanup;
	}

	/* Validate all queue submits & tally required ring/fence capacity upfront */
	memset(need_jobs, 0, sizeof(need_jobs));
	memset(need_fences, 0, sizeof(need_fences));
	for (i = 0u; i < req->submit_count; i++) {
		const struct drm_panthor_queue_submit *sub = &req->submits[i];
		if (sub->queue_index >= grp->queue_count ||
		    sub->queue_index >= MALI_CSF_MAX_CS_PER_CSG) {
			sched_unlock(sched);
			rc = MTK_PANTHOR_ERR_INVAL;
			goto cleanup;
		}
		if (sub->stream_size == 0u) {
			if (sub->stream_addr != 0ULL) {
				sched_unlock(sched);
				rc = MTK_PANTHOR_ERR_INVAL;
				goto cleanup;
			}
		} else {
			if ((sub->stream_size & 7u) != 0u ||
			    (sub->stream_addr & 63ULL) != 0ULL ||
			    sub->stream_addr > grp->vm->user_va_range ||
			    (uint64_t)sub->stream_size > grp->vm->user_va_range - sub->stream_addr) {
				sched_unlock(sched);
				rc = MTK_PANTHOR_ERR_INVAL;
				goto cleanup;
			}
			need_jobs[sub->queue_index]++;
		}
		need_fences[sub->queue_index]++;
		touched_mask |= (1u << sub->queue_index);
	}

	/* Ensure group is active on a hardware CSG slot & its VM is pinned in AS1..AS7 */
	rc = sched_group_schedule_locked(sched, grp);
	if (rc != MTK_PANTHOR_OK) {
		sched_unlock(sched);
		goto cleanup;
	}

	/*
	 * Hazard 7: Check capacity for every touched queue BEFORE mutating any ring.
	 * If full, retire any completed fences first; if still full, return BUSY
	 * along with oldest pending blocking_seq so BoardPanthor can unlock-wait-retry.
	 */
	{
		bool retired_once = false;
		for (;;) {
			bool need_space = false;
			uint64_t bseq = 0ULL;
			uint32_t q;

			for (q = 0u; q < grp->queue_count; q++) {
				struct mtk_mali_sched_queue *sq = &grp->queues[q];
				uint64_t req_bytes;
				if ((touched_mask & (1u << q)) == 0u) {
					continue;
				}
				mtk_mali_p2_cache_inv_poc(sched->ops, sq->kcs_output, sizeof(*sq->kcs_output));
				sq->extract = mtk_mali_plain_rd64(&sq->kcs_output->extract);
				req_bytes = (uint64_t)need_jobs[q] * MTK_MALI_SCHED_JOB_BYTES;
				if (sq->pending_count + (uint32_t)need_fences[q] > MTK_MALI_SCHED_MAX_PENDING_FENCES ||
				    (sq->insert - sq->extract) + req_bytes > (uint64_t)sq->ringbuf_size) {
					need_space = true;
					if (sq->pending_count > 0u) {
						uint64_t hseq = sq->pending[sq->pending_head].seq;
						if (bseq == 0ULL || hseq < bseq) {
							bseq = hseq;
						}
					}
				}
			}
			if (!need_space) {
				break;
			}
			if (!retired_once) {
				bool more_ret = sched_retire_group_fences_locked(sched, grp, &batch);
				retired_once = !more_ret;
				if (more_ret) {
					sched_wake_seq_waiters_locked(sched);
					sched_unlock(sched);
					sched_comp_flush_unlocked(sched, &batch);
					sched_comp_init(&batch);
					sched_lock(sched);
					if (grp->destroyed || sched->quiescing || sched->quiesced) {
						sched_unlock(sched);
						rc = MTK_PANTHOR_ERR_IO;
						goto cleanup;
					}
				}
				continue;
			}
			sched_unlock(sched);
			sched_comp_flush_unlocked(sched, &batch);
			if (req->out_blocking_seq != NULL) {
				*req->out_blocking_seq = bseq;
			}
			rc = MTK_PANTHOR_ERR_BUSY;
			goto cleanup;
		}
	}

	doorbell_id = (uint32_t)grp->csg_slot + 1u;

	/*
	 * Stage job packets into ringbuf & allocate seqs BEFORE exposing kcs_input->insert
	 * to hardware so pre_doorbell_cb can register syncobj completion hooks race-free.
	 */
	for (i = 0u; i < req->submit_count; i++) {
		const struct drm_panthor_queue_submit *sub = &req->submits[i];
		struct mtk_mali_sched_queue *sq = &grp->queues[sub->queue_index];
		uint64_t seq;

		seq = sched_alloc_seq_locked(sched);
		sched->stats.last_submitted_seq = seq;
		sub_seqs[i] = seq;
		last_seq = seq;

		if (sub->stream_size == 0u) {
			/*
			 * Hazard 5: Queue sync-only submits in FIFO order behind pending work!
			 * If queue is idle, retire immediately via completion batch.
			 */
			if (sq->pending_count > 0u) {
				sq->pending[sq->pending_tail].seq = seq;
				sq->pending[sq->pending_tail].target_sync = sq->expected_sync;
				sq->pending[sq->pending_tail].is_sync_only = true;
				sq->pending_tail = (sq->pending_tail + 1u) % MTK_MALI_SCHED_MAX_PENDING_FENCES;
				sq->pending_count++;
			} else {
				sched_comp_push(sched, &batch, seq, MTK_PANTHOR_OK);
			}
			continue;
		}

		{
			uint64_t insns[MTK_MALI_SCHED_JOB_INSNS];
			uint32_t latest_flush = sub->latest_flush;
			uint32_t ring_off = (uint32_t)(sq->insert & ((uint64_t)sq->ringbuf_size - 1ULL));
			uint8_t *dst = (uint8_t *)sq->ringbuf_kva + ring_off;

			if (latest_flush == 0u) {
				latest_flush = mtk_mali_p2_rd32(sched->ops,
				    MALI_CSF_GPU_LATEST_FLUSH_ID);
			}

			sched_emit_job_packet(sched, sq, sub, latest_flush, insns);
			memcpy(dst, insns, sizeof(insns));
			mtk_mali_dsb_sy();
			mtk_mali_p2_cache_flush_poc(sched->ops, dst, sizeof(insns));

			sq->expected_sync++;
			sq->pending[sq->pending_tail].seq = seq;
			sq->pending[sq->pending_tail].target_sync = sq->expected_sync;
			sq->pending[sq->pending_tail].is_sync_only = false;
			sq->pending_tail = (sq->pending_tail + 1u) % MTK_MALI_SCHED_MAX_PENDING_FENCES;
			sq->pending_count++;

			sq->insert += MTK_MALI_SCHED_JOB_BYTES;
			sched->stats.jobs_submitted++;
			rang_hw = true;
		}
	}

	/*
	 * Hazard 6: Register pending completion hooks BEFORE exposing kcs_input->insert
	 * and BEFORE ringing hardware doorbell so an instant IRQ can never beat registration.
	 */
	if (req->pre_doorbell_cb != NULL) {
		req->pre_doorbell_cb(req->pre_doorbell_ctx, last_seq, sub_seqs,
		    req->submit_count, rang_hw);
	}

	/* Run 9A: boost back to base OPP immediately before ringing hardware doorbell */
	if (rang_hw) {
		bool woke_from_idle = false;
		sched->last_idle_ns = 0ULL;
		if (sched->idle_opp_active || sched->active_opp_idx > sched->base_opp_idx) {
			if (sched_apply_opp_locked(sched, sched->base_opp_idx) == MTK_PANTHOR_OK) {
				woke_from_idle = sched->idle_opp_active;
				sched->idle_opp_active = false;
				sched->stats.opp_boosts++;
			}
		}
		if (woke_from_idle) {
			sched_wake_irq_worker(sched);
		}
	}

	/* Commit updated ring insert pointers to kcs_input PoC */
	if (rang_hw) {
		uint32_t q;
		for (q = 0u; q < grp->queue_count; q++) {
			struct mtk_mali_sched_queue *sq = &grp->queues[q];
			if (need_jobs[q] == 0u) {
				continue;
			}
			mtk_mali_plain_wr64(&sq->kcs_input->extract, sq->extract);
			mtk_mali_plain_wr64(&sq->kcs_input->insert, sq->insert);
			mtk_mali_dsb_sy();
			mtk_mali_p2_cache_flush_poc(sched->ops, sq->kcs_input, sizeof(*sq->kcs_input));
		}
	}

	sched_update_completed_watermark_locked(sched);
	async_mode = sched->cfg.async_submit;
	sched_unlock(sched);

	sched_comp_flush_unlocked(sched, &batch);

	if (req->out_seq != NULL) {
		*req->out_seq = last_seq;
	}

	/* Ring CSF hardware doorbell outside sched->mtx so IRQ handlers never deadlock */
	if (rang_hw) {
		mtk_mali_fw_ring_doorbell(sched->ops, doorbell_id);
		if (!async_mode && last_seq != 0ULL) {
			rc = sched_wait_seq_internal(sched, last_seq, -1);
			goto cleanup;
		}
	}

	rc = MTK_PANTHOR_OK;
cleanup:
	if (sub_seqs_heap && sub_seqs != NULL) {
		mtk_mali_p2_free_meta(sched->ops, sub_seqs,
		    (size_t)req->submit_count * sizeof(uint64_t));
	}
	return rc;
}

static int
sched_op_group_get_state(void *ctx, void *group_handle,
    uint32_t *out_state, uint32_t *out_fatal_queues)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_group *grp = (struct mtk_mali_sched_group *)group_handle;

	if (sched == NULL || grp == NULL || out_state == NULL || out_fatal_queues == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	sched_lock(sched);
	*out_state = grp->state_flags;
	*out_fatal_queues = grp->fatal_queues;
	sched_unlock(sched);
	return MTK_PANTHOR_OK;
}

static int
sched_op_tiler_heap_create(void *ctx, const struct mtk_panthor_tiler_heap_req *req,
    void **out_heap)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_vm *vm;
	struct mtk_mali_sched_tiler_heap *heap;
	uint32_t slot = MTK_MALI_MAX_HEAPS_PER_VM;
	uint32_t i;
	int rc;

	if (sched == NULL || req == NULL || out_heap == NULL ||
	    req->vm_backend == NULL ||
	    req->out_ctx_gpu_va == NULL || req->out_first_chunk_gpu_va == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	if (req->initial_chunk_count == 0u ||
	    req->max_chunks < req->initial_chunk_count ||
	    req->chunk_size < MTK_MALI_HEAP_CHUNK_MIN ||
	    req->chunk_size > MTK_MALI_HEAP_CHUNK_MAX ||
	    (req->chunk_size & (MTK_MALI_GPU_PAGE_SIZE - 1u)) != 0u) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	vm = (struct mtk_mali_sched_vm *)req->vm_backend;

	sched_lock(sched);
	if (sched->quiescing || sched->quiesced || vm->unusable) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_FAULT;
	}

	/* Lazily allocate per-VM heap context pool BO (32 B aligned to GPU L2 cache line) */
	if (vm->heap_pool_kva == NULL) {
		uint32_t line_sz = MALI_SCHED_GPU_L2_LINE_SIZE(sched->gpu_info.l2_features);
		uint32_t stride;
		uint32_t map_sz;
		size_t alloc_sz;
		void *pkva;
		uint64_t pva;
		int mrc;

		if (line_sz < MTK_MALI_HEAP_CONTEXT_SIZE || line_sz > 256u) {
			line_sz = 64u;
		}
		stride = (uint32_t)mtk_mali_round_up_size(MTK_MALI_HEAP_CONTEXT_SIZE, line_sz);
		map_sz = (uint32_t)mtk_mali_round_up_size(
		    (size_t)MTK_MALI_MAX_HEAPS_PER_VM * (size_t)stride, MTK_MALI_GPU_PAGE_SIZE);
		alloc_sz = mtk_mali_round_up_size(map_sz, MTK_MALI_HOST_PAGE_SIZE);

		pkva = mtk_mali_p2_alloc_wired(sched->ops, alloc_sz);
		if (pkva == NULL) {
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_NOMEM;
		}
		memset(pkva, 0, alloc_sz);
		mtk_mali_p2_cache_flush_poc(sched->ops, pkva, map_sz);

		pva = va_pool_alloc(&vm->k_va_pool, sched->ops,
		    (uint64_t)map_sz, MTK_MALI_GPU_PAGE_SIZE);
		if (pva == 0ULL) {
			mtk_mali_p2_free_wired(sched->ops, pkva, alloc_sz);
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_NOMEM;
		}

		mrc = mtk_mali_mmu_vm_map_kva(vm->mmu_vm, pva, pkva, (uint64_t)map_sz,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC);
		if (mrc != MTK_MALI_MMU_OK) {
			va_pool_free(&vm->k_va_pool, sched->ops, pva, (uint64_t)map_sz);
			mtk_mali_p2_free_wired(sched->ops, pkva, alloc_sz);
			sched_unlock(sched);
			return sched_mmu_err_to_status(mrc);
		}
		if (vm->as_id >= 1) {
			(void)mtk_mali_mmu_flush_region(sched->ops, (uint32_t)vm->as_id,
			    pva, (uint64_t)map_sz, MALI_AS_CMD_FLUSH_PT, sched->timeout_us);
		}

		vm->heap_pool_kva = pkva;
		vm->heap_pool_alloc_size = alloc_sz;
		vm->heap_pool_gpu_va = pva;
		vm->heap_pool_map_size = map_sz;
		vm->heap_ctx_stride = stride;
	}

	for (i = 0u; i < MTK_MALI_MAX_HEAPS_PER_VM; i++) {
		if (vm->heaps[i] == NULL) {
			slot = i;
			break;
		}
	}
	if (slot >= MTK_MALI_MAX_HEAPS_PER_VM) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}

	heap = (struct mtk_mali_sched_tiler_heap *)mtk_mali_p2_zalloc_meta(
	    sched->ops, sizeof(*heap));
	if (heap == NULL) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_NOMEM;
	}

	heap->vm = vm;
	heap->slot_id = slot;
	heap->chunk_size = req->chunk_size;
	heap->max_chunks = req->max_chunks;
	heap->target_in_flight = (req->target_in_flight > 0u) ? req->target_in_flight : 1u;
	heap->ctx_gpu_va = vm->heap_pool_gpu_va + ((uint64_t)slot * (uint64_t)vm->heap_ctx_stride);

	/* Zero heap context descriptor & PoC flush */
	{
		uint8_t *ctx_kva = (uint8_t *)vm->heap_pool_kva +
		    ((size_t)slot * (size_t)vm->heap_ctx_stride);
		memset(ctx_kva, 0, vm->heap_ctx_stride);
		mtk_mali_dsb_sy();
		mtk_mali_p2_cache_flush_poc(sched->ops, ctx_kva, vm->heap_ctx_stride);
	}

	/* Allocate initial linked chunk pool */
	for (i = 0u; i < req->initial_chunk_count; i++) {
		rc = sched_heap_alloc_chunk_locked(sched, heap, true, NULL);
		if (rc != MTK_PANTHOR_OK) {
			sched_heap_free_chunks_locked(sched, heap);
			mtk_mali_p2_free_meta(sched->ops, heap, sizeof(*heap));
			sched_unlock(sched);
			return rc;
		}
	}

	vm->heaps[slot] = heap;
	vm->active_heaps++;
	*req->out_ctx_gpu_va = heap->ctx_gpu_va;
	*req->out_first_chunk_gpu_va = heap->chunks->gpu_va;
	*out_heap = heap;
	sched_unlock(sched);
	return MTK_PANTHOR_OK;
}

static void
sched_op_tiler_heap_destroy(void *ctx, void *heap_handle)
{
	struct mtk_mali_sched *sched = (struct mtk_mali_sched *)ctx;
	struct mtk_mali_sched_tiler_heap *heap = (struct mtk_mali_sched_tiler_heap *)heap_handle;
	struct mtk_mali_sched_vm *vm;

	if (sched == NULL || heap == NULL) {
		return;
	}

	sched_lock(sched);
	vm = heap->vm;
	if (vm != NULL && heap->slot_id < MTK_MALI_MAX_HEAPS_PER_VM &&
	    vm->heaps[heap->slot_id] == heap) {
		vm->heaps[heap->slot_id] = NULL;
		if (vm->active_heaps > 0u) {
			vm->active_heaps--;
		}
	}
	sched_heap_free_chunks_locked(sched, heap);
	mtk_mali_p2_free_meta(sched->ops, heap, sizeof(*heap));
	sched_unlock(sched);
}

static int
sched_op_wait_seq(void *ctx, uint64_t seq, int64_t timeout_ns)
{
	return sched_wait_seq_internal((struct mtk_mali_sched *)ctx, seq, timeout_ns);
}

static uint64_t
sched_op_now_monotonic_ns(void *ctx)
{
	return sched_now_monotonic_ns((const struct mtk_mali_sched *)ctx);
}

/* =========================================================================
 * Scheduler Initialization, IRQ Attachment, Quiesce & Destruction
 * ========================================================================= */

static void
sched_read_gpu_info_locked(struct mtk_mali_sched *sched)
{
	const struct mtk_mali_p2_ops *ops = sched->ops;
	struct drm_panthor_gpu_info *gi = &sched->gpu_info;
	uint64_t hw_shader;
	uint32_t i;

	memset(gi, 0, sizeof(*gi));
	gi->gpu_id = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_ID);
	gi->gpu_rev = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_REVID);
	gi->csf_id = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_CSF_ID);
	gi->l2_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_L2_FEATURES);
	gi->core_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_CORE_FEATURES);
	gi->tiler_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_TILER_FEATURES);
	gi->mem_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_MEM_FEATURES);
	gi->mmu_features = mtk_mali_p2_rd32(ops, MALI_GPU_MMU_FEATURES);
	gi->as_present = mtk_mali_p2_rd32(ops, MALI_GPU_AS_PRESENT);
	gi->max_threads = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_THREAD_MAX_THREADS);
	gi->thread_max_workgroup_size = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_THREAD_MAX_WORKGROUP);
	gi->thread_max_barrier_size = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_THREAD_MAX_BARRIER);
	gi->thread_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_THREAD_FEATURES);
	gi->coherency_features = mtk_mali_p2_rd32(ops, MALI_SCHED_GPU_COHERENCY_FEATURES);
	for (i = 0u; i < 4u; i++) {
		gi->texture_features[i] = mtk_mali_p2_rd32(ops,
		    MALI_SCHED_GPU_TEXTURE_FEATURES(i));
	}
	gi->gpu_features = mtk_mali_p2_rd64(ops, MALI_SCHED_GPU_FEATURES);
	gi->l2_present = mtk_mali_p2_rd64(ops, MALI_SCHED_GPU_L2_PRESENT);
	gi->tiler_present = mtk_mali_p2_rd64(ops, MALI_SCHED_GPU_TILER_PRESENT);
	hw_shader = mtk_mali_p2_rd64(ops, MALI_SCHED_GPU_SHADER_PRESENT);

	/* Mandatory MT6897 shader_present override from GPUEB shared mem (+0x00d0) */
	gi->shader_present = (sched->cfg.gpueb_shader_present != 0ULL) ?
	    sched->cfg.gpueb_shader_present : hw_shader;
	gi->selected_coherency = (uint32_t)DRM_PANTHOR_GPU_COHERENCY_NONE;
}

static int
sched_l2_power_on(const struct mtk_mali_p2_ops *ops, uint64_t l2_mask, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t polls = 0u;

	if (l2_mask == 0ULL) {
		l2_mask = 1ULL;
	}
	/* Wait briefly for any prior L2 transition to settle */
	start_us = mtk_mali_p2_now_us(ops);
	for (polls = 0u; polls < 1000u; polls++) {
		if ((mtk_mali_p2_rd64(ops, MALI_GPU_L2_PWRTRANS_LO) & l2_mask) == 0ULL) {
			break;
		}
		if (ops->now_us != NULL && (mtk_mali_p2_now_us(ops) - start_us) >= 10000ULL) {
			break;
		}
		mtk_mali_p2_delay_us(ops, 10u);
	}

	mtk_mali_p2_wr64(ops, MALI_GPU_L2_PWRON_LO, l2_mask);
	mtk_mali_dsb_sy();

	start_us = mtk_mali_p2_now_us(ops);
	polls = 0u;
	for (;;) {
		if ((mtk_mali_p2_rd64(ops, MALI_GPU_L2_READY_LO) & l2_mask) == l2_mask) {
			return MTK_PANTHOR_OK;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)timeout_us) {
				break;
			}
		} else if (polls * 10u >= timeout_us) {
			break;
		}
		mtk_mali_p2_delay_us(ops, 10u);
		polls++;
	}
	return MTK_PANTHOR_ERR_TIMEDOUT;
}

static bool
sched_gpu_issue_reset_locked(struct mtk_mali_sched *sched, uint32_t reset_cmd, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t polls = 0u;

	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, MALI_SCHED_GPU_IRQ_RESET_COMPLETED);
	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_CMD, reset_cmd);
	mtk_mali_dsb_sy();

	start_us = mtk_mali_p2_now_us(sched->ops);
	for (;;) {
		uint32_t raw = mtk_mali_p2_rd32(sched->ops, MALI_GPU_INT_RAWSTAT);
		if ((raw & MALI_SCHED_GPU_IRQ_RESET_COMPLETED) != 0u) {
			mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, MALI_SCHED_GPU_IRQ_RESET_COMPLETED);
			mtk_mali_dsb_sy();
			return true;
		}
		if (sched->ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(sched->ops) - start_us) >= (uint64_t)timeout_us) {
				break;
			}
		} else if (polls * 10u >= timeout_us) {
			break;
		}
		mtk_mali_p2_delay_us(sched->ops, 10u);
		polls++;
	}
	return false;
}

static void
sched_dump_hang_state_locked(struct mtk_mali_sched *sched, const char *reason, uint64_t target_seq)
{
	uint32_t gpu_st = mtk_mali_p2_rd32(sched->ops, MALI_SCHED_GPU_STATUS);
	uint32_t gpu_raw = mtk_mali_p2_rd32(sched->ops, MALI_GPU_INT_RAWSTAT);
	uint32_t mcu_st = mtk_mali_p2_rd32(sched->ops, MALI_MCU_STATUS);
	uint32_t as_active_mask = 0u;
	uint32_t a;
	uint32_t s;

	for (a = 0u; a < MTK_MALI_SCHED_MAX_AS; a++) {
		if ((sched->gpu_info.as_present & (1u << a)) != 0u) {
			if ((mtk_mali_p2_rd32(sched->ops, MALI_AS_STATUS(a)) & MALI_AS_STATUS_ACTIVE) != 0u) {
				as_active_mask |= (1u << a);
			}
		}
	}
	mtk_mali_p2_logf(sched->ops,
	    "mtk-mali-sched: [HANG] reason=%s target_seq=%llu done=%llu sub=%llu comp=%llu fail=%llu gpu_st=0x%x gpu_raw=0x%x mcu=%u as_act=0x%02x",
	    reason != NULL ? reason : "unknown",
	    (unsigned long long)target_seq,
	    (unsigned long long)sched->completed_seq,
	    (unsigned long long)sched->stats.jobs_submitted,
	    (unsigned long long)sched->stats.jobs_completed,
	    (unsigned long long)sched->stats.jobs_failed,
	    (unsigned int)gpu_st, (unsigned int)gpu_raw,
	    (unsigned int)mcu_st, (unsigned int)as_active_mask);

	for (s = 0u; s < sched->fw.group_num; s++) {
		struct mtk_mali_sched_group *g = sched->csg_slots[s].group;
		struct mtk_mali_fw_csg_iface *csg = &sched->fw.groups[s];
		struct mtk_mali_fw_cs_iface *cs0;
		struct mtk_mali_sched_queue *sq0;
		uint64_t hw_ext = 0ULL;
		uint64_t hw_sync = 0ULL;

		if (g == NULL || g->queue_count == 0u || csg->output == NULL) {
			continue;
		}
		cs0 = &csg->streams[0];
		sq0 = &g->queues[0];
		mtk_mali_p2_cache_inv_poc(sched->ops, csg->output, sizeof(*csg->output));
		if (cs0->output != NULL) {
			mtk_mali_p2_cache_inv_poc(sched->ops, cs0->output, sizeof(*cs0->output));
		}
		if (sq0->kcs_output != NULL) {
			mtk_mali_p2_cache_inv_poc(sched->ops, sq0->kcs_output, sizeof(*sq0->kcs_output));
			hw_ext = mtk_mali_plain_rd64(&sq0->kcs_output->extract);
		}
		if (sq0->sync_kva != NULL) {
			mtk_mali_p2_cache_inv_poc(sched->ops, sq0->sync_kva, 64u);
			hw_sync = mtk_mali_plain_rd64((const volatile uint64_t *)sq0->sync_kva);
		}
		mtk_mali_p2_logf(sched->ops,
		    "mtk-mali-sched: [HANG_BLAME] csg=%u as=%d pid=%d(%s) role=%s pend=%u ins=%llu ext=%llu sync=%llu/%llu wait=0x%x blk=0x%x cmd=0x%llx",
		    (unsigned int)s,
		    g->vm != NULL ? (int)g->vm->as_id : -1,
		    (int)g->owner_pid,
		    g->owner_name[0] != '\0' ? g->owner_name : "?",
		    (sq0->pending_count > 0u && hw_sync < sq0->expected_sync) ? "GUILTY" : "VICTIM/IDLE",
		    (unsigned int)sq0->pending_count,
		    (unsigned long long)sq0->insert,
		    (unsigned long long)hw_ext,
		    (unsigned long long)hw_sync,
		    (unsigned long long)sq0->expected_sync,
		    cs0->output != NULL ? (unsigned int)mtk_mali_plain_rd32(&cs0->output->status_wait) : 0u,
		    cs0->output != NULL ? (unsigned int)mtk_mali_plain_rd32(&cs0->output->status_blocked_reason) : 0u,
		    cs0->output != NULL ? (unsigned long long)mtk_mali_plain_rd64(&cs0->output->status_cmd_ptr) : 0ULL);
	}
}

static void
sched_reset_group_queues_locked(struct mtk_mali_sched *sched, struct mtk_mali_sched_group *grp)
{
	uint32_t q;

	if (grp == NULL || grp->queues == NULL) {
		return;
	}
	for (q = 0u; q < grp->queue_count; q++) {
		struct mtk_mali_sched_queue *sq = &grp->queues[q];
		sq->insert = 0ULL;
		sq->extract = 0ULL;
		sq->expected_sync = 0ULL;
		sq->last_retired_sync = 0ULL;
		sq->pending_head = 0u;
		sq->pending_tail = 0u;
		sq->pending_count = 0u;
		if (sq->sync_kva != NULL) {
			memset(sq->sync_kva, 0, 64u);
			mtk_mali_dsb_sy();
			mtk_mali_p2_cache_flush_poc(sched->ops, sq->sync_kva, 64u);
		}
		if (sq->qiface_kva != NULL && sq->qiface_alloc_size > 0u) {
			memset(sq->qiface_kva, 0, sq->qiface_alloc_size);
			mtk_mali_dsb_sy();
			mtk_mali_p2_cache_flush_poc(sched->ops, sq->qiface_kva, sq->qiface_alloc_size);
		}
	}
	if (grp->suspend_kva != NULL && grp->suspend_alloc_size > 0u) {
		memset(grp->suspend_kva, 0, grp->suspend_alloc_size);
		mtk_mali_dsb_sy();
		mtk_mali_p2_cache_flush_poc(sched->ops, grp->suspend_kva, grp->suspend_alloc_size);
	}
}

static int
sched_recover_gpu_locked(struct mtk_mali_sched *sched,
    const char *reason, uint64_t target_seq, struct sched_completion_batch *batch)
{
	bool reset_ok;
	int rc;
	int fw_rc;
	uint32_t s;
	uint32_t a;
	struct mtk_mali_sched_group *g;

	if (sched == NULL || !sched->ready || sched->quiescing || sched->quiesced || sched->recovering) {
		return MTK_PANTHOR_ERR_IO;
	}
	if (sched->stats.gpu_resets >= 32ULL) {
		mtk_mali_p2_logf(sched->ops, "mtk-mali-sched: [RECOVERY] reset cap (32) reached; refusing further reset");
		return MTK_PANTHOR_ERR_IO;
	}

	sched->recovering = true;
	sched_dump_hang_state_locked(sched, reason, target_seq);

	/* 1. Mask all GPU/MMU/JOB IRQs while resetting silicon */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	/* 2. Best-effort MCU halt (100ms), then SOFT_RESET with HARD_RESET fallback */
	if (sched->fw.mcu_booted) {
		(void)mtk_mali_fw_halt(&sched->fw, 100000u);
	}
	reset_ok = sched_gpu_issue_reset_locked(sched, MALI_SCHED_GPU_CMD_SOFT_RESET, 200000u);
	if (!reset_ok) {
		mtk_mali_p2_logf(sched->ops, "mtk-mali-sched: [RECOVERY] SOFT_RESET timeout; escalating to HARD_RESET");
		reset_ok = sched_gpu_issue_reset_locked(sched, MALI_SCHED_GPU_CMD_HARD_RESET, 200000u);
	}
	if (!reset_ok) {
		mtk_mali_p2_logf(sched->ops, "mtk-mali-sched: [RECOVERY] FAIL: GPU reset timed out");
		sched->recovering = false;
		sched_wake_seq_waiters_locked(sched);
		return MTK_PANTHOR_ERR_TIMEDOUT;
	}

	/* 3. Restore coherency protocol + power L2 cache back ON */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_COHERENCY_PROTOCOL, MALI_GPU_COHERENCY_NONE);
	mtk_mali_dsb_sy();
	rc = sched_l2_power_on(sched->ops, sched->gpu_info.l2_present, 50000u);
	if (rc != MTK_PANTHOR_OK) {
		mtk_mali_p2_logf(sched->ops, "mtk-mali-sched: [RECOVERY] FAIL: L2_PWRON rc=%d", rc);
		sched->recovering = false;
		sched_wake_seq_waiters_locked(sched);
		return rc;
	}

	/* 4. Reload MCU writable FW sections in-place, re-enable AS0, and reboot CSF MCU */
	fw_rc = mtk_mali_fw_reload_sections(&sched->fw, sched->cfg.fw_data, sched->cfg.fw_size);
	if (fw_rc == MTK_MALI_FW_OK) {
		fw_rc = mtk_mali_fw_boot_and_handshake(&sched->fw,
		    sched->gpu_info.shader_present, sched->cntfrq_hz, sched->timeout_us);
	}
	if (fw_rc != MTK_MALI_FW_OK) {
		mtk_mali_p2_logf(sched->ops, "mtk-mali-sched: [RECOVERY] FAIL: MCU reboot fw_rc=%d", fw_rc);
		sched->recovering = false;
		sched_wake_seq_waiters_locked(sched);
		return MTK_PANTHOR_ERR_IO;
	}

	/* 5. Re-enable every live non-faulty user AS1..AS7 slot */
	sched->mmu_int_mask = (1u << 0);
	for (a = 1u; a < MTK_MALI_SCHED_MAX_AS; a++) {
		struct mtk_mali_sched_vm *vm = sched->as_slots[a].vm;
		sched->as_slots[a].active_refs = 0u;
		if (vm != NULL && !vm->unusable && !sched->as_slots[a].faulty && vm->mmu_vm != NULL) {
			if (mtk_mali_mmu_as_enable(sched->ops, a, vm->mmu_vm, sched->timeout_us) == MTK_MALI_MMU_OK) {
				vm->as_id = (int32_t)a;
				sched->mmu_int_mask |= (1u << a);
			} else {
				vm->as_id = -1;
				sched->as_slots[a].vm = NULL;
			}
		} else if (vm != NULL) {
			vm->as_id = -1;
			sched->as_slots[a].vm = NULL;
		}
	}

	/* 6. Detach CSG slots, abort all stalled pending fences, and reset non-fatal group rings cleanly */
	for (s = 0u; s < sched->fw.group_num; s++) {
		sched->csg_slots[s].group = NULL;
	}
	for (g = sched->groups; g != NULL; g = g->next) {
		g->csg_slot = -1;
		g->csg_activating = false;
		g->csg_suspending = false;
		if (!g->destroyed && (g->state_flags & DRM_PANTHOR_GROUP_STATE_FATAL_FAULT) == 0u) {
			g->hw_state = GROUP_HW_CREATED;
			g->pending_abort_err = 0;
		}
		while (sched_abort_group_fences_locked(sched, g, MTK_PANTHOR_ERR_TIMEDOUT, batch)) {
			sched_unlock(sched);
			sched_comp_flush_unlocked(sched, batch);
			sched_comp_init(batch);
			sched_lock(sched);
			if (sched->quiescing || sched->quiesced) {
				break;
			}
		}
		sched_reset_group_queues_locked(sched, g);
	}

	/* 7. Restore IRQ masks if attached */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	if (sched->irqs_attached && !sched->quiescing && !sched->quiesced) {
		mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, MALI_SCHED_GPU_IRQ_DEFAULT_MASK);
		mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, sched->mmu_int_mask);
		mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0xFFFFFFFFu);
	}
	mtk_mali_dsb_sy();

	sched->stats.gpu_resets++;
	sched->recovering = false;
	sched_wake_seq_waiters_locked(sched);
	mtk_mali_p2_logf(sched->ops,
	    "mtk-mali-sched: [RECOVERY #%llu] GPU soft-reset + MCU reboot OK (reason=%s)",
	    (unsigned long long)sched->stats.gpu_resets,
	    reason != NULL ? reason : "unknown");
	return MTK_PANTHOR_OK;
}

static int
sched_l2_power_off(const struct mtk_mali_p2_ops *ops, uint64_t l2_mask, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t polls = 0u;

	if (l2_mask == 0ULL) {
		l2_mask = 1ULL;
	}
	mtk_mali_p2_wr64(ops, MALI_GPU_L2_PWROFF_LO, l2_mask);
	mtk_mali_dsb_sy();

	start_us = mtk_mali_p2_now_us(ops);
	for (;;) {
		if ((mtk_mali_p2_rd64(ops, MALI_GPU_L2_READY_LO) & l2_mask) == 0ULL) {
			return MTK_PANTHOR_OK;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)timeout_us) {
				break;
			}
		} else if (polls * 10u >= timeout_us) {
			break;
		}
		mtk_mali_p2_delay_us(ops, 10u);
		polls++;
	}
	return MTK_PANTHOR_ERR_TIMEDOUT;
}

int
mtk_mali_sched_init(struct mtk_mali_sched **out_sched,
    const struct mtk_mali_sched_config *cfg)
{
	struct mtk_mali_sched *sched;
	uint32_t va_bits;
	uint32_t pa_bits;
	int fw_rc;
	int rc;

	if (out_sched == NULL || cfg == NULL || cfg->ops == NULL ||
	    cfg->fw_data == NULL || cfg->fw_size == 0u) {
		return MTK_PANTHOR_ERR_INVAL;
	}
	*out_sched = NULL;

	sched = (struct mtk_mali_sched *)mtk_mali_p2_zalloc_meta(cfg->ops, sizeof(*sched));
	if (sched == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}

	sched->cfg = *cfg;
	sched->ops = cfg->ops;
	sched->fw.shared_loaded_idx = -1;
	sched->cntfrq_hz = (cfg->cntfrq_hz != 0u) ? cfg->cntfrq_hz : MALI_CSF_DEFAULT_CNTFRQ_HZ;
	sched->timeout_us = (cfg->timeout_us != 0u) ? cfg->timeout_us : MTK_MALI_SCHED_DEFAULT_TIMEOUT_US;
	sched->num_opps = cfg->num_opps;
#if defined(MTK_MALI_SCHED_HOST_TEST)
	sched->thermal_interval_ns = cfg->thermal_check_interval_ns;
#else
	sched->thermal_interval_ns = (cfg->thermal_check_interval_ns != 0ULL) ?
	    cfg->thermal_check_interval_ns : 100000000ULL;
#endif

	if (!sched_locks_init(sched)) {
		mtk_mali_p2_free_meta(cfg->ops, sched, sizeof(*sched));
		return MTK_PANTHOR_ERR_NOMEM;
	}

	/* 1. Thermal safety gate (< 80 C) BEFORE starting GPU scheduler */
	rc = sched_check_thermal_locked(sched, NULL);
	if (rc != MTK_PANTHOR_OK) {
		goto fail;
	}

	/* 2. Apply conservative safe OPP strictly within GPUEB table */
	if (sched->num_opps > 0u) {
		uint32_t opp = sched_pick_safe_opp(sched->num_opps, cfg->requested_opp);
		if (cfg->set_opp_cb != NULL) {
			if (cfg->set_opp_cb(cfg->cb_ctx, opp) != 0) {
				rc = MTK_PANTHOR_ERR_IO;
				goto fail;
			}
		}
		sched->active_opp_idx = opp;
		sched->base_opp_idx = opp;
		sched->idle_opp_delay_ns = cfg->idle_opp_delay_ns;
		if (cfg->idle_opp_idx >= 0 && (uint32_t)cfg->idle_opp_idx < sched->num_opps) {
			sched->idle_opp_idx = (uint32_t)cfg->idle_opp_idx;
		} else {
			sched->idle_opp_idx = sched->num_opps - 1u;
		}
		if (sched->idle_opp_idx < sched->base_opp_idx) {
			sched->idle_opp_idx = sched->base_opp_idx;
		}
		sched->last_idle_ns = sched_now_monotonic_ns(sched);
		sched->stats.active_opp_idx = opp;
		sched->stats.base_opp_idx = opp;
		sched->stats.idle_opp_idx = sched->idle_opp_idx;
	}

	/* 3. Read live Mali-G615 hardware feature & identification registers */
	sched_read_gpu_info_locked(sched);
	va_bits = MALI_GPU_MMU_VA_BITS(sched->gpu_info.mmu_features);
	pa_bits = MALI_GPU_MMU_PA_BITS(sched->gpu_info.mmu_features);
	if (va_bits < 40u || va_bits > 48u ||
	    pa_bits < 32u || pa_bits > 48u ||
	    (sched->gpu_info.as_present & 0x3u) != 0x3u ||
	    sched->gpu_info.shader_present == 0ULL) {
		rc = MTK_PANTHOR_ERR_INVAL;
		goto fail;
	}
	sched->va_bits = va_bits;
	sched->pa_bits = pa_bits;

	/* Enforce MT6897 non-coherent coherency protocol (GPU_COHERENCY_NONE = 31) */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_COHERENCY_PROTOCOL, MALI_GPU_COHERENCY_NONE);
	mtk_mali_dsb_sy();

	/* 4. Allocate zeroed dummy page for SPARSE VM bindings */
	sched->dummy_page_kva = mtk_mali_p2_alloc_wired(sched->ops, MTK_MALI_HOST_PAGE_SIZE);
	if (sched->dummy_page_kva == NULL) {
		rc = MTK_PANTHOR_ERR_NOMEM;
		goto fail;
	}
	memset(sched->dummy_page_kva, 0, MTK_MALI_HOST_PAGE_SIZE);
	mtk_mali_p2_cache_flush_poc(sched->ops, sched->dummy_page_kva, MTK_MALI_GPU_PAGE_SIZE);
	sched->dummy_page_pa = mtk_mali_p2_virt_to_phys(sched->ops, sched->dummy_page_kva);
	if (sched->dummy_page_pa == 0ULL ||
	    (sched->dummy_page_pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    sched->dummy_page_pa >= (1ULL << pa_bits)) {
		rc = MTK_PANTHOR_ERR_INVAL;
		goto fail;
	}

	/* 5. Initialize MCU AS0 shared VA allocator */
	rc = va_pool_init(&sched->mcu_va_pool, sched->ops,
	    MTK_MALI_SCHED_MCU_VA_BASE,
	    MTK_MALI_SCHED_MCU_VA_END - MTK_MALI_SCHED_MCU_VA_BASE);
	if (rc != MTK_PANTHOR_OK) {
		goto fail;
	}

	/* 6. Load mali_csffw.bin into AS0 and pin AS0 permanently to MCU */
	fw_rc = mtk_mali_fw_load_to_mcu(&sched->fw, sched->ops,
	    cfg->fw_data, cfg->fw_size, va_bits, pa_bits);
	if (fw_rc != MTK_MALI_FW_OK) {
		rc = MTK_PANTHOR_ERR_IO;
		goto fail;
	}
	sched->as_slots[0].pinned_mcu = true;
	sched->mmu_int_mask = (1u << 0);
	/* Keep GPU/MMU/JOB IRQ masks at 0 during polled MCU boot; unmasked only after attach_irqs() */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	/* 7. Boot MCU and perform Global (GLB) interface configuration + GLB_PING (polled RAWSTAT) */
	fw_rc = mtk_mali_fw_boot_and_handshake(&sched->fw,
	    sched->gpu_info.shader_present, sched->cntfrq_hz, sched->timeout_us);
	if (fw_rc != MTK_MALI_FW_OK) {
		rc = (fw_rc == MTK_MALI_FW_ERR_BOOT_TIMEOUT ||
		      fw_rc == MTK_MALI_FW_ERR_ACK_TIMEOUT) ?
		    MTK_PANTHOR_ERR_TIMEDOUT : MTK_PANTHOR_ERR_IO;
		goto fail;
	}

	/* Clear stale init-time GPU/MMU/JOB interrupts while keeping masks 0 until attach_irqs() */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	sched->ready = true;
	*out_sched = sched;
	return MTK_PANTHOR_OK;

fail:
	if (sched->fw.mcu_booted) {
		(void)mtk_mali_fw_halt(&sched->fw, sched->timeout_us);
	}
	if (sched->fw.mcu_vm != NULL || sched->fw.loaded_count > 0u) {
		mtk_mali_fw_unload(&sched->fw, sched->fw.as0_enabled);
	}
	va_pool_destroy(&sched->mcu_va_pool, sched->ops);
	if (sched->dummy_page_kva != NULL) {
		mtk_mali_p2_free_wired(sched->ops, sched->dummy_page_kva, MTK_MALI_HOST_PAGE_SIZE);
	}
	sched_locks_destroy(sched);
	mtk_mali_p2_free_meta(cfg->ops, sched, sizeof(*sched));
	return rc;
}

int
mtk_mali_sched_attach_irqs(struct mtk_mali_sched *sched)
{
	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	sched_lock(sched);
	if (sched->quiescing || sched->quiesced) {
		sched_unlock(sched);
		return MTK_PANTHOR_ERR_IO;
	}
	if (sched->irqs_attached) {
		sched_unlock(sched);
		return MTK_PANTHOR_OK;
	}

	/* Keep Mali GPU / MMU / JOB IRQ masks at 0 and clear stale status until handlers are attached */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
	{
		kern_return_t kr;

		sched->irq_thread_stop = false;
		sched->irq_thread_exited = false;
		sched->pending_irq_bits = 0u;

		kr = kernel_thread_start(sched_irq_worker_thread, sched, &sched->irq_thread);
		if (kr != KERN_SUCCESS) {
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_NOMEM;
		}
		thread_deallocate(sched->irq_thread);

		/* Attach MT6897 GICv3 level-high SPIs 584/585/586 = INTIDs 616/617/618 */
		if (gic_v3_spi_attach(MTK_MALI_IRQ_INTID_GPU, false,
		    mtk_mali_sched_dispatch_irq, sched) != KERN_SUCCESS) {
			goto fail_kernel_irq;
		}
		if (gic_v3_spi_attach(MTK_MALI_IRQ_INTID_MMU, false,
		    mtk_mali_sched_dispatch_irq, sched) != KERN_SUCCESS) {
			gic_v3_spi_detach(MTK_MALI_IRQ_INTID_GPU);
			goto fail_kernel_irq;
		}
		if (gic_v3_spi_attach(MTK_MALI_IRQ_INTID_JOB, false,
		    mtk_mali_sched_dispatch_irq, sched) != KERN_SUCCESS) {
			gic_v3_spi_detach(MTK_MALI_IRQ_INTID_MMU);
			gic_v3_spi_detach(MTK_MALI_IRQ_INTID_GPU);
			goto fail_kernel_irq;
		}
	}
#else
	if (sched->cfg.irq_attach_cb != NULL) {
		if (sched->cfg.irq_attach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_GPU,
		    false, mtk_mali_sched_dispatch_irq, sched) != 0) {
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_IO;
		}
		if (sched->cfg.irq_attach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_MMU,
		    false, mtk_mali_sched_dispatch_irq, sched) != 0) {
			if (sched->cfg.irq_detach_cb != NULL) {
				sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_GPU);
			}
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_IO;
		}
		if (sched->cfg.irq_attach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_JOB,
		    false, mtk_mali_sched_dispatch_irq, sched) != 0) {
			if (sched->cfg.irq_detach_cb != NULL) {
				sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_MMU);
				sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_GPU);
			}
			sched_unlock(sched);
			return MTK_PANTHOR_ERR_IO;
		}
	}
#endif

	sched->irqs_attached = true;
	sched->stats.irqs_attached = true;

	/* Now that GICv3 SPIs 584/585/586 (INTIDs 616/617/618) and worker thread are live, unmask IRQs */
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, MALI_SCHED_GPU_IRQ_DEFAULT_MASK);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, sched->mmu_int_mask);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	sched_unlock(sched);
	return MTK_PANTHOR_OK;

#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
fail_kernel_irq:
	{
		boolean_t istate = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&sched->irq_spin);
		sched->irq_thread_stop = true;
		lck_spin_unlock(&sched->irq_spin);
		ml_set_interrupts_enabled(istate);
		thread_wakeup((event_t)&sched->irq_event);
		while (!sched->irq_thread_exited) {
			(void)lck_mtx_sleep(&sched->mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&sched->irq_thread_exited, THREAD_UNINT);
		}
		sched->irq_thread = THREAD_NULL;
	}
	sched_unlock(sched);
	return MTK_PANTHOR_ERR_IO;
#endif
}

int
mtk_mali_sched_quiesce(struct mtk_mali_sched *sched)
{
	struct sched_completion_batch batch;
	uint32_t s;
	uint32_t a;
	int rc = MTK_PANTHOR_OK;

	if (sched == NULL) {
		return MTK_PANTHOR_ERR_INVAL;
	}

	sched_comp_init(&batch);
	sched_lock(sched);
	if (sched->quiesced) {
		sched_unlock(sched);
		return MTK_PANTHOR_OK;
	}

	sched->quiescing = true;
	sched->ready = false;
	sched_wake_seq_waiters_locked(sched);
	while (sched->recovering) {
		sched_sleep_seq_us_locked(sched, 100u);
	}

	/* 1. Detach GICv3 IRQs (616, 617, 618) and stop worker thread */
	if (sched->irqs_attached) {
		sched->irqs_attached = false;
		sched->stats.irqs_attached = false;
#if defined(KERNEL) && !defined(MTK_MALI_SCHED_HOST_TEST)
		gic_v3_spi_detach(MTK_MALI_IRQ_INTID_JOB);
		gic_v3_spi_detach(MTK_MALI_IRQ_INTID_MMU);
		gic_v3_spi_detach(MTK_MALI_IRQ_INTID_GPU);
		{
			boolean_t istate = ml_set_interrupts_enabled(FALSE);
			lck_spin_lock(&sched->irq_spin);
			sched->irq_thread_stop = true;
			lck_spin_unlock(&sched->irq_spin);
			ml_set_interrupts_enabled(istate);
			thread_wakeup((event_t)&sched->irq_event);
			while (!sched->irq_thread_exited) {
				(void)lck_mtx_sleep(&sched->mtx, LCK_SLEEP_DEFAULT,
				    (event_t)&sched->irq_thread_exited, THREAD_UNINT);
			}
			sched->irq_thread = THREAD_NULL;
		}
#else
		if (sched->cfg.irq_detach_cb != NULL) {
			sched_unlock(sched);
			sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_JOB);
			sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_MMU);
			sched->cfg.irq_detach_cb(sched->cfg.cb_ctx, MTK_MALI_IRQ_INTID_GPU);
			sched_lock(sched);
		}
#endif
	}

	/* 2. Cleanly terminate all active CSGs and chunk-drain all pending fences */
	if (sched->fw.mcu_booted) {
		for (s = 0u; s < sched->fw.group_num; s++) {
			struct mtk_mali_sched_group *grp = sched->csg_slots[s].group;
			if (grp != NULL) {
				if (sched_csg_terminate_slot_locked(sched, s) != MTK_PANTHOR_OK) {
					rc = MTK_PANTHOR_ERR_TIMEDOUT;
				}
				while (sched_abort_group_fences_locked(sched, grp,
				    MTK_PANTHOR_ERR_IO, &batch)) {
					sched_unlock(sched);
					sched_comp_flush_unlocked(sched, &batch);
					sched_comp_init(&batch);
					sched_lock(sched);
				}
			}
		}
	}

	/* 3. Disable all user AS1..AS7 slots */
	for (a = 1u; a < MTK_MALI_SCHED_MAX_AS; a++) {
		if (sched->as_slots[a].vm != NULL) {
			sched_vm_release_as_locked(sched, sched->as_slots[a].vm);
		}
	}

	/* 4. Mask & clear GPU / MMU / JOB IRQs, halt MCU, unload FW & disable AS0 */
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	if (sched->fw.mcu_booted) {
		if (mtk_mali_fw_halt(&sched->fw, sched->timeout_us) == MTK_MALI_FW_OK) {
			sched->stats.mcu_halted = true;
		} else {
			rc = MTK_PANTHOR_ERR_TIMEDOUT;
		}
	}
	if (sched->fw.mcu_vm != NULL || sched->fw.loaded_count > 0u) {
		mtk_mali_fw_unload(&sched->fw, sched->fw.as0_enabled);
	}
	sched->as_slots[0].pinned_mcu = false;

	/* 5. L2_PWROFF */
	if (sched_l2_power_off(sched->ops, sched->gpu_info.l2_present,
	    MTK_MALI_SCHED_L2_TIMEOUT_US) == MTK_PANTHOR_OK) {
		sched->stats.l2_powered_off = true;
	} else {
		rc = MTK_PANTHOR_ERR_TIMEDOUT;
	}

	/* 6. GPUEB CMD_POWER_CONTROL(0) */
	if (sched->ops->gpueb_power_off != NULL) {
		if (sched->ops->gpueb_power_off(sched->ops->ctx) == 0) {
			sched->stats.gpueb_powered_off = true;
		} else {
			rc = MTK_PANTHOR_ERR_IO;
		}
	}

	sched->quiesced = true;
	sched->stats.quiesced = true;
	sched_wake_seq_waiters_locked(sched);
	sched_unlock(sched);

	sched_comp_flush_unlocked(sched, &batch);
	return rc;
}

void
mtk_mali_sched_emergency_quiesce_irqoff(struct mtk_mali_sched *sched)
{
	uint32_t waited;

	if (sched == NULL || sched->quiesced) {
		return;
	}
	sched->quiescing = true;
	sched->ready = false;
	mtk_mali_dsb_sy();

	/* Lockless, zero-sleep emergency hardware quiet for panic / loader_return (IRQs disabled) */
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_SCHED_MMU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_MASK, 0u);
	mtk_mali_p2_wr32(sched->ops, MALI_GPU_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();

	if (sched->fw.mcu_booted) {
		mtk_mali_p2_wr32(sched->ops, MALI_MCU_CONTROL, MALI_MCU_CONTROL_DISABLE);
		mtk_mali_dsb_sy();
		for (waited = 0u; waited < 50000u; waited += 100u) {
			if (mtk_mali_p2_rd32(sched->ops, MALI_MCU_STATUS) == MALI_MCU_STATUS_DISABLED) {
				sched->stats.mcu_halted = true;
				break;
			}
			mtk_mali_p2_delay_us(sched->ops, 100u);
		}
		sched->fw.mcu_booted = false;
	}
	sched->quiesced = true;
	sched->stats.quiesced = true;
	mtk_mali_dsb_sy();
}

void
mtk_mali_sched_destroy(struct mtk_mali_sched *sched)
{
	const struct mtk_mali_p2_ops *ops;

	if (sched == NULL) {
		return;
	}
	ops = sched->ops;

	if (!sched->quiesced) {
		(void)mtk_mali_sched_quiesce(sched);
	}

	/* Tear down any orphaned groups/VMs safely to guarantee zero leaks */
	while (sched->groups != NULL) {
		sched_op_group_destroy(sched, sched->groups);
	}
	while (sched->vms != NULL) {
		sched_op_vm_destroy(sched, sched->vms);
	}

	va_pool_destroy(&sched->mcu_va_pool, ops);
	if (sched->dummy_page_kva != NULL) {
		mtk_mali_p2_free_wired(ops, sched->dummy_page_kva, MTK_MALI_HOST_PAGE_SIZE);
		sched->dummy_page_kva = NULL;
	}
	sched_locks_destroy(sched);
	mtk_mali_p2_free_meta(ops, sched, sizeof(*sched));
}

void
mtk_mali_sched_get_ops(struct mtk_mali_sched *sched,
    struct mtk_panthor_backend_ops *out_ops)
{
	if (out_ops == NULL) {
		return;
	}
	memset(out_ops, 0, sizeof(*out_ops));
	out_ops->ctx = sched;
	out_ops->flush_id_phys_addr = MTK_PANTHOR_DEGAS_FLUSH_ID_PA;
	out_ops->flush_id_size = MTK_PANTHOR_FLUSH_ID_PAGE_SIZE;
	out_ops->flags = MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH |
	    ((sched != NULL && sched->cfg.async_submit) ?
	    MTK_PANTHOR_OPS_FLAG_ASYNC_SUBMIT : 0u);
	out_ops->is_ready = sched_op_is_ready;
	out_ops->dev_query = sched_op_dev_query;
	out_ops->vm_create = sched_op_vm_create;
	out_ops->vm_destroy = sched_op_vm_destroy;
	out_ops->vm_bind = sched_op_vm_bind;
	out_ops->vm_get_state = sched_op_vm_get_state;
	out_ops->bo_alloc_pages = sched_op_bo_alloc_pages;
	out_ops->bo_free_pages = sched_op_bo_free_pages;
	out_ops->bo_import_iosurface_pages = sched_op_bo_import_iosurface_pages;
	out_ops->bo_sync = sched_op_bo_sync;
	out_ops->group_create = sched_op_group_create;
	out_ops->group_destroy = sched_op_group_destroy;
	out_ops->group_submit = sched_op_group_submit;
	out_ops->group_get_state = sched_op_group_get_state;
	out_ops->tiler_heap_create = sched_op_tiler_heap_create;
	out_ops->tiler_heap_destroy = sched_op_tiler_heap_destroy;
	out_ops->wait_seq = sched_op_wait_seq;
	out_ops->now_monotonic_ns = sched_op_now_monotonic_ns;
}

/* =========================================================================
 * Diagnostics & Inspection Helpers
 * ========================================================================= */

void
mtk_mali_sched_get_stats(struct mtk_mali_sched *sched,
    struct mtk_mali_sched_stats *out_stats)
{
	if (sched == NULL || out_stats == NULL) {
		return;
	}
	sched_lock(sched);
	*out_stats = sched->stats;
	sched_unlock(sched);
}

void
mtk_mali_sched_get_stats_unlocked(const struct mtk_mali_sched *sched,
    struct mtk_mali_sched_stats *out_stats)
{
	if (sched == NULL || out_stats == NULL) {
		return;
	}
	*out_stats = sched->stats;
}

int32_t
mtk_mali_sched_vm_get_as_id(struct mtk_mali_sched *sched, const void *vm_handle)
{
	const struct mtk_mali_sched_vm *vm = (const struct mtk_mali_sched_vm *)vm_handle;
	int32_t as_id = -1;

	if (sched == NULL || vm == NULL) {
		return -1;
	}
	sched_lock(sched);
	as_id = vm->as_id;
	sched_unlock(sched);
	return as_id;
}

int32_t
mtk_mali_sched_group_get_csg_slot(struct mtk_mali_sched *sched, const void *group_handle)
{
	const struct mtk_mali_sched_group *grp = (const struct mtk_mali_sched_group *)group_handle;
	int32_t slot = -1;

	if (sched == NULL || grp == NULL) {
		return -1;
	}
	sched_lock(sched);
	slot = grp->csg_slot;
	sched_unlock(sched);
	return slot;
}

uint32_t
mtk_mali_sched_tiler_heap_chunk_count(struct mtk_mali_sched *sched, const void *heap_handle)
{
	const struct mtk_mali_sched_tiler_heap *heap =
	    (const struct mtk_mali_sched_tiler_heap *)heap_handle;
	uint32_t cnt = 0u;

	if (sched == NULL || heap == NULL) {
		return 0u;
	}
	sched_lock(sched);
	cnt = heap->chunk_count;
	sched_unlock(sched);
	return cnt;
}
