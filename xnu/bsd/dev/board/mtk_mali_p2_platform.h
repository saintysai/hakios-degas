/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 2 Platform Abstraction
 *
 * Dual-mode support:
 *   - XNU arm64 kernel (-DKERNEL): kmem_alloc/kmem_free, kvtophys, FlushPoC_DcacheRegion,
 *     lck_spin_lock/unlock, aligned 32-bit MMIO rd32/wr32 + dsb sy, delay, clock_get_uptime.
 *   - Host ASan+UBSan unit tests (-DMTK_MALI_P2_HOST_TEST): mock ops callback table.
 *
 * CRITICAL ARM64 XNU SAFETY INVARIANTS:
 *   1. NEVER uses ARM64 LSE/LDXR/STXR atomics on uncached/WC CSF FW interface pages.
 *   2. NEVER touches hakios_normal_nc_lo/hi (exclusively owned by mtk_ufs.c).
 *   3. Allocates GPU page tables, FW segments, and CS rings from normal wired RAM with
 *      explicit PoC D-cache maintenance (GPU_COHERENCY_NONE = 31 on MT6897).
 */

#ifndef _HAKIOS_MTK_MALI_P2_PLATFORM_H_
#define _HAKIOS_MTK_MALI_P2_PLATFORM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <stdarg.h>

#ifdef MTK_MALI_P2_HOST_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#elif defined(KERNEL)
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <sys/systm.h>
#include <vm/vm_kern_xnu.h>
#include "kernel.h"
#endif

/* Mali-G615 GPU control & cache-flush register offsets (verbatim panthor_gpu_regs.h) */
#ifndef MALI_GPU_MMU_FEATURES
#define MALI_GPU_MMU_FEATURES                 0x0014u
#endif
#define MALI_GPU_MMU_VA_BITS(x)               ((x) & 0xFFu)
#define MALI_GPU_MMU_PA_BITS(x)               (((x) >> 8) & 0xFFu)
#ifndef MALI_GPU_AS_PRESENT
#define MALI_GPU_AS_PRESENT                   0x0018u
#endif

#ifndef MALI_GPU_INT_RAWSTAT
#define MALI_GPU_INT_RAWSTAT                  0x0020u
#endif
#ifndef MALI_GPU_INT_CLEAR
#define MALI_GPU_INT_CLEAR                    0x0024u
#endif
#ifndef MALI_GPU_INT_MASK
#define MALI_GPU_INT_MASK                     0x0028u
#endif
#ifndef MALI_GPU_INT_STAT
#define MALI_GPU_INT_STAT                     0x002Cu
#endif
#ifndef MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED
#define MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED   (1u << 17)
#endif

#ifndef MALI_GPU_CMD
#define MALI_GPU_CMD                          0x0030u
#endif
#ifndef MALI_GPU_CMD_DEF
#define MALI_GPU_CMD_DEF(type, payload)       (((uint32_t)(type)) | (((uint32_t)(payload)) << 8))
#endif
#define MALI_CACHE_NONE                       0u
#define MALI_CACHE_CLEAN                      (1u << 0)
#define MALI_CACHE_INV                        (1u << 1)
#define MALI_GPU_FLUSH_CACHES(l2, lsc, oth)   \
	MALI_GPU_CMD_DEF(4u, ((uint32_t)(l2) << 0) | ((uint32_t)(lsc) << 4) | ((uint32_t)(oth) << 8))

#define MALI_GPU_L2_READY_LO                  0x0160u
#define MALI_GPU_L2_READY_HI                  0x0164u
#define MALI_GPU_L2_PWRON_LO                  0x01A0u
#define MALI_GPU_L2_PWRON_HI                  0x01A4u
#define MALI_GPU_L2_PWROFF_LO                 0x01E0u
#define MALI_GPU_L2_PWROFF_HI                 0x01E4u
#define MALI_GPU_L2_PWRTRANS_LO               0x0220u
#define MALI_GPU_L2_PWRTRANS_HI               0x0224u

#ifndef MALI_GPU_COHERENCY_PROTOCOL
#define MALI_GPU_COHERENCY_PROTOCOL           0x0304u
#endif
#ifndef MALI_GPU_COHERENCY_NONE
#define MALI_GPU_COHERENCY_NONE               31u
#endif

#define MTK_MALI_GPU_PAGE_SIZE                4096u
#define MTK_MALI_GPU_PAGE_MASK                0xFFFULL
#define MTK_MALI_HOST_PAGE_SIZE               16384u

/*
 * Platform operations table (used directly in host tests; optional override in kernel,
 * defaulting to XNU native primitives when ops == NULL).
 */
struct mtk_mali_p2_ops {
	void *ctx;
	uintptr_t mali_mmio_base;

	/* MMIO register access (offset relative to mali_mmio_base) */
	uint32_t (*mmio_rd32)(void *ctx, uint32_t offset);
	void (*mmio_wr32)(void *ctx, uint32_t offset, uint32_t val);

	/* Normal wired host memory allocation (size is a multiple of 16 KiB host page) */
	void *(*alloc_wired)(void *ctx, size_t size);
	void (*free_wired)(void *ctx, void *ptr, size_t size);
	uint64_t (*virt_to_phys)(void *ctx, const void *ptr);

	/* Explicit PoC D-cache maintenance (non-coherent MT6897) */
	void (*cache_flush_poc)(void *ctx, const void *ptr, size_t size);
	void (*cache_inv_poc)(void *ctx, const void *ptr, size_t size);

	/* Metadata heap allocation (small control structs; never DMA'd by GPU) */
	void *(*zalloc_meta)(void *ctx, size_t size);
	void (*free_meta)(void *ctx, void *ptr, size_t size);

	/* Timing & logging */
	void (*delay_us)(void *ctx, uint32_t us);
	uint64_t (*now_us)(void *ctx);
	void (*log_line)(void *ctx, const char *msg);

	/* Optional external hardware hooks (e.g. GPUEB CMD_POWER_CONTROL(0) on teardown) */
	int (*gpueb_power_off)(void *ctx);
};

/* Memory barrier — strict full-system data synchronization barrier on ARM64 */
static inline void
mtk_mali_dsb_sy(void)
{
#if defined(__aarch64__) && !defined(MTK_MALI_P2_HOST_TEST)
	__asm__ volatile ("dsb sy" : : : "memory");
#else
	__asm__ volatile ("" : : : "memory");
#endif
}

/*
 * Plain volatile 32-bit / 64-bit loads & stores for uncached/WC CSF interface pages.
 * NEVER emits ARM64 LSE/LDXR/STXR exclusive/atomic instructions (zero SError risk).
 */
static inline uint32_t
mtk_mali_plain_rd32(const volatile uint32_t *ptr)
{
	return *ptr;
}

static inline void
mtk_mali_plain_wr32(volatile uint32_t *ptr, uint32_t val)
{
	*ptr = val;
}

static inline uint64_t
mtk_mali_plain_rd64(const volatile uint64_t *ptr)
{
	return *ptr;
}

static inline void
mtk_mali_plain_wr64(volatile uint64_t *ptr, uint64_t val)
{
	*ptr = val;
}

static inline uint32_t
mtk_mali_p2_rd32(const struct mtk_mali_p2_ops *ops, uint32_t offset)
{
	if (ops && ops->mmio_rd32) {
		return ops->mmio_rd32(ops->ctx, offset);
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	if (ops && ops->mali_mmio_base != 0) {
		return *(const volatile uint32_t *)(ops->mali_mmio_base + (uintptr_t)offset);
	}
#endif
	return 0u;
}

static inline void
mtk_mali_p2_wr32(const struct mtk_mali_p2_ops *ops, uint32_t offset, uint32_t val)
{
	if (ops && ops->mmio_wr32) {
		ops->mmio_wr32(ops->ctx, offset, val);
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	if (ops && ops->mali_mmio_base != 0) {
		*(volatile uint32_t *)(ops->mali_mmio_base + (uintptr_t)offset) = val;
		mtk_mali_dsb_sy();
	}
#else
	(void)offset;
	(void)val;
#endif
}

/* Aligned 32-bit lo-then-hi 64-bit MMIO access (Device-nGnRnE safe on MT6897) */
static inline void
mtk_mali_p2_wr64(const struct mtk_mali_p2_ops *ops, uint32_t offset, uint64_t val)
{
	mtk_mali_p2_wr32(ops, offset, (uint32_t)(val & 0xFFFFFFFFULL));
	mtk_mali_p2_wr32(ops, offset + 4u, (uint32_t)(val >> 32));
}

static inline uint64_t
mtk_mali_p2_rd64(const struct mtk_mali_p2_ops *ops, uint32_t offset)
{
	uint64_t lo = (uint64_t)mtk_mali_p2_rd32(ops, offset);
	uint64_t hi = (uint64_t)mtk_mali_p2_rd32(ops, offset + 4u);
	return lo | (hi << 32);
}

static inline void *
mtk_mali_p2_alloc_wired(const struct mtk_mali_p2_ops *ops, size_t size)
{
	if (size == 0) {
		return NULL;
	}
	if (ops && ops->alloc_wired) {
		return ops->alloc_wired(ops->ctx, size);
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	{
		vm_offset_t addr = 0;
		size_t aligned = (size + (MTK_MALI_HOST_PAGE_SIZE - 1u)) &
		    ~((size_t)MTK_MALI_HOST_PAGE_SIZE - 1u);
		if (kmem_alloc(kernel_map, &addr, aligned,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		return (void *)addr;
	}
#else
	return NULL;
#endif
}

static inline void
mtk_mali_p2_free_wired(const struct mtk_mali_p2_ops *ops, void *ptr, size_t size)
{
	if (!ptr || size == 0) {
		return;
	}
	if (ops && ops->free_wired) {
		ops->free_wired(ops->ctx, ptr, size);
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	{
		size_t aligned = (size + (MTK_MALI_HOST_PAGE_SIZE - 1u)) &
		    ~((size_t)MTK_MALI_HOST_PAGE_SIZE - 1u);
		kmem_free(kernel_map, (vm_offset_t)ptr, aligned, KMF_NONE);
	}
#endif
}

static inline uint64_t
mtk_mali_p2_virt_to_phys(const struct mtk_mali_p2_ops *ops, const void *ptr)
{
	if (!ptr) {
		return 0ULL;
	}
	if (ops && ops->virt_to_phys) {
		return ops->virt_to_phys(ops->ctx, ptr);
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	return kvtophys((vm_offset_t)ptr);
#else
	return 0ULL;
#endif
}

static inline void
mtk_mali_p2_cache_flush_poc(const struct mtk_mali_p2_ops *ops, const void *ptr, size_t size)
{
	if (!ptr || size == 0) {
		return;
	}
	if (ops && ops->cache_flush_poc) {
		ops->cache_flush_poc(ops->ctx, ptr, size);
		mtk_mali_dsb_sy();
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	FlushPoC_DcacheRegion((vm_offset_t)ptr, size);
	mtk_mali_dsb_sy();
#endif
}

static inline void
mtk_mali_p2_cache_inv_poc(const struct mtk_mali_p2_ops *ops, const void *ptr, size_t size)
{
	if (!ptr || size == 0) {
		return;
	}
	if (ops && ops->cache_inv_poc) {
		ops->cache_inv_poc(ops->ctx, ptr, size);
		mtk_mali_dsb_sy();
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	/*
	 * XNU arm64 osfmk/arm64/caches_asm.s exports FlushPoC_DcacheRegion (dc civac + dsb sy)
	 * and has no separate InvalidatePoC_DcacheRegion symbol. When called before reading
	 * GPU-written lines that the CPU has not dirtied, dc civac cleanly invalidates stale
	 * lines without writing back stale data.
	 */
	FlushPoC_DcacheRegion((vm_offset_t)ptr, size);
	mtk_mali_dsb_sy();
#endif
}

static inline void *
mtk_mali_p2_zalloc_meta(const struct mtk_mali_p2_ops *ops, size_t size)
{
	if (size == 0) {
		return NULL;
	}
	if (ops && ops->zalloc_meta) {
		return ops->zalloc_meta(ops->ctx, size);
	}
#ifdef MTK_MALI_P2_HOST_TEST
	return calloc(1u, size);
#elif defined(KERNEL)
	{
		vm_offset_t addr = 0;
		size_t aligned = (size + (MTK_MALI_HOST_PAGE_SIZE - 1u)) &
		    ~((size_t)MTK_MALI_HOST_PAGE_SIZE - 1u);
		if (kmem_alloc(kernel_map, &addr, aligned,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		return (void *)addr;
	}
#else
	return NULL;
#endif
}

static inline void
mtk_mali_p2_free_meta(const struct mtk_mali_p2_ops *ops, void *ptr, size_t size)
{
	if (!ptr || size == 0) {
		return;
	}
	if (ops && ops->free_meta) {
		ops->free_meta(ops->ctx, ptr, size);
		return;
	}
#ifdef MTK_MALI_P2_HOST_TEST
	free(ptr);
#elif defined(KERNEL)
	{
		size_t aligned = (size + (MTK_MALI_HOST_PAGE_SIZE - 1u)) &
		    ~((size_t)MTK_MALI_HOST_PAGE_SIZE - 1u);
		kmem_free(kernel_map, (vm_offset_t)ptr, aligned, KMF_NONE);
	}
#endif
}

static inline void
mtk_mali_p2_delay_us(const struct mtk_mali_p2_ops *ops, uint32_t us)
{
	if (ops && ops->delay_us) {
		ops->delay_us(ops->ctx, us);
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	delay(us);
#else
	(void)us;
#endif
}

static inline uint64_t
mtk_mali_p2_now_us(const struct mtk_mali_p2_ops *ops)
{
	if (ops && ops->now_us) {
		return ops->now_us(ops->ctx);
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	{
		uint64_t abstime = 0;
		uint64_t ns = 0;
		clock_get_uptime(&abstime);
		absolutetime_to_nanoseconds(abstime, &ns);
		return ns / 1000ULL;
	}
#else
	return 0ULL;
#endif
}

static inline void
mtk_mali_p2_log(const struct mtk_mali_p2_ops *ops, const char *msg)
{
	if (!msg) {
		return;
	}
	if (ops && ops->log_line) {
		ops->log_line(ops->ctx, msg);
		return;
	}
#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
	printf("%s\n", msg);
#endif
}

void mtk_mali_p2_logf(const struct mtk_mali_p2_ops *ops, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static inline size_t
mtk_mali_round_up_size(size_t val, size_t align)
{
	if (align == 0 || (align & (align - 1u)) != 0) {
		return val;
	}
	if (val > SIZE_MAX - (align - 1u)) {
		return 0;
	}
	return (val + (align - 1u)) & ~(align - 1u);
}

#endif /* _HAKIOS_MTK_MALI_P2_PLATFORM_H_ */
