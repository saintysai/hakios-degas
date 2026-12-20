/* SPDX-License-Identifier: MIT */
/*
 * HakiOS-degas BoardPanthor: IOService "HakiosPanthor" & "HakiosPanthorUserClient"
 *
 * Implements the Arm Mali-G615 (Valhall v11.8 CSF / Panthor) DRM UAPI over
 * Darwin 27 (XNU 12377) IOKit, ABI-locked to Mesa hakios-drm:
 *   - Service name:            "HakiosPanthor"
 *   - UserClient class:        "HakiosPanthorUserClient"
 *   - Selectors:               0x09 (GEM_CLOSE), 0x40..0x50 (Panthor CSF),
 *                              0x70..0x78 & 0xbf..0xcd (Binary/Timeline Syncobj),
 *                              0x7c (SurfaceSeq), 0x7d (WaitSeq), 0x7e (IOSurface),
 *                              0x7f (Show)
 *   - clientMemoryForType():   0xfffffffeU -> RO 4 KiB CSF_GPU_LATEST_FLUSH_ID (0x13010000)
 *                              bo_handle   -> RW/RO IOMemoryDescriptor for client BO
 */

#include "BoardPanthor.h"

#if defined(BOARD_PANTHOR_HOST_TEST)

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PANTHOR_PAGE_SIZE      16384ULL
#define PANTHOR_PAGE_MASK      (PANTHOR_PAGE_SIZE - 1ULL)

typedef int            PanthorIOReturn;
typedef uint32_t       PanthorOptionBits;
typedef struct panthor_host_mem_desc PanthorMemDesc;
typedef struct panthor_host_surface_desc PanthorSurface;

#elif defined(KERNEL)

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/sched_prim.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <sys/systm.h>

#include "MiniIOSurface.h"

extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern "C" void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width,
    uint32_t height, uint32_t rowBytes);
extern "C" int  proc_selfpid(void);
extern "C" void proc_selfname(char *buf, int size);

#define PANTHOR_PAGE_SIZE      ((uint64_t)PAGE_SIZE)
#define PANTHOR_PAGE_MASK      ((uint64_t)PAGE_MASK)

typedef IOReturn             PanthorIOReturn;
typedef IOOptionBits         PanthorOptionBits;
typedef IOMemoryDescriptor   PanthorMemDesc;
typedef MiniIOSurface        PanthorSurface;

#else
#error "BoardPanthor.cpp requires either KERNEL or BOARD_PANTHOR_HOST_TEST"
#endif

/* =========================================================================
 * Client Capacity Limits & Constants
 * ========================================================================= */
#define PANTHOR_MAX_BOS              8192U
#define PANTHOR_MAX_VMS              64U
#define PANTHOR_MAX_GROUPS           32U
#define PANTHOR_MAX_HEAPS            64U
#define PANTHOR_MAX_SYNCOBJS         1024U
#define PANTHOR_MAX_QUEUES_PER_GROUP 32U
#define PANTHOR_MAX_ARRAY_OPS        1024U
#define PANTHOR_MAX_SYNC_OPS         256U
#define PANTHOR_MAX_BO_SIZE          (4ULL << 30)   /* 4 GiB (Run 9A) */
#define PANTHOR_HEAP_CHUNK_MIN       (128U << 10)   /* 128 KiB */
#define PANTHOR_HEAP_CHUNK_MAX       (8U << 20)     /* 8 MiB */
#define PANTHOR_BO_LABEL_MAX         64U
#define PANTHOR_SYNC_WAIT_CAP_NS     (5000000000ULL) /* 5 s internal syncop wait cap */
#define PANTHOR_VA_BITS_MAX          48U
#define PANTHOR_FULL_VA_LIMIT        (1ULL << PANTHOR_VA_BITS_MAX)

/* =========================================================================
 * Platform Abstraction Layer (XNU 12377 vs Host ASan/UBSan Test Harness)
 * ========================================================================= */
#if defined(BOARD_PANTHOR_HOST_TEST)

struct panthor_lock {
	pthread_mutex_t mtx;
	pthread_cond_t  cond;
	bool            initialized;
};

static pthread_mutex_t gHostSurfMtx = PTHREAD_MUTEX_INITIALIZER;
static struct panthor_host_surface_desc gHostSurfaces[64];
static bool gHostSurfaceUsed[64];
static uint32_t gHostLiveMemDescs = 0;
static uint32_t gHostLiveSurfaceHolds = 0;
static uint64_t gHostNextSynthPa = 0x180000000ULL; /* >4 GiB PA exercises 40-bit PA path */
static bool gHostFaultCopyin = false;
static bool gHostFaultCopyout = false;
static bool gHostFailAllocMem = false;
static uint64_t gHostDcacheFlushCalls = 0;
static uint64_t gHostDcacheFlushBytes = 0;

static inline bool
panthor_lock_init(struct panthor_lock *l)
{
	pthread_condattr_t attr;
	if (pthread_mutex_init(&l->mtx, NULL) != 0) {
		return false;
	}
	if (pthread_condattr_init(&attr) != 0) {
		pthread_mutex_destroy(&l->mtx);
		return false;
	}
	(void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	int rc = pthread_cond_init(&l->cond, &attr);
	pthread_condattr_destroy(&attr);
	if (rc != 0) {
		pthread_mutex_destroy(&l->mtx);
		return false;
	}
	l->initialized = true;
	return true;
}

static inline void
panthor_lock_destroy(struct panthor_lock *l)
{
	if (l->initialized) {
		pthread_cond_destroy(&l->cond);
		pthread_mutex_destroy(&l->mtx);
		l->initialized = false;
	}
}

static inline void
panthor_lock_acquire(struct panthor_lock *l)
{
	pthread_mutex_lock(&l->mtx);
}

static inline void
panthor_lock_release(struct panthor_lock *l)
{
	pthread_mutex_unlock(&l->mtx);
}

static inline void
panthor_lock_broadcast(struct panthor_lock *l, void *event)
{
	(void)event;
	pthread_cond_broadcast(&l->cond);
}

static uint64_t
panthor_now_ns(const struct mtk_panthor_backend_ops *ops)
{
	if (ops != NULL && ops->now_monotonic_ns != NULL) {
		return ops->now_monotonic_ns(ops->ctx);
	}
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool
panthor_lock_sleep_until_ns(struct panthor_lock *l, void *event, uint64_t abs_deadline_ns)
{
	(void)event;
	struct timespec ts;
	ts.tv_sec = (time_t)(abs_deadline_ns / 1000000000ULL);
	ts.tv_nsec = (long)(abs_deadline_ns % 1000000000ULL);
	int rc = pthread_cond_timedwait(&l->cond, &l->mtx, &ts);
	return rc == ETIMEDOUT;
}

template <typename T>
static inline T *
panthor_alloc_zero(size_t count)
{
	return static_cast<T *>(calloc(count, sizeof(T)));
}

template <typename T>
static inline void
panthor_free_arr(T *ptr, size_t count)
{
	(void)count;
	free(ptr);
}

static inline int
panthor_copyin(uint64_t uaddr, void *kaddr, size_t len)
{
	if (len == 0) {
		return 0;
	}
	if (gHostFaultCopyin || uaddr == 0) {
		return EFAULT;
	}
	memcpy(kaddr, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
	return 0;
}

static inline int
panthor_copyout(const void *kaddr, uint64_t uaddr, size_t len)
{
	if (len == 0) {
		return 0;
	}
	if (gHostFaultCopyout || uaddr == 0) {
		return EFAULT;
	}
	memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(uaddr)), kaddr, len);
	return 0;
}

static inline void
panthor_mem_retain(PanthorMemDesc *mem)
{
	if (mem != NULL) {
		__atomic_fetch_add(&mem->refcnt, 1U, __ATOMIC_RELAXED);
	}
}

static inline void
panthor_mem_release(PanthorMemDesc *mem)
{
	if (mem == NULL) {
		return;
	}
	uint32_t prev = __atomic_fetch_sub(&mem->refcnt, 1U, __ATOMIC_ACQ_REL);
	if (prev == 1U) {
		if (mem->owns_backing && mem->backing_mem != NULL) {
			free(mem->backing_mem);
		}
		free(mem);
		__atomic_fetch_sub(&gHostLiveMemDescs, 1U, __ATOMIC_RELAXED);
	}
}

static inline void
panthor_mem_complete(PanthorMemDesc *mem)
{
	(void)mem;
}

static PanthorMemDesc *
panthor_mem_create_bo(uint64_t size, uint32_t create_flags, void **out_kva,
    uint64_t *phys_pages, uint32_t page_count, bool *out_prepared)
{
	if (gHostFailAllocMem) {
		return NULL;
	}
	PanthorMemDesc *mem = static_cast<PanthorMemDesc *>(calloc(1, sizeof(*mem)));
	if (mem == NULL) {
		return NULL;
	}
	void *buf = calloc(1, (size_t)size);
	if (buf == NULL) {
		free(mem);
		return NULL;
	}
	uint64_t base_pa = __atomic_fetch_add(&gHostNextSynthPa, size, __ATOMIC_RELAXED);
	mem->refcnt = 1U;
	mem->is_physical = false;
	mem->phys_addr = base_pa;
	mem->length = size;
	mem->direction = kIODirectionInOut;
	mem->cache_options = (create_flags & DRM_PANTHOR_BO_WB_MMAP) ?
	    kIOMapCopybackCache : kIOMapWriteCombineCache;
	mem->backing_mem = buf;
	mem->owns_backing = true;
	__atomic_fetch_add(&gHostLiveMemDescs, 1U, __ATOMIC_RELAXED);
	for (uint32_t i = 0; i < page_count; i++) {
		phys_pages[i] = base_pa + (uint64_t)i * MTK_PANTHOR_GPU_PAGE_SIZE;
	}
	if (out_kva != NULL) {
		*out_kva = buf;
	}
	if (out_prepared != NULL) {
		*out_prepared = false;
	}
	return mem;
}

static PanthorMemDesc *
panthor_mem_create_phys_ro(uint64_t phys_addr, uint64_t length)
{
	if (gHostFailAllocMem) {
		return NULL;
	}
	PanthorMemDesc *mem = static_cast<PanthorMemDesc *>(calloc(1, sizeof(*mem)));
	if (mem == NULL) {
		return NULL;
	}
	mem->refcnt = 1U;
	mem->is_physical = true;
	mem->phys_addr = phys_addr;
	mem->length = length;
	mem->direction = kIODirectionIn;
	mem->cache_options = kIOMapReadOnly | kIOMapInhibitCache;
	mem->backing_mem = NULL;
	mem->owns_backing = false;
	__atomic_fetch_add(&gHostLiveMemDescs, 1U, __ATOMIC_RELAXED);
	return mem;
}

static PanthorSurface *
panthor_surface_copy(uint32_t sid)
{
	PanthorSurface *found = NULL;
	pthread_mutex_lock(&gHostSurfMtx);
	for (uint32_t i = 0; i < 64; i++) {
		if (gHostSurfaceUsed[i] && gHostSurfaces[i].sid == sid) {
			gHostSurfaces[i].active_holds++;
			__atomic_fetch_add(&gHostLiveSurfaceHolds, 1U, __ATOMIC_RELAXED);
			found = &gHostSurfaces[i];
			break;
		}
	}
	pthread_mutex_unlock(&gHostSurfMtx);
	return found;
}

static void
panthor_surface_drop(PanthorSurface *s)
{
	if (s == NULL) {
		return;
	}
	pthread_mutex_lock(&gHostSurfMtx);
	if (s->active_holds > 0) {
		s->active_holds--;
		__atomic_fetch_sub(&gHostLiveSurfaceHolds, 1U, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&gHostSurfMtx);
}

static PanthorMemDesc *
panthor_surface_make_mem(PanthorSurface *s, uint64_t aligned_size, void **out_kva,
    uint64_t *phys_pages, uint32_t page_count, bool *out_read_only)
{
	if (gHostFailAllocMem) {
		return NULL;
	}
	PanthorMemDesc *mem = static_cast<PanthorMemDesc *>(calloc(1, sizeof(*mem)));
	if (mem == NULL) {
		return NULL;
	}
	uint64_t base_pa = s->phys_base != 0 ? s->phys_base :
	    __atomic_fetch_add(&gHostNextSynthPa, aligned_size, __ATOMIC_RELAXED);
	mem->refcnt = 1U;
	mem->is_physical = false;
	mem->is_subrange = !s->client_backed;
	mem->phys_addr = base_pa;
	mem->length = aligned_size;
	mem->direction = s->client_read_only ? kIODirectionOut : kIODirectionInOut;
	mem->cache_options = s->client_read_only ?
	    (kIOMapReadOnly | kIOMapCopybackCache) : kIOMapCopybackCache;
	mem->backing_mem = s->pixels;
	mem->owns_backing = false;
	__atomic_fetch_add(&gHostLiveMemDescs, 1U, __ATOMIC_RELAXED);
	for (uint32_t i = 0; i < page_count; i++) {
		phys_pages[i] = base_pa + (uint64_t)i * MTK_PANTHOR_GPU_PAGE_SIZE;
	}
	if (out_kva != NULL) {
		*out_kva = s->pixels;
	}
	if (out_read_only != NULL) {
		*out_read_only = s->client_read_only;
	}
	return mem;
}

static void
panthor_surface_fill_info(PanthorSurface *s, uint64_t aligned_size, struct hakios_drm_surface *req)
{
	req->size = aligned_size;
	req->offset = s->offset;
	req->row_bytes = s->bytes_per_row;
	req->width = s->width;
	req->height = s->height;
	req->pixel_format = s->pixel_format;
	req->planes = s->plane_count;
}

static uint64_t
panthor_surface_alloc_size(const PanthorSurface *s)
{
	return s->alloc_size;
}

static void
panthor_surface_record_seq(PanthorSurface *s, uint64_t seq)
{
	pthread_mutex_lock(&gHostSurfMtx);
	s->drawn = (uint32_t)seq;
	s->last_seq = seq;
	pthread_mutex_unlock(&gHostSurfMtx);
}

static __attribute__((unused)) uint64_t
panthor_surface_get_drawn_seq(PanthorSurface *s)
{
	uint64_t seq = 0ULL;
	if (s != NULL) {
		pthread_mutex_lock(&gHostSurfMtx);
		seq = (s->last_seq != 0ULL) ? s->last_seq : (uint64_t)s->drawn;
		pthread_mutex_unlock(&gHostSurfMtx);
	}
	return seq;
}

static uint32_t
panthor_surface_get_seed(const PanthorSurface *s)
{
	return s != NULL ? __atomic_load_n(&s->seed, __ATOMIC_ACQUIRE) : 0U;
}

static uint32_t
panthor_surface_get_cpu_gen(const PanthorSurface *s)
{
	return s != NULL ? __atomic_load_n(&s->cpu_write_gen, __ATOMIC_ACQUIRE) : 0U;
}

static void
panthor_surface_refresh_if_snapshot(PanthorSurface *s, PanthorMemDesc *mem)
{
	(void)s;
	(void)mem;
}

static void
panthor_dcache_flush(void *kva, uint64_t offset, uint64_t size)
{
	(void)kva;
	(void)offset;
	if (size != 0ULL) {
		__atomic_fetch_add(&gHostDcacheFlushCalls, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gHostDcacheFlushBytes, size, __ATOMIC_RELAXED);
	}
}

static void
panthor_dcache_flush_pa(uint64_t pa, uint32_t len)
{
	(void)pa;
	if (len != 0U) {
		__atomic_fetch_add(&gHostDcacheFlushCalls, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gHostDcacheFlushBytes, (uint64_t)len, __ATOMIC_RELAXED);
	}
}

static inline void
panthor_dsb_sy(void)
{
}

static void
panthor_log(const char *fmt, ...)
{
	(void)fmt;
}

#else /* KERNEL (XNU 12377) */

struct panthor_lock {
	IOLock *lock;
};

static inline bool
panthor_lock_init(struct panthor_lock *l)
{
	l->lock = IOLockAlloc();
	return l->lock != NULL;
}

static inline void
panthor_lock_destroy(struct panthor_lock *l)
{
	if (l->lock != NULL) {
		IOLockFree(l->lock);
		l->lock = NULL;
	}
}

static inline void
panthor_lock_acquire(struct panthor_lock *l)
{
	IOLockLock(l->lock);
}

static inline void
panthor_lock_release(struct panthor_lock *l)
{
	IOLockUnlock(l->lock);
}

static inline void
panthor_lock_broadcast(struct panthor_lock *l, void *event)
{
	IOLockWakeup(l->lock, event, false);
}

static uint64_t
panthor_now_ns(const struct mtk_panthor_backend_ops *ops)
{
	if (ops != NULL && ops->now_monotonic_ns != NULL) {
		return ops->now_monotonic_ns(ops->ctx);
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static bool
panthor_lock_sleep_until_ns(struct panthor_lock *l, void *event, uint64_t abs_deadline_ns)
{
	uint64_t now_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	if (abs_deadline_ns <= now_ns) {
		return true;
	}
	uint64_t delta_ns = abs_deadline_ns - now_ns;
	uint64_t delta_abs = 0;
	nanoseconds_to_absolutetime(delta_ns, &delta_abs);
	uint64_t deadline_abs = mach_absolute_time() + delta_abs;
	int wait_res = IOLockSleepDeadline(l->lock, event, deadline_abs, THREAD_ABORTSAFE);
	return wait_res == THREAD_TIMED_OUT;
}

template <typename T>
static inline T *
panthor_alloc_zero(size_t count)
{
	return IONewZero(T, count);
}

template <typename T>
static inline void
panthor_free_arr(T *ptr, size_t count)
{
	if (ptr != NULL) {
		IODelete(ptr, T, count);
	}
}

static inline void *
panthor_malloc_bytes(size_t bytes)
{
	void *p = IOMallocData(bytes);
	if (p != NULL) {
		bzero(p, bytes);
	}
	return p;
}

static inline void
panthor_free_bytes(void *ptr, size_t bytes)
{
	if (ptr != NULL) {
		IOFreeData(ptr, bytes);
	}
}

static inline int
panthor_copyin(uint64_t uaddr, void *kaddr, size_t len)
{
	if (len == 0) {
		return 0;
	}
	return copyin((user_addr_t)uaddr, kaddr, len);
}

static inline int
panthor_copyout(const void *kaddr, uint64_t uaddr, size_t len)
{
	if (len == 0) {
		return 0;
	}
	return copyout(kaddr, (user_addr_t)uaddr, len);
}

static inline void
panthor_mem_retain(PanthorMemDesc *mem)
{
	if (mem != NULL) {
		mem->retain();
	}
}

static inline void
panthor_mem_release(PanthorMemDesc *mem)
{
	if (mem != NULL) {
		mem->release();
	}
}

static inline void
panthor_mem_complete(PanthorMemDesc *mem)
{
	if (mem != NULL) {
		mem->complete();
	}
}

static void panthor_dcache_flush(void *kva, uint64_t offset, uint64_t size);

static inline void
panthor_dsb_sy(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
panthor_extract_phys_pages(IOMemoryDescriptor *mem, uint64_t base_offset,
    uint64_t size, uint64_t *phys_pages, uint32_t page_count)
{
	for (uint32_t i = 0; i < page_count; i++) {
		uint64_t off = base_offset + (uint64_t)i * MTK_PANTHOR_GPU_PAGE_SIZE;
		IOByteCount seg_len = 0;
		addr64_t phys = mem->getPhysicalSegment((IOByteCount)off, &seg_len,
		    kIOMemoryMapperNone);
		if (phys == 0 || seg_len == 0) {
			return false;
		}
		phys_pages[i] = (uint64_t)phys;
	}
	(void)size;
	return true;
}

static PanthorMemDesc *
panthor_mem_create_bo(uint64_t size, uint32_t create_flags, void **out_kva,
    uint64_t *phys_pages, uint32_t page_count, bool *out_prepared)
{
	IOOptionBits opts = (IOOptionBits)kIODirectionInOut |
	    (IOOptionBits)kIOMemoryPageable |
	    (((create_flags & (uint32_t)DRM_PANTHOR_BO_WB_MMAP) != 0) ?
	        (IOOptionBits)kIOMapCopybackCache : (IOOptionBits)kIOMapWriteCombineCache);
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
	    NULL, opts, (vm_size_t)size, PAGE_SIZE);
	if (buf == NULL) {
		return NULL;
	}
	if (buf->prepare() != kIOReturnSuccess) {
		buf->release();
		return NULL;
	}
	IOMemoryMap *zero_map = buf->map(kIOMapAnywhere | kIOMapDefaultCache);
	if (zero_map == NULL) {
		buf->complete();
		buf->release();
		return NULL;
	}
	void *zero_va = (void *)zero_map->getVirtualAddress();
	bzero(zero_va, (size_t)size);
	panthor_dcache_flush(zero_va, 0, size);
	panthor_dsb_sy();
	zero_map->release();
	if (!panthor_extract_phys_pages(buf, 0, size, phys_pages, page_count)) {
		buf->complete();
		buf->release();
		return NULL;
	}
	if (out_kva != NULL) {
		*out_kva = NULL;
	}
	if (out_prepared != NULL) {
		*out_prepared = true;
	}
	return buf;
}

static PanthorMemDesc *
panthor_mem_create_phys_ro(uint64_t phys_addr, uint64_t length)
{
	return IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)phys_addr, (IOByteCount)length, kIODirectionIn);
}

static PanthorSurface *
panthor_surface_copy(uint32_t sid)
{
	return MiniIOSurfaceCopy(sid);
}

static void
panthor_surface_drop(PanthorSurface *s)
{
	if (s != NULL) {
		MiniIOSurfaceDrop(s);
	}
}

static PanthorMemDesc *
panthor_surface_make_mem(PanthorSurface *s, uint64_t aligned_size, void **out_kva,
    uint64_t *phys_pages, uint32_t page_count, bool *out_read_only)
{
	IOMemoryDescriptor *mem = NULL;
	bool ro = false;

	if (s->client == NULL) {
		/* Standard kernel-backed MiniIOSurface: shared state at page 0, pixels at PAGE_SIZE */
		mem = IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE,
		    (IOByteCount)aligned_size, kIODirectionInOut);
		if (mem == NULL) {
			return NULL;
		}
		if (!panthor_extract_phys_pages(s->memory, PAGE_SIZE, aligned_size,
		    phys_pages, page_count)) {
			mem->release();
			return NULL;
		}
		if (out_kva != NULL) {
			*out_kva = s->kbase != NULL ? (s->kbase + PAGE_SIZE) : NULL;
		}
	} else if (s->snapshot != NULL) {
		/* Client-backed surface with snapshot copy (matches BoardGPU.cpp) */
		s->refreshSnapshot();
		IOBufferMemoryDescriptor *snap = s->snapshot;
		if ((uint64_t)snap->getLength() < aligned_size) {
			return NULL;
		}
		if (!panthor_extract_phys_pages(snap, 0, aligned_size, phys_pages, page_count)) {
			return NULL;
		}
		snap->retain();
		mem = snap;
		if (out_kva != NULL) {
			*out_kva = snap->getBytesNoCopy();
		}
	} else {
		/* Direct client-backed surface pages */
		ro = s->clientReadOnly;
		if (!panthor_extract_phys_pages(s->client, 0, aligned_size,
		    phys_pages, page_count)) {
			return NULL;
		}
		s->client->retain();
		mem = s->client;
		if (out_kva != NULL) {
			*out_kva = s->kpixels;
		}
	}

	if (out_read_only != NULL) {
		*out_read_only = ro;
	}
	return mem;
}

static void
panthor_surface_fill_info(PanthorSurface *s, uint64_t aligned_size, struct hakios_drm_surface *req)
{
	req->size = aligned_size;
	req->offset = s->info.offset;
	req->row_bytes = s->info.bytesPerRow;
	req->width = s->info.width;
	req->height = s->info.height;
	req->pixel_format = s->info.pixelFormat;
	req->planes = s->info.planeCount;
}

static uint64_t
panthor_surface_alloc_size(const PanthorSurface *s)
{
	return (uint64_t)s->info.allocSize;
}

static void
panthor_surface_record_seq(PanthorSurface *s, uint64_t seq)
{
	if (s == NULL) {
		return;
	}
	__atomic_store_n(&s->drawn, (uint32_t)seq, __ATOMIC_RELEASE);
	thread_wakeup((event_t)(uintptr_t)s);
}

static __attribute__((unused)) uint64_t
panthor_surface_get_drawn_seq(const PanthorSurface *s)
{
	uint32_t d = (s != NULL) ? s->drawn : 0U;
	return (d != 0U && d != 0xFFFFFFFFU) ? (uint64_t)d : 0ULL;
}

static uint32_t
panthor_surface_get_seed(const PanthorSurface *s)
{
	return (s != NULL && s->kbase != NULL) ?
	    __atomic_load_n(&s->shared()->seed, __ATOMIC_ACQUIRE) : 0U;
}

static uint32_t
panthor_surface_get_cpu_gen(const PanthorSurface *s)
{
	return (s != NULL) ?
	    __atomic_load_n(&s->cpuWriteGen, __ATOMIC_ACQUIRE) : 0U;
}

static void
panthor_surface_refresh_if_snapshot(PanthorSurface *s, PanthorMemDesc *mem)
{
	if (s != NULL && s->snapshot != NULL && mem == s->snapshot) {
		s->refreshSnapshot();
	}
}

static void
panthor_dcache_flush(void *kva, uint64_t offset, uint64_t size)
{
	if (kva == NULL || size == 0) {
		return;
	}
	uint64_t addr = (uint64_t)(uintptr_t)kva + offset;
	uint64_t rem = size;
	while (rem > 0) {
		unsigned chunk = rem > 0x10000000ULL ? 0x10000000U : (unsigned)rem;
		flush_dcache64((addr64_t)addr, chunk, 0);
		addr += chunk;
		rem -= chunk;
	}
}

static void
panthor_dcache_flush_pa(uint64_t pa, uint32_t len)
{
	if (pa == 0ULL || len == 0U) {
		return;
	}
	flush_dcache64((addr64_t)pa, (unsigned)len, TRUE);
}

#define panthor_log(fmt, ...) IOLog(fmt, ##__VA_ARGS__)

#endif /* BOARD_PANTHOR_HOST_TEST / KERNEL */

/* =========================================================================
 * Helper Utilities
 * ========================================================================= */
static inline bool
panthor_round_page(uint64_t in_size, uint64_t *out_size)
{
	if (in_size == 0 || in_size > PANTHOR_MAX_BO_SIZE) {
		return false;
	}
	if (in_size > UINT64_MAX - PANTHOR_PAGE_MASK) {
		return false;
	}
	uint64_t aligned = (in_size + PANTHOR_PAGE_MASK) & ~PANTHOR_PAGE_MASK;
	if (aligned == 0 || aligned > PANTHOR_MAX_BO_SIZE) {
		return false;
	}
	*out_size = aligned;
	return true;
}

static inline uint32_t
panthor_popcount64(uint64_t v)
{
	return (uint32_t)__builtin_popcountll((unsigned long long)v);
}

static PanthorIOReturn
panthor_status_to_ioreturn(int err)
{
	switch (err) {
	case MTK_PANTHOR_OK:
		return kIOReturnSuccess;
	case MTK_PANTHOR_ERR_NOMEM:
		return kIOReturnNoMemory;
	case MTK_PANTHOR_ERR_INVAL:
		return kIOReturnBadArgument;
	case MTK_PANTHOR_ERR_NOENT:
		return kIOReturnNotFound;
	case MTK_PANTHOR_ERR_TIMEDOUT:
		return kIOReturnTimeout;
	case MTK_PANTHOR_ERR_BUSY:
		return kIOReturnBusy;
	case MTK_PANTHOR_ERR_NOSYS:
		return kIOReturnUnsupported;
	case MTK_PANTHOR_ERR_PERM:
		return kIOReturnNotPermitted;
	case MTK_PANTHOR_ERR_FAULT:
		return kIOReturnVMError;
	default:
		return kIOReturnError;
	}
}

/* =========================================================================
 * Per-Client State Objects
 * ========================================================================= */
struct panthor_bo {
	uint32_t                      refcnt;
	uint32_t                      handle; /* 1..PANTHOR_MAX_BOS while open, 0 after GEM_CLOSE */
	uint32_t                      exclusive_vm_id;
	uint32_t                      create_flags;
	uint32_t                      extra_flags;
	bool                          read_only;
	bool                          prepared;
	uint32_t                      last_seed;
	uint32_t                      last_cpu_gen;
	uint64_t                      last_flush_ns;
	uint64_t                      bo_sync_cov_end;
	uint32_t                      bo_sync_cov_seed;
	uint32_t                      bo_sync_cov_gen;
	bool                          in_bo_cache;
	uint64_t                      cache_enter_seq;
	uint64_t                      last_surface_seq;
	PanthorMemDesc               *memory;
	PanthorSurface               *surface;
	struct panthor_bo            *flush_prev;
	struct panthor_bo            *flush_next;
	uint8_t                       flush_list_kind; /* 0=none, 1=surface, 2=wb_mmap */
	bool                          wb_gpu_written;
	struct mtk_panthor_bo_backing backing;
	char                          label[PANTHOR_BO_LABEL_MAX];
};

struct panthor_vm_mapping {
	struct panthor_vm_mapping *next;
	uint64_t                   va;
	uint64_t                   size;
	uint64_t                   bo_offset;
	uint32_t                   map_flags;
	struct panthor_bo         *bo; /* NULL for SPARSE mapping */
};

struct panthor_deferred_unmap_bo {
	struct panthor_deferred_unmap_bo *next;
	struct panthor_bo                *bo;
};

struct panthor_deferred_unmap {
	struct panthor_deferred_unmap    *next;
	uint64_t                          va;
	uint64_t                          size;
	uint64_t                          need_seq;
	struct panthor_deferred_unmap_bo *bos;
};

struct panthor_vm {
	uint32_t                       refcnt;
	uint32_t                       id; /* 1..PANTHOR_MAX_VMS while open, 0 after VM_DESTROY */
	uint32_t                       state;
	uint64_t                       user_va_range;
	uint64_t                       last_submitted_seq;
	uint64_t                       last_drained_seq;
	void                          *backend;
	struct panthor_vm_mapping     *mappings;
	struct panthor_deferred_unmap *deferred_unmaps;
};

struct panthor_group {
	uint32_t           handle;
	uint32_t           queue_count;
	uint32_t           state;
	uint32_t           fatal_queues;
	struct panthor_vm *vm;
	void              *backend;
};

struct panthor_tiler_heap {
	uint32_t           handle;
	struct panthor_vm *vm;
	void              *backend;
};

struct panthor_pending_signal {
	struct panthor_pending_signal *next;
	uint64_t                       seq;
	uint32_t                       handle;
	uint64_t                       dst_point;   /* 0 = binary, >0 = timeline point */
	uint64_t                       sync_gen;    /* matches panthor_syncobj.gen */
	void                          *grp_backend; /* producer group backend (Hazard 3) */
	uint32_t                       queue_index; /* producer queue index (Hazard 3) */
};

struct panthor_syncobj {
	bool     in_use;
	bool     signaled;
	uint64_t point;
	uint64_t last_submitted_point;
	uint64_t gen;
	bool     has_pending_seq;
	uint64_t pending_seq;
	uint64_t pending_point;
	void    *pending_grp;
	uint32_t pending_queue;
};

/*
 * Lock ordering invariant (strict, deadlock-free DAG):
 *   1. `st->lock` (outermost): protects BO, VM, Group, Heap tables & `flush_id_mem`. NEVER sleep under `lock`!
 *   2. `sched->lock` (backend): acquired by `st->ops.*`.
 *   3. `gPanthorSyncDispatchLock`: protects global active client registry (`gPanthorClients`) & pending signal mutations.
 *   4. `st->sync_lock` (innermost): protects `syncobjs[]`, `pending_signals`, & `sync_event`.
 *      May sleep ONLY when `st->lock`, `sched->lock`, and `gPanthorSyncDispatchLock` are NOT held!
 *      NEVER acquire `st->lock` or `sched->lock` inside `HakiosPanthorOnSeqComplete`!
 */
struct panthor_client_state {
	struct mtk_panthor_backend_ops ops;
	bool                           has_ops;

	struct panthor_lock            lock;
	struct panthor_lock            sync_lock;
	uint32_t                       sync_event;
	bool                           closed;

	struct panthor_client_state   *global_next;
	bool                           registered_global;
	struct panthor_pending_signal *pending_signals;

	struct panthor_bo            **bos;
	uint32_t                       next_bo_cursor;
	uint32_t                       live_bos;
	struct panthor_bo             *surface_bos_head;
	struct panthor_bo             *wb_bos_head;
	uint32_t                       wb_gpu_written_count;
	int32_t                        uc_refs;

	struct panthor_vm            **vms;
	uint32_t                       next_vm_cursor;
	uint32_t                       live_vms;

	struct panthor_group         **groups;
	uint32_t                       next_group_cursor;
	uint32_t                       live_groups;

	struct panthor_tiler_heap    **heaps;
	uint32_t                       next_heap_cursor;
	uint32_t                       live_heaps;

	struct panthor_syncobj        *syncobjs;
	uint32_t                       next_syncobj_cursor;
	uint32_t                       live_syncobjs;

	PanthorMemDesc                *flush_id_mem;
	uint64_t                       user_mmio_offset;
	uint64_t                       next_seq;
	uint64_t                       max_submitted_seq;
	int32_t                        owner_pid;
	char                           owner_name[32];
};

/* Global backend registration & async completion dispatch registry */
static struct mtk_panthor_backend_ops gPanthorOps;
static bool gPanthorOpsValid = false;
static struct panthor_client_state *gPanthorClients = NULL;
static volatile uint64_t gPanthorWaitCalls = 0ULL;
static volatile uint64_t gPanthorWaitTotalNs = 0ULL;

static inline void
panthor_record_wait_stat(uint64_t elapsed_ns)
{
#if defined(BOARD_PANTHOR_HOST_TEST)
	__atomic_fetch_add(&gPanthorWaitCalls, 1ULL, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gPanthorWaitTotalNs, elapsed_ns, __ATOMIC_RELAXED);
#else
	gPanthorWaitCalls = gPanthorWaitCalls + 1ULL;
	gPanthorWaitTotalNs = gPanthorWaitTotalNs + elapsed_ns;
#endif
}

static int
panthor_exec_wait_seq(const struct mtk_panthor_backend_ops *ops, uint64_t seq, int64_t timeout_ns)
{
	if (ops == NULL || ops->wait_seq == NULL) {
		return MTK_PANTHOR_OK;
	}
	if (timeout_ns <= 0LL) {
		return ops->wait_seq(ops->ctx, seq, 0LL);
	}
	int rc = ops->wait_seq(ops->ctx, seq, 0LL);
	if (rc == MTK_PANTHOR_OK) {
		return MTK_PANTHOR_OK;
	}
	uint64_t t0 = panthor_now_ns(ops);
	rc = ops->wait_seq(ops->ctx, seq, timeout_ns);
	uint64_t t1 = panthor_now_ns(ops);
	panthor_record_wait_stat((t1 > t0) ? (t1 - t0) : 0ULL);
	return rc;
}

extern "C" void
HakiosPanthorGetWaitStats(uint64_t *out_waits, uint64_t *out_total_ns)
{
#if defined(BOARD_PANTHOR_HOST_TEST)
	if (out_waits != NULL) {
		*out_waits = __atomic_load_n(&gPanthorWaitCalls, __ATOMIC_RELAXED);
	}
	if (out_total_ns != NULL) {
		*out_total_ns = __atomic_load_n(&gPanthorWaitTotalNs, __ATOMIC_RELAXED);
	}
#else
	if (out_waits != NULL) {
		*out_waits = gPanthorWaitCalls;
	}
	if (out_total_ns != NULL) {
		*out_total_ns = gPanthorWaitTotalNs;
	}
#endif
}

#if defined(BOARD_PANTHOR_HOST_TEST)
static pthread_mutex_t gPanthorSyncDispatchLock = PTHREAD_MUTEX_INITIALIZER;
static inline void panthor_sync_dispatch_lock(void) { pthread_mutex_lock(&gPanthorSyncDispatchLock); }
static inline void panthor_sync_dispatch_unlock(void) { pthread_mutex_unlock(&gPanthorSyncDispatchLock); }
static inline __attribute__((unused)) void panthor_sync_dispatch_ensure_lock(void) {}
#else
static IOLock *gPanthorSyncDispatchLock = NULL;
static inline void
panthor_sync_dispatch_ensure_lock(void)
{
	if (gPanthorSyncDispatchLock == NULL) {
		gPanthorSyncDispatchLock = IOLockAlloc();
		panthor_dsb_sy();
	}
}
static inline void
panthor_sync_dispatch_lock(void)
{
	panthor_sync_dispatch_ensure_lock();
	if (gPanthorSyncDispatchLock != NULL) {
		IOLockLock(gPanthorSyncDispatchLock);
	}
}
static inline void
panthor_sync_dispatch_unlock(void)
{
	if (gPanthorSyncDispatchLock != NULL) {
		IOLockUnlock(gPanthorSyncDispatchLock);
	}
}
#endif

/* =========================================================================
 * Versioned drm_panthor_obj_array Copy-In Helper
 * ========================================================================= */
template <typename T>
static PanthorIOReturn
panthor_copyin_obj_array_elem(const struct drm_panthor_obj_array *arr, uint32_t idx, T *out)
{
	if (arr->stride < sizeof(T) || arr->stride > 4096U || arr->array == 0) {
		return kIOReturnBadArgument;
	}
	uint64_t offset = (uint64_t)idx * (uint64_t)arr->stride;
	if (arr->array > UINT64_MAX - offset) {
		return kIOReturnBadArgument;
	}
	if (panthor_copyin(arr->array + offset, out, sizeof(T)) != 0) {
		return kIOReturnVMError;
	}
	/* Panthor UAPI contract: unknown trailing bytes in larger stride must be zero */
	if (arr->stride > sizeof(T)) {
		uint8_t tail[64];
		uint32_t rem = arr->stride - (uint32_t)sizeof(T);
		uint64_t tail_addr = arr->array + offset + sizeof(T);
		while (rem > 0) {
			uint32_t chunk = rem > sizeof(tail) ? (uint32_t)sizeof(tail) : rem;
			if (panthor_copyin(tail_addr, tail, chunk) != 0) {
				return kIOReturnVMError;
			}
			for (uint32_t b = 0; b < chunk; b++) {
				if (tail[b] != 0) {
					return kIOReturnBadArgument;
				}
			}
			tail_addr += chunk;
			rem -= chunk;
		}
	}
	return kIOReturnSuccess;
}

/* =========================================================================
 * Refcounted BO & VM Lifecycle Helpers (called with st->lock held)
 * ========================================================================= */
static struct panthor_bo *
panthor_bo_lookup_locked(struct panthor_client_state *st, uint32_t handle)
{
	if (handle == 0 || handle > PANTHOR_MAX_BOS || st->bos == NULL) {
		return NULL;
	}
	return st->bos[handle - 1U];
}

static void
panthor_bo_retain_locked(struct panthor_bo *bo)
{
	if (bo != NULL) {
		bo->refcnt++;
	}
}

static void
panthor_bo_flush_to_poc(struct panthor_bo *bo, uint64_t offset, uint64_t size)
{
	if (bo == NULL || size == 0ULL || offset >= bo->backing.size) {
		return;
	}
	if (size > bo->backing.size - offset) {
		size = bo->backing.size - offset;
	}
	if (bo->backing.kva != NULL) {
		panthor_dcache_flush(bo->backing.kva, offset, size);
	} else if (bo->backing.phys_pages != NULL && bo->backing.page_count > 0U) {
		uint64_t end = offset + size;
		uint32_t first_page = (uint32_t)(offset / MTK_PANTHOR_GPU_PAGE_SIZE);
		uint32_t last_page = (uint32_t)((end - 1ULL) / MTK_PANTHOR_GPU_PAGE_SIZE);
		if (last_page >= bo->backing.page_count) {
			last_page = bo->backing.page_count - 1U;
		}
		for (uint32_t p = first_page; p <= last_page; p++) {
			uint64_t page_start = (uint64_t)p * MTK_PANTHOR_GPU_PAGE_SIZE;
			uint64_t in_off = (offset > page_start) ? (offset - page_start) : 0ULL;
			uint64_t in_end = (end < page_start + MTK_PANTHOR_GPU_PAGE_SIZE) ?
			    (end - page_start) : (uint64_t)MTK_PANTHOR_GPU_PAGE_SIZE;
			uint32_t len = (uint32_t)(in_end - in_off);
			uint64_t pa = bo->backing.phys_pages[p];
			if (pa != 0ULL && len > 0U) {
				panthor_dcache_flush_pa(pa + in_off, len);
			}
		}
	}
	panthor_dsb_sy();
}

static void
panthor_bo_link_flush_list_locked(struct panthor_client_state *st, struct panthor_bo *bo, uint8_t kind)
{
	struct panthor_bo **head;
	if (bo == NULL || bo->flush_list_kind != 0U || (kind != 1U && kind != 2U)) {
		return;
	}
	head = (kind == 1U) ? &st->surface_bos_head : &st->wb_bos_head;
	bo->flush_prev = NULL;
	bo->flush_next = *head;
	if (*head != NULL) {
		(*head)->flush_prev = bo;
	}
	*head = bo;
	bo->flush_list_kind = kind;
}

static void
panthor_bo_unlink_flush_list_locked(struct panthor_client_state *st, struct panthor_bo *bo)
{
	struct panthor_bo **head;
	if (bo == NULL || bo->flush_list_kind == 0U) {
		return;
	}
	head = (bo->flush_list_kind == 1U) ? &st->surface_bos_head : &st->wb_bos_head;
	if (bo->flush_prev != NULL) {
		bo->flush_prev->flush_next = bo->flush_next;
	} else if (*head == bo) {
		*head = bo->flush_next;
	}
	if (bo->flush_next != NULL) {
		bo->flush_next->flush_prev = bo->flush_prev;
	}
	bo->flush_prev = NULL;
	bo->flush_next = NULL;
	bo->flush_list_kind = 0U;
	if (bo->wb_gpu_written) {
		bo->wb_gpu_written = false;
		uint32_t cur = __atomic_load_n(&st->wb_gpu_written_count, __ATOMIC_RELAXED);
		if (cur > 0U) {
			__atomic_store_n(&st->wb_gpu_written_count, cur - 1U, __ATOMIC_RELEASE);
		}
	}
}

static void
panthor_bo_release_locked(struct panthor_client_state *st, struct panthor_bo *bo)
{
	if (bo == NULL) {
		return;
	}
	if (--bo->refcnt > 0) {
		return;
	}
	panthor_bo_unlink_flush_list_locked(st, bo);
	if (st->ops.bo_free_pages != NULL) {
		st->ops.bo_free_pages(st->ops.ctx, &bo->backing);
	}
	if (bo->backing.phys_pages != NULL) {
		panthor_free_arr(bo->backing.phys_pages, bo->backing.page_count);
		bo->backing.phys_pages = NULL;
	}
	if (bo->memory != NULL) {
		if (bo->prepared) {
			panthor_mem_complete(bo->memory);
			bo->prepared = false;
		}
		panthor_mem_release(bo->memory);
		bo->memory = NULL;
	}
	if (bo->surface != NULL) {
		panthor_surface_drop(bo->surface);
		bo->surface = NULL;
	}
	if (st->live_bos > 0) {
		st->live_bos--;
	}
	panthor_free_arr(bo, 1);
}

static struct panthor_vm *
panthor_vm_lookup_locked(struct panthor_client_state *st, uint32_t vm_id)
{
	if (vm_id == 0 || vm_id > PANTHOR_MAX_VMS || st->vms == NULL) {
		return NULL;
	}
	return st->vms[vm_id - 1U];
}

static void
panthor_vm_retain_locked(struct panthor_vm *vm)
{
	if (vm != NULL) {
		vm->refcnt++;
	}
}

static int
panthor_vm_batch_flush_locked(struct panthor_client_state *st, struct panthor_vm *vm,
    uint64_t lo, uint64_t hi, bool flush_mem)
{
	if (st->ops.vm_bind == NULL || vm->backend == NULL || hi <= lo) {
		return MTK_PANTHOR_OK;
	}
	struct mtk_panthor_vm_bind_req freq;
	memset(&freq, 0, sizeof(freq));
	freq.op_type = (uint32_t)MTK_PANTHOR_VM_BIND_OP_FLUSH_RANGE;
	freq.va = lo;
	freq.size = hi - lo;
	freq.batch_flags = flush_mem ? (uint32_t)MTK_PANTHOR_VM_BIND_BATCH_FLUSH_MEM : 0U;
	return st->ops.vm_bind(st->ops.ctx, vm->backend, &freq);
}

static void
panthor_deferred_unmap_free_bos_locked(struct panthor_client_state *st,
    struct panthor_deferred_unmap_bo *bos)
{
	while (bos != NULL) {
		struct panthor_deferred_unmap_bo *next = bos->next;
		if (bos->bo != NULL) {
			panthor_bo_release_locked(st, bos->bo);
		}
		panthor_free_arr(bos, 1);
		bos = next;
	}
}

static void
panthor_vm_reap_deferred_unmaps_locked(struct panthor_client_state *st,
    struct panthor_vm *vm, bool force_all)
{
	if (vm == NULL || vm->deferred_unmaps == NULL) {
		return;
	}
	bool can_batch = (st->ops.flags & (uint32_t)MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH) != 0U;
	uint64_t flush_lo = UINT64_MAX;
	uint64_t flush_hi = 0ULL;
	uint32_t reaped_hw = 0U;

	struct panthor_deferred_unmap **pp = &vm->deferred_unmaps;
	while (*pp != NULL) {
		struct panthor_deferred_unmap *du = *pp;
		bool ready = force_all || du->need_seq == 0ULL ||
		    du->need_seq <= vm->last_drained_seq ||
		    st->ops.wait_seq == NULL;
		if (!ready && st->ops.wait_seq(st->ops.ctx, du->need_seq, 0LL) == MTK_PANTHOR_OK) {
			if (du->need_seq > vm->last_drained_seq) {
				vm->last_drained_seq = du->need_seq;
			}
			ready = true;
		}
		if (!ready) {
			pp = &du->next;
			continue;
		}
		*pp = du->next;
		if (st->ops.vm_bind != NULL && vm->backend != NULL) {
			struct mtk_panthor_vm_bind_req ureq;
			memset(&ureq, 0, sizeof(ureq));
			ureq.op_type = (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
			ureq.va = du->va;
			ureq.size = du->size;
			if (can_batch) {
				ureq.batch_flags = (uint32_t)MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH;
			}
			(void)st->ops.vm_bind(st->ops.ctx, vm->backend, &ureq);
			if (can_batch) {
				if (du->va < flush_lo) flush_lo = du->va;
				if (du->va + du->size > flush_hi) flush_hi = du->va + du->size;
				reaped_hw++;
			}
		}
		panthor_deferred_unmap_free_bos_locked(st, du->bos);
		panthor_free_arr(du, 1);
	}
	if (can_batch && reaped_hw > 0U && flush_hi > flush_lo) {
		(void)panthor_vm_batch_flush_locked(st, vm, flush_lo, flush_hi, true);
	}
}

static void
panthor_vm_release_locked(struct panthor_client_state *st, struct panthor_vm *vm)
{
	if (vm == NULL) {
		return;
	}
	if (--vm->refcnt > 0) {
		return;
	}
	panthor_vm_reap_deferred_unmaps_locked(st, vm, true);
	/* Unmap & release all BO references held by this VM */
	while (vm->mappings != NULL) {
		struct panthor_vm_mapping *m = vm->mappings;
		vm->mappings = m->next;
		if (st->ops.vm_bind != NULL && vm->backend != NULL) {
			struct mtk_panthor_vm_bind_req unmap_req;
			memset(&unmap_req, 0, sizeof(unmap_req));
			unmap_req.op_type = (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
			unmap_req.va = m->va;
			unmap_req.size = m->size;
			(void)st->ops.vm_bind(st->ops.ctx, vm->backend, &unmap_req);
		}
		if (m->bo != NULL) {
			panthor_bo_release_locked(st, m->bo);
		}
		panthor_free_arr(m, 1);
	}
	if (st->ops.vm_destroy != NULL && vm->backend != NULL) {
		st->ops.vm_destroy(st->ops.ctx, vm->backend);
		vm->backend = NULL;
	}
	if (st->live_vms > 0) {
		st->live_vms--;
	}
	panthor_free_arr(vm, 1);
}

/* =========================================================================
 * Syncobj Table & Real Blocking Wait / Signal Engine (uses st->sync_lock)
 * ========================================================================= */
static struct panthor_syncobj *
panthor_syncobj_lookup_locked(struct panthor_client_state *st, uint32_t handle)
{
	if (handle == 0 || handle > PANTHOR_MAX_SYNCOBJS || st->syncobjs == NULL) {
		return NULL;
	}
	struct panthor_syncobj *so = &st->syncobjs[handle - 1U];
	return so->in_use ? so : NULL;
}

static bool
panthor_syncobj_is_ready_locked(const struct panthor_syncobj *so, uint64_t want_point)
{
	if (want_point == 0) {
		return so->signaled || so->point > 0;
	}
	return so->point >= want_point;
}

static bool
panthor_syncobj_find_pending_locked(const struct panthor_client_state *st,
    uint32_t handle, const struct panthor_syncobj *so, uint64_t want_point,
    uint64_t *out_seq, void **out_grp, uint32_t *out_queue)
{
	if (so == NULL || !so->in_use) {
		return false;
	}
	if (want_point == 0ULL) {
		if (!so->has_pending_seq || so->pending_seq == 0ULL) {
			return false;
		}
		if (out_seq != NULL) *out_seq = so->pending_seq;
		if (out_grp != NULL) *out_grp = so->pending_grp;
		if (out_queue != NULL) *out_queue = so->pending_queue;
		return true;
	}
	const struct panthor_pending_signal *best = NULL;
	for (const struct panthor_pending_signal *n = st->pending_signals; n != NULL; n = n->next) {
		if (n->handle == handle && n->sync_gen == so->gen && n->dst_point >= want_point) {
			if (best == NULL || n->dst_point < best->dst_point) {
				best = n;
			}
		}
	}
	if (best == NULL) {
		return false;
	}
	if (out_seq != NULL) *out_seq = best->seq;
	if (out_grp != NULL) *out_grp = best->grp_backend;
	if (out_queue != NULL) *out_queue = best->queue_index;
	return true;
}

static void
panthor_syncobj_refresh_pending_summary_locked(const struct panthor_client_state *st,
    uint32_t handle, struct panthor_syncobj *so)
{
	const struct panthor_pending_signal *newest = NULL;
	for (const struct panthor_pending_signal *n = st->pending_signals; n != NULL; n = n->next) {
		if (n->handle == handle && n->sync_gen == so->gen) {
			if (newest == NULL || n->seq >= newest->seq) {
				newest = n;
			}
		}
	}
	if (newest != NULL) {
		so->has_pending_seq = true;
		so->pending_seq = newest->seq;
		so->pending_point = newest->dst_point;
		so->pending_grp = newest->grp_backend;
		so->pending_queue = newest->queue_index;
	} else {
		so->has_pending_seq = false;
		so->pending_seq = 0ULL;
		so->pending_point = 0ULL;
		so->pending_grp = NULL;
		so->pending_queue = 0U;
	}
}

extern "C" void
HakiosPanthorOnSeqComplete(uint64_t seq, int status)
{
	(void)status;
	if (seq == 0ULL) {
		return;
	}
#if !defined(BOARD_PANTHOR_HOST_TEST)
	if (gPanthorSyncDispatchLock == NULL) {
		return;
	}
#endif
	struct panthor_pending_signal *to_free = NULL;

	panthor_sync_dispatch_lock();
	for (struct panthor_client_state *st = gPanthorClients; st != NULL; st = st->global_next) {
		if (st->pending_signals == NULL) {
			continue;
		}
		panthor_lock_acquire(&st->sync_lock);
		if (!st->closed) {
			bool woke = false;
			struct panthor_pending_signal **pp = &st->pending_signals;
			while (*pp != NULL) {
				struct panthor_pending_signal *n = *pp;
				if (n->seq == seq) {
					*pp = n->next;
					n->next = to_free;
					to_free = n;
					struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, n->handle);
					if (so != NULL && so->gen == n->sync_gen) {
						so->signaled = true;
						if (n->dst_point > 0ULL) {
							if (n->dst_point > so->point) {
								so->point = n->dst_point;
							}
							if (n->dst_point > so->last_submitted_point) {
								so->last_submitted_point = n->dst_point;
							}
						}
						panthor_syncobj_refresh_pending_summary_locked(st, n->handle, so);
						woke = true;
					}
				} else {
					pp = &n->next;
				}
			}
			if (woke) {
				panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
			}
		}
		panthor_lock_release(&st->sync_lock);
	}
	panthor_sync_dispatch_unlock();

	while (to_free != NULL) {
		struct panthor_pending_signal *n = to_free;
		to_free = n->next;
		panthor_free_arr(n, 1);
	}
}

static PanthorIOReturn
panthor_syncobj_create(struct panthor_client_state *st, struct drm_syncobj_create *req)
{
	if ((req->flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) != 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->sync_lock);
	if (st->closed) {
		panthor_lock_release(&st->sync_lock);
		return kIOReturnNotOpen;
	}
	uint32_t handle = 0;
	for (uint32_t n = 0; n < PANTHOR_MAX_SYNCOBJS; n++) {
		uint32_t idx = (st->next_syncobj_cursor + n) % PANTHOR_MAX_SYNCOBJS;
		if (!st->syncobjs[idx].in_use) {
			uint64_t next_gen = st->syncobjs[idx].gen + 1ULL;
			memset(&st->syncobjs[idx], 0, sizeof(st->syncobjs[idx]));
			st->syncobjs[idx].in_use = true;
			st->syncobjs[idx].gen = next_gen;
			st->syncobjs[idx].signaled = (req->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
			st->next_syncobj_cursor = (idx + 1U) % PANTHOR_MAX_SYNCOBJS;
			st->live_syncobjs++;
			handle = idx + 1U;
			break;
		}
	}
	panthor_lock_release(&st->sync_lock);
	if (handle == 0) {
		return kIOReturnNoMemory;
	}
	req->handle = handle;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_syncobj_destroy(struct panthor_client_state *st, struct drm_syncobj_destroy *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->sync_lock);
	struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, req->handle);
	if (so == NULL) {
		panthor_lock_release(&st->sync_lock);
		return kIOReturnNotFound;
	}
	uint64_t next_gen = so->gen + 1ULL;
	memset(so, 0, sizeof(*so));
	so->gen = next_gen;
	if (st->live_syncobjs > 0) {
		st->live_syncobjs--;
	}
	panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	panthor_lock_release(&st->sync_lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_syncobj_reset(struct panthor_client_state *st, struct drm_syncobj_array *req)
{
	if (req->pad != 0 || req->count_handles == 0 || req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	uint32_t *handles = panthor_alloc_zero<uint32_t>(req->count_handles);
	if (handles == NULL) {
		return kIOReturnNoMemory;
	}
	if (panthor_copyin(req->handles, handles, req->count_handles * sizeof(uint32_t)) != 0) {
		panthor_free_arr(handles, req->count_handles);
		return kIOReturnVMError;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < req->count_handles; i++) {
		if (panthor_syncobj_lookup_locked(st, handles[i]) == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
	}
	if (ret == kIOReturnSuccess) {
		for (uint32_t i = 0; i < req->count_handles; i++) {
			struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
			so->gen++;
			so->signaled = false;
			so->point = 0;
			so->last_submitted_point = 0;
			so->has_pending_seq = false;
			so->pending_seq = 0ULL;
			so->pending_point = 0ULL;
			so->pending_grp = NULL;
			so->pending_queue = 0U;
		}
	}
	panthor_lock_release(&st->sync_lock);
	panthor_free_arr(handles, req->count_handles);
	return ret;
}

static PanthorIOReturn
panthor_syncobj_signal(struct panthor_client_state *st, struct drm_syncobj_array *req)
{
	if (req->pad != 0 || req->count_handles == 0 || req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	uint32_t *handles = panthor_alloc_zero<uint32_t>(req->count_handles);
	if (handles == NULL) {
		return kIOReturnNoMemory;
	}
	if (panthor_copyin(req->handles, handles, req->count_handles * sizeof(uint32_t)) != 0) {
		panthor_free_arr(handles, req->count_handles);
		return kIOReturnVMError;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < req->count_handles; i++) {
		if (panthor_syncobj_lookup_locked(st, handles[i]) == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
	}
	if (ret == kIOReturnSuccess) {
		for (uint32_t i = 0; i < req->count_handles; i++) {
			struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
			so->gen++;
			so->signaled = true;
			so->has_pending_seq = false;
			so->pending_seq = 0ULL;
			so->pending_point = 0ULL;
			so->pending_grp = NULL;
			so->pending_queue = 0U;
		}
		panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	}
	panthor_lock_release(&st->sync_lock);
	panthor_free_arr(handles, req->count_handles);
	return ret;
}

static PanthorIOReturn
panthor_syncobj_timeline_signal(struct panthor_client_state *st,
    struct drm_syncobj_timeline_array *req)
{
	if (req->flags != 0 || req->count_handles == 0 || req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	uint32_t *handles = panthor_alloc_zero<uint32_t>(req->count_handles);
	uint64_t *points = panthor_alloc_zero<uint64_t>(req->count_handles);
	if (handles == NULL || points == NULL) {
		panthor_free_arr(handles, req->count_handles);
		panthor_free_arr(points, req->count_handles);
		return kIOReturnNoMemory;
	}
	if (panthor_copyin(req->handles, handles, req->count_handles * sizeof(uint32_t)) != 0 ||
	    panthor_copyin(req->points, points, req->count_handles * sizeof(uint64_t)) != 0) {
		panthor_free_arr(handles, req->count_handles);
		panthor_free_arr(points, req->count_handles);
		return kIOReturnVMError;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < req->count_handles; i++) {
		if (panthor_syncobj_lookup_locked(st, handles[i]) == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
	}
	if (ret == kIOReturnSuccess) {
		for (uint32_t i = 0; i < req->count_handles; i++) {
			struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
			so->signaled = true;
			if (points[i] > so->point) {
				so->point = points[i];
			}
			if (points[i] > so->last_submitted_point) {
				so->last_submitted_point = points[i];
			}
			if (so->has_pending_seq && so->pending_point <= so->point) {
				panthor_syncobj_refresh_pending_summary_locked(st, handles[i], so);
			}
		}
		panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	}
	panthor_lock_release(&st->sync_lock);
	panthor_free_arr(handles, req->count_handles);
	panthor_free_arr(points, req->count_handles);
	return ret;
}

static PanthorIOReturn
panthor_syncobj_query(struct panthor_client_state *st, struct drm_syncobj_timeline_array *req)
{
	if ((req->flags & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0 ||
	    req->count_handles == 0 || req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	uint32_t *handles = panthor_alloc_zero<uint32_t>(req->count_handles);
	uint64_t *points = panthor_alloc_zero<uint64_t>(req->count_handles);
	if (handles == NULL || points == NULL) {
		panthor_free_arr(handles, req->count_handles);
		panthor_free_arr(points, req->count_handles);
		return kIOReturnNoMemory;
	}
	if (panthor_copyin(req->handles, handles, req->count_handles * sizeof(uint32_t)) != 0) {
		panthor_free_arr(handles, req->count_handles);
		panthor_free_arr(points, req->count_handles);
		return kIOReturnVMError;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	bool last_sub = (req->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0;
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < req->count_handles; i++) {
		struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
		if (so == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
		points[i] = last_sub ? so->last_submitted_point : so->point;
	}
	panthor_lock_release(&st->sync_lock);

	if (ret == kIOReturnSuccess &&
	    panthor_copyout(points, req->points, req->count_handles * sizeof(uint64_t)) != 0) {
		ret = kIOReturnVMError;
	}
	panthor_free_arr(handles, req->count_handles);
	panthor_free_arr(points, req->count_handles);
	return ret;
}

static PanthorIOReturn
panthor_syncobj_transfer(struct panthor_client_state *st, struct drm_syncobj_transfer *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	struct panthor_pending_signal *node = panthor_alloc_zero<struct panthor_pending_signal>(1);
	if (node == NULL) {
		return kIOReturnNoMemory;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	panthor_sync_dispatch_lock();
	panthor_lock_acquire(&st->sync_lock);
	struct panthor_syncobj *src = panthor_syncobj_lookup_locked(st, req->src_handle);
	struct panthor_syncobj *dst = panthor_syncobj_lookup_locked(st, req->dst_handle);
	if (src == NULL || dst == NULL) {
		ret = kIOReturnNotFound;
	} else {
		bool has_pending = false;
		uint64_t pseq = 0ULL;
		void *pgrp = NULL;
		uint32_t pq = 0U;
		bool src_ready = false;

		if (req->src_point == 0ULL) {
			has_pending = panthor_syncobj_find_pending_locked(st, req->src_handle, src,
			    0ULL, &pseq, &pgrp, &pq);
			if (!has_pending) {
				src_ready = panthor_syncobj_is_ready_locked(src, 0ULL);
			}
		} else if (src->point >= req->src_point) {
			src_ready = true;
		} else {
			has_pending = panthor_syncobj_find_pending_locked(st, req->src_handle, src,
			    req->src_point, &pseq, &pgrp, &pq);
		}

		if (has_pending) {
			if (req->dst_point == 0ULL) {
				dst->gen++;
				dst->signaled = false;
			} else if (req->dst_point > dst->last_submitted_point) {
				dst->last_submitted_point = req->dst_point;
			}
			node->seq = pseq;
			node->handle = req->dst_handle;
			node->dst_point = req->dst_point;
			node->sync_gen = dst->gen;
			node->grp_backend = pgrp;
			node->queue_index = pq;
			node->next = st->pending_signals;
			st->pending_signals = node;
			node = NULL;

			dst->has_pending_seq = true;
			dst->pending_seq = pseq;
			dst->pending_point = req->dst_point;
			dst->pending_grp = pgrp;
			dst->pending_queue = pq;
		} else if (req->dst_point == 0ULL) {
			dst->gen++;
			dst->signaled = src_ready;
			dst->has_pending_seq = false;
			dst->pending_seq = 0ULL;
			dst->pending_point = 0ULL;
			dst->pending_grp = NULL;
			dst->pending_queue = 0U;
		} else if (src_ready) {
			dst->signaled = true;
			if (req->dst_point > dst->point) {
				dst->point = req->dst_point;
			}
			if (req->dst_point > dst->last_submitted_point) {
				dst->last_submitted_point = req->dst_point;
			}
			panthor_syncobj_refresh_pending_summary_locked(st, req->dst_handle, dst);
		} else {
			if (req->dst_point > dst->last_submitted_point) {
				dst->last_submitted_point = req->dst_point;
			}
		}
		panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	}
	panthor_lock_release(&st->sync_lock);
	panthor_sync_dispatch_unlock();
	if (node != NULL) {
		panthor_free_arr(node, 1);
	}
	return ret;
}

static PanthorIOReturn
panthor_syncobj_wait_common(struct panthor_client_state *st,
    uint64_t handles_uaddr, uint64_t points_uaddr, uint32_t count,
    int64_t timeout_nsec, uint32_t flags, uint32_t *out_first_signaled)
{
	uint32_t valid_flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE;
	if ((flags & ~valid_flags) != 0 || count == 0 || count > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}

	uint32_t stack_handles[8];
	uint64_t stack_points[8];
	uint32_t *handles = (count <= 8U) ? stack_handles : panthor_alloc_zero<uint32_t>(count);
	uint64_t *points = (points_uaddr == 0) ? NULL :
	    ((count <= 8U) ? stack_points : panthor_alloc_zero<uint64_t>(count));
	if (handles == NULL || (points_uaddr != 0 && points == NULL)) {
		if (handles != stack_handles) {
			panthor_free_arr(handles, count);
		}
		if (points != stack_points) {
			panthor_free_arr(points, count);
		}
		return kIOReturnNoMemory;
	}
	if (panthor_copyin(handles_uaddr, handles, count * sizeof(uint32_t)) != 0 ||
	    (points != NULL && panthor_copyin(points_uaddr, points, count * sizeof(uint64_t)) != 0)) {
		if (handles != stack_handles) {
			panthor_free_arr(handles, count);
		}
		if (points != stack_points) {
			panthor_free_arr(points, count);
		}
		return kIOReturnVMError;
	}

	bool wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	PanthorIOReturn ret = kIOReturnSuccess;
	uint32_t first_idx = 0;
	uint64_t last_waited_seq = 0ULL;

	panthor_lock_acquire(&st->sync_lock);
	for (;;) {
		if (st->closed) {
			ret = kIOReturnAborted;
			break;
		}
		bool all_ready = true;
		bool any_ready = false;
		bool missing = false;
		uint64_t wait_pseq = 0ULL;
		for (uint32_t i = 0; i < count; i++) {
			struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
			if (so == NULL) {
				missing = true;
				break;
			}
			uint64_t want = points != NULL ? points[i] : 0;
			bool ready = panthor_syncobj_is_ready_locked(so, want);
			if (ready && !any_ready) {
				any_ready = true;
				first_idx = i;
			}
			if (!ready) {
				all_ready = false;
				if (wait_pseq == 0ULL) {
					uint64_t pseq = 0ULL;
					if (panthor_syncobj_find_pending_locked(st, handles[i], so,
					    want, &pseq, NULL, NULL) && pseq != last_waited_seq) {
						wait_pseq = pseq;
					}
				}
			}
		}
		if (missing) {
			ret = kIOReturnNotFound;
			break;
		}
		if ((wait_all && all_ready) || (!wait_all && any_ready)) {
			ret = kIOReturnSuccess;
			break;
		}
		if (timeout_nsec <= 0) {
			/* Non-blocking poll: kick backend once if a GPU seq is pending */
			if (wait_pseq != 0ULL && st->ops.wait_seq != NULL) {
				last_waited_seq = wait_pseq;
				panthor_lock_release(&st->sync_lock);
				(void)st->ops.wait_seq(st->ops.ctx, wait_pseq, 0LL);
				panthor_lock_acquire(&st->sync_lock);
				continue;
			}
			ret = kIOReturnTimeout;
			break;
		}
		uint64_t now = panthor_now_ns(&st->ops);
		uint64_t deadline = (uint64_t)timeout_nsec;
		if (now >= deadline) {
			ret = kIOReturnTimeout;
			break;
		}
		if (wait_pseq != 0ULL && st->ops.wait_seq != NULL) {
			uint64_t rem_ns = deadline - now;
			int64_t wait_slice = (wait_all || count == 1U) ?
			    (int64_t)(rem_ns > (uint64_t)INT64_MAX ? (uint64_t)INT64_MAX : rem_ns) : 0LL;
			last_waited_seq = wait_pseq;
			panthor_lock_release(&st->sync_lock);
			(void)panthor_exec_wait_seq(&st->ops, wait_pseq, wait_slice);
			panthor_lock_acquire(&st->sync_lock);
			if (wait_all || count == 1U) {
				continue;
			}
			/* WAIT_ANY across multiple handles: fall through to sleep if still not ready */
			bool now_any = false;
			for (uint32_t i = 0; i < count; i++) {
				struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
				if (so != NULL && panthor_syncobj_is_ready_locked(so, points != NULL ? points[i] : 0)) {
					now_any = true;
					break;
				}
			}
			if (now_any) {
				continue;
			}
		}
		bool timed_out = panthor_lock_sleep_until_ns(&st->sync_lock, &st->sync_event, deadline);
		if (timed_out) {
			/* Re-check condition once before declaring timeout */
			bool final_all = true;
			bool final_any = false;
			bool final_missing = false;
			for (uint32_t i = 0; i < count; i++) {
				struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, handles[i]);
				if (so == NULL) {
					final_missing = true;
					break;
				}
				uint64_t want = points != NULL ? points[i] : 0;
				bool ready = panthor_syncobj_is_ready_locked(so, want);
				if (ready && !final_any) {
					final_any = true;
					first_idx = i;
				}
				if (!ready) {
					final_all = false;
				}
			}
			if (final_missing) {
				ret = kIOReturnNotFound;
			} else if ((wait_all && final_all) || (!wait_all && final_any)) {
				ret = kIOReturnSuccess;
			} else {
				ret = kIOReturnTimeout;
			}
			break;
		}
	}
	panthor_lock_release(&st->sync_lock);

	if (ret == kIOReturnSuccess && out_first_signaled != NULL && !wait_all) {
		*out_first_signaled = first_idx;
	}
	if (handles != stack_handles) {
		panthor_free_arr(handles, count);
	}
	if (points != stack_points) {
		panthor_free_arr(points, count);
	}
	return ret;
}

/* Validate & copy an indirect drm_panthor_sync_op array (NO locks held) */
static PanthorIOReturn
panthor_copyin_sync_ops(struct panthor_client_state *st,
    const struct drm_panthor_obj_array *arr,
    struct drm_panthor_sync_op **out_ops, uint32_t *out_count)
{
	*out_ops = NULL;
	*out_count = 0;
	if (arr->count == 0) {
		return kIOReturnSuccess;
	}
	if (arr->count > PANTHOR_MAX_SYNC_OPS) {
		return kIOReturnBadArgument;
	}
	struct drm_panthor_sync_op *ops = panthor_alloc_zero<struct drm_panthor_sync_op>(arr->count);
	if (ops == NULL) {
		return kIOReturnNoMemory;
	}
	const uint32_t valid_flags = (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK |
	    (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL;
	for (uint32_t i = 0; i < arr->count; i++) {
		PanthorIOReturn rc = panthor_copyin_obj_array_elem(arr, i, &ops[i]);
		if (rc != kIOReturnSuccess) {
			panthor_free_arr(ops, arr->count);
			return rc;
		}
		if ((ops[i].flags & ~valid_flags) != 0) {
			panthor_free_arr(ops, arr->count);
			return kIOReturnBadArgument;
		}
		uint32_t htype = ops[i].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
		if (htype != (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
		    htype != (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
			panthor_free_arr(ops, arr->count);
			return kIOReturnBadArgument;
		}
		if (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
		    ops[i].timeline_value != 0) {
			panthor_free_arr(ops, arr->count);
			return kIOReturnBadArgument;
		}
	}
	/* Verify all referenced syncobj handles exist */
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < arr->count; i++) {
		if (panthor_syncobj_lookup_locked(st, ops[i].handle) == NULL) {
			panthor_lock_release(&st->sync_lock);
			panthor_free_arr(ops, arr->count);
			return kIOReturnNotFound;
		}
	}
	panthor_lock_release(&st->sync_lock);

	*out_ops = ops;
	*out_count = arr->count;
	return kIOReturnSuccess;
}

/*
 * Wait on all WAIT sync_ops in array (NEVER called with st->lock held!).
 * Hazard 3: When target_grp_backend != NULL and a WAIT op depends on an in-flight
 * GPU fence on the EXACT same (group, queue), elide the CPU wait because CSF
 * hardware ring FIFO + unconditional post-CALL FLUSH_CACHE2 strictly serializes
 * same-queue work. Cross-queue / cross-group / CPU-signaled syncobjs wait cleanly.
 */
static PanthorIOReturn
panthor_wait_sync_ops_for_queue(struct panthor_client_state *st,
    const struct drm_panthor_sync_op *ops, uint32_t count,
    void *target_grp_backend, uint32_t target_queue_index)
{
	if (ops == NULL || count == 0) {
		return kIOReturnSuccess;
	}
	uint64_t deadline = panthor_now_ns(&st->ops) + PANTHOR_SYNC_WAIT_CAP_NS;
	PanthorIOReturn ret = kIOReturnSuccess;
	uint64_t last_waited_seq = 0ULL;

	panthor_lock_acquire(&st->sync_lock);
	for (;;) {
		if (st->closed) {
			ret = kIOReturnAborted;
			break;
		}
		bool all_ready = true;
		bool missing = false;
		uint64_t cross_pseq = 0ULL;
		for (uint32_t i = 0; i < count; i++) {
			if ((ops[i].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) != 0) {
				continue;
			}
			struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, ops[i].handle);
			if (so == NULL) {
				missing = true;
				break;
			}
			uint32_t htype = ops[i].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
			uint64_t want = (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
			    ? ops[i].timeline_value : 0;
			if (panthor_syncobj_is_ready_locked(so, want)) {
				continue;
			}
			uint64_t pseq = 0ULL;
			void *pgrp = NULL;
			uint32_t pq = 0U;
			if (panthor_syncobj_find_pending_locked(st, ops[i].handle, so, want,
			    &pseq, &pgrp, &pq)) {
				if (target_grp_backend != NULL &&
				    pgrp == target_grp_backend && pq == target_queue_index) {
					/* Same CSF group & queue: hardware FIFO serializes it! */
					continue;
				}
				if (pseq != last_waited_seq) {
					cross_pseq = pseq;
				}
			}
			all_ready = false;
			break;
		}
		if (missing) {
			ret = kIOReturnNotFound;
			break;
		}
		if (all_ready) {
			ret = kIOReturnSuccess;
			break;
		}
		uint64_t now = panthor_now_ns(&st->ops);
		if (now >= deadline) {
			ret = kIOReturnTimeout;
			break;
		}
		if (cross_pseq != 0ULL && st->ops.wait_seq != NULL) {
			int64_t rem_ns = (int64_t)(deadline - now);
			last_waited_seq = cross_pseq;
			panthor_lock_release(&st->sync_lock);
			(void)panthor_exec_wait_seq(&st->ops, cross_pseq, rem_ns);
			panthor_lock_acquire(&st->sync_lock);
			continue;
		}
		if (panthor_lock_sleep_until_ns(&st->sync_lock, &st->sync_event, deadline)) {
			ret = kIOReturnTimeout;
			break;
		}
	}
	panthor_lock_release(&st->sync_lock);
	return ret;
}

static inline PanthorIOReturn
panthor_wait_sync_ops(struct panthor_client_state *st,
    const struct drm_panthor_sync_op *ops, uint32_t count)
{
	return panthor_wait_sync_ops_for_queue(st, ops, count, NULL, 0U);
}

/* Apply all SIGNAL sync_ops in array and wake waiters */
static void
panthor_signal_sync_ops(struct panthor_client_state *st,
    const struct drm_panthor_sync_op *ops, uint32_t count)
{
	if (ops == NULL || count == 0) {
		return;
	}
	bool woke = false;
	panthor_lock_acquire(&st->sync_lock);
	for (uint32_t i = 0; i < count; i++) {
		if ((ops[i].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) == 0) {
			continue;
		}
		struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, ops[i].handle);
		if (so == NULL) {
			continue;
		}
		so->signaled = true;
		uint32_t htype = ops[i].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
		if (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
			if (ops[i].timeline_value > so->point) {
				so->point = ops[i].timeline_value;
			}
			if (ops[i].timeline_value > so->last_submitted_point) {
				so->last_submitted_point = ops[i].timeline_value;
			}
		}
		woke = true;
	}
	if (woke) {
		panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	}
	panthor_lock_release(&st->sync_lock);
}

/* =========================================================================
 * Panthor CSF IOCTL Handlers
 * ========================================================================= */
static void
panthor_fill_default_dev_query(uint32_t type, void *buf, uint32_t *size_out)
{
	switch (type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO: {
		struct drm_panthor_gpu_info *gi = static_cast<struct drm_panthor_gpu_info *>(buf);
		*size_out = (uint32_t)sizeof(*gi);
		if (gi != NULL) {
			memset(gi, 0, sizeof(*gi));
			gi->gpu_id = MTK_PANTHOR_DEGAS_GPU_ID;
			gi->mmu_features = (40U << 8) | MTK_PANTHOR_DEFAULT_VA_BITS;
			gi->as_present = MTK_PANTHOR_DEGAS_AS_PRESENT;
			gi->selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
			gi->shader_present = MTK_PANTHOR_DEGAS_SHADER_PRESENT;
			gi->l2_present = MTK_PANTHOR_DEGAS_L2_PRESENT;
			gi->tiler_present = MTK_PANTHOR_DEGAS_TILER_PRESENT;
		}
		break;
	}
	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO: {
		struct drm_panthor_csif_info *ci = static_cast<struct drm_panthor_csif_info *>(buf);
		*size_out = (uint32_t)sizeof(*ci);
		if (ci != NULL) {
			memset(ci, 0, sizeof(*ci));
			ci->csg_slot_count = 8U;
			ci->cs_slot_count = 8U;
			ci->cs_reg_count = 96U;
			ci->scoreboard_slot_count = 8U;
			ci->unpreserved_cs_reg_count = 4U;
		}
		break;
	}
	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO: {
		struct drm_panthor_timestamp_info *ti = static_cast<struct drm_panthor_timestamp_info *>(buf);
		*size_out = (uint32_t)sizeof(*ti);
		if (ti != NULL) {
			uint32_t req_flags = ti->flags;
			memset(ti, 0, sizeof(*ti));
			ti->flags = req_flags;
			ti->timestamp_frequency = 13000000ULL; /* MT6897 13 MHz arch timer */
		}
		break;
	}
	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO: {
		struct drm_panthor_group_priorities_info *pi =
		    static_cast<struct drm_panthor_group_priorities_info *>(buf);
		*size_out = (uint32_t)sizeof(*pi);
		if (pi != NULL) {
			memset(pi, 0, sizeof(*pi));
			pi->allowed_mask = 0x0fU;
		}
		break;
	}
	case DRM_PANTHOR_DEV_QUERY_MMU_INFO: {
		struct drm_panthor_mmu_info *mi = static_cast<struct drm_panthor_mmu_info *>(buf);
		*size_out = (uint32_t)sizeof(*mi);
		if (mi != NULL) {
			memset(mi, 0, sizeof(*mi));
			mi->page_size_bitmap = MTK_PANTHOR_GPU_PAGE_SIZE;
		}
		break;
	}
	default:
		*size_out = 0;
		break;
	}
}

static PanthorIOReturn
panthor_handle_dev_query(struct panthor_client_state *st, struct drm_panthor_dev_query *req)
{
	union {
		struct drm_panthor_gpu_info              gpu;
		struct drm_panthor_csif_info             csif;
		struct drm_panthor_timestamp_info        ts;
		struct drm_panthor_group_priorities_info prio;
		struct drm_panthor_mmu_info              mmu;
	} local;
	uint32_t expected_size = 0;

	switch (req->type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
		expected_size = (uint32_t)sizeof(local.gpu);
		break;
	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
		expected_size = (uint32_t)sizeof(local.csif);
		break;
	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
		expected_size = (uint32_t)sizeof(local.ts);
		break;
	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
		expected_size = (uint32_t)sizeof(local.prio);
		break;
	case DRM_PANTHOR_DEV_QUERY_MMU_INFO:
		expected_size = (uint32_t)sizeof(local.mmu);
		break;
	default:
		return kIOReturnBadArgument;
	}

	if (req->pointer == 0) {
		uint32_t reported = expected_size;
		if (st->ops.dev_query != NULL) {
			int err = st->ops.dev_query(st->ops.ctx, req->type, NULL, &reported);
			if (err != 0) {
				return panthor_status_to_ioreturn(err);
			}
		}
		req->size = reported;
		return kIOReturnSuccess;
	}

	memset(&local, 0, sizeof(local));
	/* Preserve caller input flags on TIMESTAMP_INFO before querying backend */
	if (req->type == DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO && req->size > 0) {
		uint32_t in_copy = req->size < expected_size ? req->size : expected_size;
		if (panthor_copyin(req->pointer, &local.ts, in_copy) != 0) {
			return kIOReturnVMError;
		}
	}

	uint32_t actual_size = expected_size;
	if (st->ops.dev_query != NULL) {
		int err = st->ops.dev_query(st->ops.ctx, req->type, &local, &actual_size);
		if (err != 0) {
			return panthor_status_to_ioreturn(err);
		}
		if (actual_size > sizeof(local)) {
			actual_size = (uint32_t)sizeof(local);
		}
	} else {
		panthor_fill_default_dev_query(req->type, &local, &actual_size);
	}

	uint32_t copy_size = req->size < actual_size ? req->size : actual_size;
	if (copy_size > 0 && panthor_copyout(&local, req->pointer, copy_size) != 0) {
		return kIOReturnVMError;
	}
	req->size = copy_size;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_vm_create(struct panthor_client_state *st, struct drm_panthor_vm_create *req)
{
	if (req->flags != 0) {
		return kIOReturnBadArgument;
	}
	uint64_t user_va_range = req->user_va_range;
	if (user_va_range == 0) {
		user_va_range = MTK_PANTHOR_DEFAULT_USER_VA_RANGE;
	}
	if ((user_va_range & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
	    user_va_range > PANTHOR_FULL_VA_LIMIT) {
		return kIOReturnBadArgument;
	}

	struct panthor_vm *vm = panthor_alloc_zero<struct panthor_vm>(1);
	if (vm == NULL) {
		return kIOReturnNoMemory;
	}
	vm->refcnt = 1U;
	vm->state = DRM_PANTHOR_VM_STATE_USABLE;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(vm, 1);
		return kIOReturnNotOpen;
	}
	uint32_t slot = PANTHOR_MAX_VMS;
	for (uint32_t n = 0; n < PANTHOR_MAX_VMS; n++) {
		uint32_t idx = (st->next_vm_cursor + n) % PANTHOR_MAX_VMS;
		if (st->vms[idx] == NULL) {
			slot = idx;
			break;
		}
	}
	if (slot >= PANTHOR_MAX_VMS) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(vm, 1);
		return kIOReturnNoMemory;
	}
	if (st->ops.vm_create != NULL) {
		int err = st->ops.vm_create(st->ops.ctx, &user_va_range, &vm->backend);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			panthor_free_arr(vm, 1);
			return panthor_status_to_ioreturn(err);
		}
	}
	vm->id = slot + 1U;
	vm->user_va_range = user_va_range;
	st->vms[slot] = vm;
	st->next_vm_cursor = (slot + 1U) % PANTHOR_MAX_VMS;
	st->live_vms++;
	panthor_lock_release(&st->lock);

	req->id = vm->id;
	req->user_va_range = user_va_range;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_vm_destroy(struct panthor_client_state *st, struct drm_panthor_vm_destroy *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->id);
	if (vm == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	for (uint32_t iter = 0; iter < 8U; iter++) {
		uint64_t drain_seq = vm->last_submitted_seq;
		for (const struct panthor_deferred_unmap *du = vm->deferred_unmaps; du != NULL; du = du->next) {
			if (du->need_seq > drain_seq) {
				drain_seq = du->need_seq;
			}
		}
		if (st->ops.wait_seq == NULL || drain_seq <= vm->last_drained_seq) {
			break;
		}
		panthor_lock_release(&st->lock);
		(void)panthor_exec_wait_seq(&st->ops, drain_seq, 5000000000LL);
		panthor_lock_acquire(&st->lock);
		if (st->closed) {
			panthor_lock_release(&st->lock);
			return kIOReturnNotOpen;
		}
		vm = panthor_vm_lookup_locked(st, req->id);
		if (vm == NULL) {
			panthor_lock_release(&st->lock);
			return kIOReturnNotFound;
		}
		if (drain_seq > vm->last_drained_seq) {
			vm->last_drained_seq = drain_seq;
		}
	}
	st->vms[req->id - 1U] = NULL;
	vm->id = 0;
	panthor_vm_release_locked(st, vm);
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_vm_get_state(struct panthor_client_state *st, struct drm_panthor_vm_get_state *req)
{
	panthor_lock_acquire(&st->lock);
	struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->vm_id);
	if (vm == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	uint32_t state = vm->state;
	if (st->ops.vm_get_state != NULL && vm->backend != NULL) {
		int err = st->ops.vm_get_state(st->ops.ctx, vm->backend, &state);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			return panthor_status_to_ioreturn(err);
		}
		vm->state = state;
	}
	panthor_lock_release(&st->lock);
	req->state = state;
	return kIOReturnSuccess;
}

static bool
panthor_vm_has_overlap_locked(const struct panthor_vm *vm, uint64_t va, uint64_t size)
{
	uint64_t end = va + size;
	for (const struct panthor_vm_mapping *m = vm->mappings; m != NULL; m = m->next) {
		uint64_t m_end = m->va + m->size;
		if (va < m_end && m->va < end) {
			return true;
		}
	}
	return false;
}

static PanthorIOReturn
panthor_vm_unmap_range_locked(struct panthor_client_state *st, struct panthor_vm *vm,
    uint64_t va, uint64_t size)
{
	uint64_t end = va + size;
	struct panthor_vm_mapping **pp = &vm->mappings;
	while (*pp != NULL) {
		struct panthor_vm_mapping *m = *pp;
		uint64_t m_end = m->va + m->size;
		if (m_end <= va || m->va >= end) {
			pp = &m->next;
			continue;
		}
		if (va <= m->va && end >= m_end) {
			/* Fully covered: remove mapping and release BO ref */
			*pp = m->next;
			if (m->bo != NULL) {
				panthor_bo_release_locked(st, m->bo);
			}
			panthor_free_arr(m, 1);
		} else if (va <= m->va && end < m_end) {
			/* Left trim */
			uint64_t cut = end - m->va;
			m->va = end;
			m->size -= cut;
			if (m->bo != NULL) {
				m->bo_offset += cut;
			}
			pp = &m->next;
		} else if (va > m->va && end >= m_end) {
			/* Right trim */
			m->size = va - m->va;
			pp = &m->next;
		} else {
			/* Middle hole split */
			struct panthor_vm_mapping *right = panthor_alloc_zero<struct panthor_vm_mapping>(1);
			if (right == NULL) {
				return kIOReturnNoMemory;
			}
			uint64_t left_size = va - m->va;
			uint64_t right_off = end - m->va;
			right->va = end;
			right->size = m_end - end;
			right->bo_offset = m->bo != NULL ? (m->bo_offset + right_off) : 0;
			right->map_flags = m->map_flags;
			right->bo = m->bo;
			if (right->bo != NULL) {
				panthor_bo_retain_locked(right->bo);
			}
			m->size = left_size;
			right->next = m->next;
			m->next = right;
			pp = &right->next;
		}
	}
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_vm_collect_unmap_locked(struct panthor_client_state *st, struct panthor_vm *vm,
    uint64_t va, uint64_t size, struct panthor_deferred_unmap_bo **out_bos)
{
	uint64_t end = va + size;
	struct panthor_vm_mapping **pp = &vm->mappings;
	while (*pp != NULL) {
		struct panthor_vm_mapping *m = *pp;
		uint64_t m_end = m->va + m->size;
		if (m_end <= va || m->va >= end) {
			pp = &m->next;
			continue;
		}
		if (m->bo != NULL) {
			struct panthor_deferred_unmap_bo *hb = panthor_alloc_zero<struct panthor_deferred_unmap_bo>(1);
			if (hb == NULL) {
				return kIOReturnNoMemory;
			}
			panthor_bo_retain_locked(m->bo);
			hb->bo = m->bo;
			hb->next = *out_bos;
			*out_bos = hb;
		}
		if (va <= m->va && end >= m_end) {
			*pp = m->next;
			if (m->bo != NULL) {
				panthor_bo_release_locked(st, m->bo);
			}
			panthor_free_arr(m, 1);
		} else if (va <= m->va && end < m_end) {
			uint64_t cut = end - m->va;
			m->va = end;
			m->size -= cut;
			if (m->bo != NULL) {
				m->bo_offset += cut;
			}
			pp = &m->next;
		} else if (va > m->va && end >= m_end) {
			m->size = va - m->va;
			pp = &m->next;
		} else {
			struct panthor_vm_mapping *right = panthor_alloc_zero<struct panthor_vm_mapping>(1);
			if (right == NULL) {
				return kIOReturnNoMemory;
			}
			uint64_t left_size = va - m->va;
			uint64_t right_off = end - m->va;
			right->va = end;
			right->size = m_end - end;
			right->bo_offset = m->bo != NULL ? (m->bo_offset + right_off) : 0;
			right->map_flags = m->map_flags;
			right->bo = m->bo;
			if (right->bo != NULL) {
				panthor_bo_retain_locked(right->bo);
			}
			m->size = left_size;
			right->next = m->next;
			m->next = right;
			pp = &right->next;
		}
	}
	return kIOReturnSuccess;
}

static uint64_t
panthor_vm_unmap_need_seq_locked(const struct panthor_vm *vm, uint64_t u_lo, uint64_t u_hi)
{
	uint64_t need = 0ULL;
	for (const struct panthor_vm_mapping *m = vm->mappings; m != NULL; m = m->next) {
		if (u_lo >= m->va + m->size || m->va >= u_hi || m->bo == NULL) {
			continue;
		}
		uint64_t bo_need = vm->last_submitted_seq;
		if (m->bo->in_bo_cache) {
			bo_need = (m->bo->cache_enter_seq <= vm->last_submitted_seq)
			    ? m->bo->cache_enter_seq : vm->last_submitted_seq;
		}
		if (bo_need > need) {
			need = bo_need;
		}
	}
	return need;
}

static PanthorIOReturn
panthor_vm_drain_deferred_overlap_locked(struct panthor_client_state *st, uint32_t vm_id,
    struct panthor_vm **vm_io, uint64_t va, uint64_t size)
{
	struct panthor_vm *vm = *vm_io;
	uint64_t end = va + size;
	for (uint32_t iter = 0; iter < 8U; iter++) {
		uint64_t max_seq = 0ULL;
		bool has_overlap = false;
		for (const struct panthor_deferred_unmap *du = vm->deferred_unmaps; du != NULL; du = du->next) {
			if (du->va + du->size <= va || du->va >= end) {
				continue;
			}
			has_overlap = true;
			if (du->need_seq > max_seq) {
				max_seq = du->need_seq;
			}
		}
		if (!has_overlap) {
			return kIOReturnSuccess;
		}
		if (max_seq > vm->last_drained_seq && st->ops.wait_seq != NULL) {
			if (st->ops.wait_seq(st->ops.ctx, max_seq, 0LL) == MTK_PANTHOR_OK) {
				vm->last_drained_seq = max_seq;
			} else {
				panthor_lock_release(&st->lock);
				(void)panthor_exec_wait_seq(&st->ops, max_seq, 5000000000LL);
				panthor_lock_acquire(&st->lock);
				if (st->closed) {
					return kIOReturnNotOpen;
				}
				vm = panthor_vm_lookup_locked(st, vm_id);
				*vm_io = vm;
				if (vm == NULL) {
					return kIOReturnNotFound;
				}
				if (max_seq > vm->last_drained_seq) {
					vm->last_drained_seq = max_seq;
				}
			}
		}
		panthor_vm_reap_deferred_unmaps_locked(st, vm, false);
	}
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_vm_bind_eval_wait_syncs(struct panthor_client_state *st,
    struct drm_panthor_sync_op **sync_lists, const uint32_t *sync_counts, uint32_t count,
    bool is_async, uint64_t *out_wait_seq)
{
	*out_wait_seq = 0ULL;
	if (!is_async) {
		return kIOReturnSuccess;
	}
	bool can_defer = (st->ops.wait_seq != NULL);
	uint64_t max_pseq = 0ULL;
	if (can_defer) {
		panthor_lock_acquire(&st->sync_lock);
		if (st->closed) {
			panthor_lock_release(&st->sync_lock);
			return kIOReturnNotOpen;
		}
		for (uint32_t i = 0; i < count && can_defer; i++) {
			const struct drm_panthor_sync_op *sops = sync_lists[i];
			uint32_t sc = sync_counts[i];
			for (uint32_t j = 0; j < sc; j++) {
				if ((sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) != 0) {
					continue;
				}
				struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, sops[j].handle);
				if (so == NULL) {
					panthor_lock_release(&st->sync_lock);
					return kIOReturnNotFound;
				}
				uint32_t htype = sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
				uint64_t want = (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
				    ? sops[j].timeline_value : 0ULL;
				if (panthor_syncobj_is_ready_locked(so, want)) {
					continue;
				}
				uint64_t pseq = 0ULL;
				if (panthor_syncobj_find_pending_locked(st, sops[j].handle, so, want, &pseq, NULL, NULL) &&
				    pseq != 0ULL) {
					if (pseq > max_pseq) {
						max_pseq = pseq;
					}
				} else {
					can_defer = false;
					break;
				}
			}
		}
		panthor_lock_release(&st->sync_lock);
	}
	if (can_defer) {
		*out_wait_seq = max_pseq;
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < count; i++) {
		PanthorIOReturn wret = panthor_wait_sync_ops(st, sync_lists[i], sync_counts[i]);
		if (wret != kIOReturnSuccess) {
			return wret;
		}
	}
	return kIOReturnSuccess;
}

static void
panthor_vm_bind_emit_signals(struct panthor_client_state *st,
    struct drm_panthor_sync_op **sync_lists, const uint32_t *sync_counts, uint32_t count,
    uint64_t pending_seq)
{
	if (pending_seq == 0ULL || st->ops.wait_seq == NULL ||
	    st->ops.wait_seq(st->ops.ctx, pending_seq, 0LL) == MTK_PANTHOR_OK) {
		for (uint32_t i = 0; i < count; i++) {
			panthor_signal_sync_ops(st, sync_lists[i], sync_counts[i]);
		}
		return;
	}
	uint32_t total_signals = 0U;
	for (uint32_t i = 0; i < count; i++) {
		for (uint32_t j = 0; j < sync_counts[i]; j++) {
			if ((sync_lists[i][j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) != 0U) {
				total_signals++;
			}
		}
	}
	if (total_signals == 0U) {
		return;
	}
	struct panthor_pending_signal **prealloc =
	    panthor_alloc_zero<struct panthor_pending_signal *>(total_signals);
	bool alloc_ok = (prealloc != NULL);
	if (alloc_ok) {
		for (uint32_t k = 0; k < total_signals; k++) {
			prealloc[k] = panthor_alloc_zero<struct panthor_pending_signal>(1);
			if (prealloc[k] == NULL) {
				alloc_ok = false;
				break;
			}
		}
	}
	if (!alloc_ok) {
		if (prealloc != NULL) {
			for (uint32_t k = 0; k < total_signals; k++) {
				if (prealloc[k] != NULL) panthor_free_arr(prealloc[k], 1);
			}
			panthor_free_arr(prealloc, total_signals);
		}
		(void)panthor_exec_wait_seq(&st->ops, pending_seq, 5000000000LL);
		for (uint32_t i = 0; i < count; i++) {
			panthor_signal_sync_ops(st, sync_lists[i], sync_counts[i]);
		}
		return;
	}
	uint32_t used = 0U;
	panthor_sync_dispatch_lock();
	panthor_lock_acquire(&st->sync_lock);
	if (!st->closed) {
		for (uint32_t i = 0; i < count; i++) {
			const struct drm_panthor_sync_op *sops = sync_lists[i];
			uint32_t sc = sync_counts[i];
			for (uint32_t j = 0; j < sc; j++) {
				if ((sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) == 0U) {
					continue;
				}
				struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, sops[j].handle);
				if (so == NULL || used >= total_signals) {
					continue;
				}
				uint32_t htype = sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
				bool is_tl = (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ);
				uint64_t dpt = is_tl ? sops[j].timeline_value : 0ULL;
				if (!is_tl) {
					so->gen++;
					so->signaled = false;
				} else if (dpt > so->last_submitted_point) {
					so->last_submitted_point = dpt;
				}
				struct panthor_pending_signal *node = prealloc[used++];
				prealloc[used - 1U] = NULL;
				node->seq = pending_seq;
				node->handle = sops[j].handle;
				node->dst_point = dpt;
				node->sync_gen = so->gen;
				node->grp_backend = NULL;
				node->queue_index = 0U;
				node->next = st->pending_signals;
				st->pending_signals = node;
				panthor_syncobj_refresh_pending_summary_locked(st, sops[j].handle, so);
			}
		}
	}
	panthor_lock_release(&st->sync_lock);
	panthor_sync_dispatch_unlock();
	for (uint32_t k = 0; k < total_signals; k++) {
		if (prealloc[k] != NULL) panthor_free_arr(prealloc[k], 1);
	}
	panthor_free_arr(prealloc, total_signals);
	if (st->ops.wait_seq(st->ops.ctx, pending_seq, 0LL) == MTK_PANTHOR_OK) {
		HakiosPanthorOnSeqComplete(pending_seq, 0);
	}
}

static PanthorIOReturn
panthor_handle_vm_bind(struct panthor_client_state *st, struct drm_panthor_vm_bind *req)
{
	if ((req->flags & ~((uint32_t)DRM_PANTHOR_VM_BIND_ASYNC)) != 0) {
		return kIOReturnBadArgument;
	}
	if (req->ops.count == 0) {
		return kIOReturnSuccess;
	}
	if (req->ops.count > PANTHOR_MAX_ARRAY_OPS) {
		return kIOReturnBadArgument;
	}

	uint32_t count = req->ops.count;
	bool is_async = (req->flags & (uint32_t)DRM_PANTHOR_VM_BIND_ASYNC) != 0;

	struct drm_panthor_vm_bind_op *ops = panthor_alloc_zero<struct drm_panthor_vm_bind_op>(count);
	struct drm_panthor_sync_op **sync_lists = panthor_alloc_zero<struct drm_panthor_sync_op *>(count);
	uint32_t *sync_counts = panthor_alloc_zero<uint32_t>(count);
	if (ops == NULL || sync_lists == NULL || sync_counts == NULL) {
		panthor_free_arr(ops, count);
		panthor_free_arr(sync_lists, count);
		panthor_free_arr(sync_counts, count);
		return kIOReturnNoMemory;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	uint64_t wait_need_seq = 0ULL;
	uint64_t batch_pending_seq = 0ULL;
	for (uint32_t i = 0; i < count; i++) {
		ret = panthor_copyin_obj_array_elem(&req->ops, i, &ops[i]);
		if (ret != kIOReturnSuccess) {
			goto out;
		}
		if (!is_async && ops[i].syncs.count != 0) {
			ret = kIOReturnBadArgument;
			goto out;
		}
		ret = panthor_copyin_sync_ops(st, &ops[i].syncs, &sync_lists[i], &sync_counts[i]);
		if (ret != kIOReturnSuccess) {
			goto out;
		}
	}

	ret = panthor_vm_bind_eval_wait_syncs(st, sync_lists, sync_counts, count, is_async, &wait_need_seq);
	if (ret != kIOReturnSuccess) {
		goto out;
	}
	batch_pending_seq = wait_need_seq;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		ret = kIOReturnNotOpen;
		goto out;
	}
	{
		struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->vm_id);
		if (vm == NULL) {
			panthor_lock_release(&st->lock);
			ret = kIOReturnNotFound;
			goto out;
		}
		panthor_vm_reap_deferred_unmaps_locked(st, vm, false);

		if (!is_async && st->ops.wait_seq != NULL) {
			for (uint32_t iter = 0; iter < 8U; iter++) {
				uint64_t drain_seq = 0ULL;
				for (uint32_t ui = 0; ui < count; ui++) {
					if ((ops[ui].flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MASK) !=
					    (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
						continue;
					}
					if (ops[ui].size == 0ULL || ops[ui].va > UINT64_MAX - ops[ui].size) {
						continue;
					}
					uint64_t need = panthor_vm_unmap_need_seq_locked(vm, ops[ui].va, ops[ui].va + ops[ui].size);
					if (need > drain_seq) drain_seq = need;
				}
				if (drain_seq <= vm->last_drained_seq) {
					break;
				}
				if (st->ops.wait_seq(st->ops.ctx, drain_seq, 0LL) == MTK_PANTHOR_OK) {
					vm->last_drained_seq = drain_seq;
					break;
				}
				panthor_lock_release(&st->lock);
				(void)panthor_exec_wait_seq(&st->ops, drain_seq, 5000000000LL);
				panthor_lock_acquire(&st->lock);
				if (st->closed) {
					panthor_lock_release(&st->lock);
					ret = kIOReturnNotOpen;
					goto out;
				}
				vm = panthor_vm_lookup_locked(st, req->vm_id);
				if (vm == NULL) {
					panthor_lock_release(&st->lock);
					ret = kIOReturnNotFound;
					goto out;
				}
				if (drain_seq > vm->last_drained_seq) {
					vm->last_drained_seq = drain_seq;
				}
			}
		}

		const uint32_t valid_map_flags = (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
		    (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
		    (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
		    (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE;

		bool batch_mmu_flush = (count > 1U) &&
		    ((st->ops.flags & (uint32_t)MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH) != 0U);
		uint64_t flush_lo = UINT64_MAX;
		uint64_t flush_hi = 0ULL;
		bool flush_mem = false;
		uint32_t hw_ops_batched = 0U;

		for (uint32_t i = 0; i < count; i++) {
			const struct drm_panthor_vm_bind_op *op = &ops[i];
			uint32_t op_type = op->flags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
			uint32_t mflags = op->flags & ~(uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

			if (op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
				if (vm->state != DRM_PANTHOR_VM_STATE_USABLE) {
					ret = kIOReturnBadArgument;
					break;
				}
				if ((mflags & ~valid_map_flags) != 0 || op->size == 0 ||
				    (op->va & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
				    (op->size & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
				    (op->bo_offset & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
				    op->va > UINT64_MAX - op->size ||
				    op->va + op->size > vm->user_va_range) {
					ret = kIOReturnBadArgument;
					break;
				}

				if (vm->deferred_unmaps != NULL) {
					if (batch_mmu_flush && hw_ops_batched > 0U && flush_hi > flush_lo) {
						(void)panthor_vm_batch_flush_locked(st, vm, flush_lo, flush_hi, flush_mem);
						flush_lo = UINT64_MAX;
						flush_hi = 0ULL;
						flush_mem = false;
						hw_ops_batched = 0U;
					}
					ret = panthor_vm_drain_deferred_overlap_locked(st, req->vm_id, &vm, op->va, op->size);
					if (ret != kIOReturnSuccess) {
						break;
					}
				}

				bool is_sparse = (mflags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) != 0;
				struct panthor_bo *bo = NULL;
				if (is_sparse) {
					if (op->bo_handle != 0 || op->bo_offset != 0 ||
					    (mflags & (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) == 0) {
						ret = kIOReturnBadArgument;
						break;
					}
				} else {
					bo = panthor_bo_lookup_locked(st, op->bo_handle);
					if (bo == NULL) {
						ret = kIOReturnNotFound;
						break;
					}
					if (bo->exclusive_vm_id != 0 && bo->exclusive_vm_id != vm->id) {
						ret = kIOReturnBadArgument;
						break;
					}
					if (op->bo_offset > bo->backing.size ||
					    op->size > bo->backing.size - op->bo_offset) {
						ret = kIOReturnBadArgument;
						break;
					}
					if (bo->read_only) {
						mflags |= (uint32_t)DRM_PANTHOR_VM_BIND_OP_MAP_READONLY;
					}
				}

				if (panthor_vm_has_overlap_locked(vm, op->va, op->size)) {
					ret = kIOReturnBadArgument;
					break;
				}

				struct panthor_vm_mapping *m = panthor_alloc_zero<struct panthor_vm_mapping>(1);
				if (m == NULL) {
					ret = kIOReturnNoMemory;
					break;
				}

				if (st->ops.vm_bind != NULL) {
					struct mtk_panthor_vm_bind_req breq;
					memset(&breq, 0, sizeof(breq));
					breq.op_type = op_type;
					breq.map_flags = mflags;
					breq.va = op->va;
					breq.size = op->size;
					breq.bo_offset = op->bo_offset;
					breq.bo = bo != NULL ? &bo->backing : NULL;
					if (batch_mmu_flush) {
						breq.batch_flags = (uint32_t)MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH;
					}
					int err = st->ops.vm_bind(st->ops.ctx, vm->backend, &breq);
					if (err != 0) {
						panthor_free_arr(m, 1);
						ret = panthor_status_to_ioreturn(err);
						break;
					}
					if (batch_mmu_flush) {
						if (op->va < flush_lo) flush_lo = op->va;
						if (op->va + op->size > flush_hi) flush_hi = op->va + op->size;
						hw_ops_batched++;
					}
				}

				m->va = op->va;
				m->size = op->size;
				m->bo_offset = op->bo_offset;
				m->map_flags = mflags;
				m->bo = bo;
				if (bo != NULL) {
					bo->in_bo_cache = false;
					bo->cache_enter_seq = 0ULL;
					panthor_bo_retain_locked(bo);
				}
				m->next = vm->mappings;
				vm->mappings = m;

			} else if (op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
				if (mflags != 0 || op->bo_handle != 0 || op->bo_offset != 0 ||
				    op->size == 0 ||
				    (op->va & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
				    (op->size & (MTK_PANTHOR_GPU_PAGE_SIZE - 1ULL)) != 0 ||
				    op->va > UINT64_MAX - op->size ||
				    op->va + op->size > vm->user_va_range) {
					ret = kIOReturnBadArgument;
					break;
				}
				uint64_t need_seq = is_async ? panthor_vm_unmap_need_seq_locked(vm, op->va, op->va + op->size) : 0ULL;
				if (is_async && wait_need_seq > need_seq) {
					need_seq = wait_need_seq;
				}
				bool defer_unmap = false;
				if (is_async && need_seq > vm->last_drained_seq && st->ops.wait_seq != NULL) {
					if (st->ops.wait_seq(st->ops.ctx, need_seq, 0LL) == MTK_PANTHOR_OK) {
						vm->last_drained_seq = need_seq;
					} else {
						defer_unmap = true;
					}
				}
				if (defer_unmap) {
					struct panthor_deferred_unmap *du = panthor_alloc_zero<struct panthor_deferred_unmap>(1);
					if (du == NULL) {
						ret = kIOReturnNoMemory;
						break;
					}
					du->va = op->va;
					du->size = op->size;
					du->need_seq = need_seq;
					ret = panthor_vm_collect_unmap_locked(st, vm, op->va, op->size, &du->bos);
					if (ret != kIOReturnSuccess) {
						panthor_deferred_unmap_free_bos_locked(st, du->bos);
						panthor_free_arr(du, 1);
						break;
					}
					du->next = vm->deferred_unmaps;
					vm->deferred_unmaps = du;
					if (need_seq > batch_pending_seq) {
						batch_pending_seq = need_seq;
					}
				} else {
					if (st->ops.vm_bind != NULL) {
						struct mtk_panthor_vm_bind_req breq;
						memset(&breq, 0, sizeof(breq));
						breq.op_type = op_type;
						breq.va = op->va;
						breq.size = op->size;
						if (batch_mmu_flush) {
							breq.batch_flags = (uint32_t)MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH;
						}
						int err = st->ops.vm_bind(st->ops.ctx, vm->backend, &breq);
						if (err != 0) {
							ret = panthor_status_to_ioreturn(err);
							break;
						}
						if (batch_mmu_flush) {
							if (op->va < flush_lo) flush_lo = op->va;
							if (op->va + op->size > flush_hi) flush_hi = op->va + op->size;
							flush_mem = true;
							hw_ops_batched++;
						}
					}
					ret = panthor_vm_unmap_range_locked(st, vm, op->va, op->size);
					if (ret != kIOReturnSuccess) {
						break;
					}
				}

			} else if (op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
				if (!is_async || mflags != 0 || op->bo_handle != 0 ||
				    op->bo_offset != 0 || op->va != 0 || op->size != 0 ||
				    sync_counts[i] == 0) {
					ret = kIOReturnBadArgument;
					break;
				}
				if (st->ops.vm_bind != NULL) {
					struct mtk_panthor_vm_bind_req breq;
					memset(&breq, 0, sizeof(breq));
					breq.op_type = op_type;
					int err = st->ops.vm_bind(st->ops.ctx, vm->backend, &breq);
					if (err != 0) {
						ret = panthor_status_to_ioreturn(err);
						break;
					}
				}
			} else {
				ret = kIOReturnBadArgument;
				break;
			}
		}

		if (vm != NULL && batch_mmu_flush && hw_ops_batched > 0U && flush_hi > flush_lo) {
			int ferr = panthor_vm_batch_flush_locked(st, vm, flush_lo, flush_hi, flush_mem);
			if (ret == kIOReturnSuccess && ferr != 0) {
				ret = panthor_status_to_ioreturn(ferr);
			}
		}
	}
	panthor_lock_release(&st->lock);

	if (ret == kIOReturnSuccess) {
		panthor_vm_bind_emit_signals(st, sync_lists, sync_counts, count,
		    is_async ? batch_pending_seq : 0ULL);
	}
out:
	for (uint32_t i = 0; i < count; i++) {
		if (sync_lists[i] != NULL) {
			panthor_free_arr(sync_lists[i], sync_counts[i]);
		}
	}
	panthor_free_arr(ops, count);
	panthor_free_arr(sync_lists, count);
	panthor_free_arr(sync_counts, count);
	return ret;
}

static PanthorIOReturn
panthor_handle_bo_create(struct panthor_client_state *st, struct drm_panthor_bo_create *req)
{
	const uint32_t valid_flags = (uint32_t)DRM_PANTHOR_BO_NO_MMAP |
	    (uint32_t)DRM_PANTHOR_BO_WB_MMAP;
	uint64_t aligned_size = 0;

	if (req->pad != 0 || (req->flags & ~valid_flags) != 0 ||
	    !panthor_round_page(req->size, &aligned_size)) {
		return kIOReturnBadArgument;
	}

	uint32_t page_count = (uint32_t)(aligned_size / MTK_PANTHOR_GPU_PAGE_SIZE);
	struct panthor_bo *bo = panthor_alloc_zero<struct panthor_bo>(1);
	uint64_t *phys_pages = panthor_alloc_zero<uint64_t>(page_count);
	if (bo == NULL || phys_pages == NULL) {
		panthor_free_arr(bo, 1);
		panthor_free_arr(phys_pages, page_count);
		return kIOReturnNoMemory;
	}

	void *kva = NULL;
	bool prepared = false;
	PanthorMemDesc *mem = panthor_mem_create_bo(aligned_size, req->flags, &kva,
	    phys_pages, page_count, &prepared);
	if (mem == NULL) {
		panthor_free_arr(bo, 1);
		panthor_free_arr(phys_pages, page_count);
		return kIOReturnNoMemory;
	}

	bo->refcnt = 1U;
	bo->exclusive_vm_id = req->exclusive_vm_id;
	bo->create_flags = req->flags;
	bo->extra_flags = 0;
	bo->read_only = false;
	bo->prepared = prepared;
	bo->memory = mem;
	bo->backing.size = aligned_size;
	bo->backing.page_count = page_count;
	bo->backing.flags = req->flags;
	bo->backing.extra_flags = 0;
	bo->backing.phys_pages = phys_pages;
	bo->backing.kva = kva;
	bo->backing.read_only = false;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		if (prepared) {
			panthor_mem_complete(mem);
		}
		panthor_mem_release(mem);
		panthor_free_arr(phys_pages, page_count);
		panthor_free_arr(bo, 1);
		return kIOReturnNotOpen;
	}
	if (req->exclusive_vm_id != 0) {
		struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->exclusive_vm_id);
		if (vm == NULL) {
			panthor_lock_release(&st->lock);
			if (prepared) {
				panthor_mem_complete(mem);
			}
			panthor_mem_release(mem);
			panthor_free_arr(phys_pages, page_count);
			panthor_free_arr(bo, 1);
			return kIOReturnNotFound;
		}
	}

	uint32_t slot = PANTHOR_MAX_BOS;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t idx = (st->next_bo_cursor + n) % PANTHOR_MAX_BOS;
		if (st->bos[idx] == NULL) {
			slot = idx;
			break;
		}
	}
	if (slot >= PANTHOR_MAX_BOS) {
		panthor_lock_release(&st->lock);
		if (prepared) {
			panthor_mem_complete(mem);
		}
		panthor_mem_release(mem);
		panthor_free_arr(phys_pages, page_count);
		panthor_free_arr(bo, 1);
		return kIOReturnNoMemory;
	}

	if (st->ops.bo_alloc_pages != NULL) {
		int err = st->ops.bo_alloc_pages(st->ops.ctx, aligned_size, req->flags, &bo->backing);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			if (prepared) {
				panthor_mem_complete(mem);
			}
			panthor_mem_release(mem);
			panthor_free_arr(phys_pages, page_count);
			panthor_free_arr(bo, 1);
			return panthor_status_to_ioreturn(err);
		}
	}

	bo->handle = slot + 1U;
	st->bos[slot] = bo;
	st->next_bo_cursor = (slot + 1U) % PANTHOR_MAX_BOS;
	st->live_bos++;
	if ((bo->create_flags & (uint32_t)DRM_PANTHOR_BO_WB_MMAP) != 0U) {
		panthor_bo_link_flush_list_locked(st, bo, 2U);
	}
	panthor_lock_release(&st->lock);

	req->size = aligned_size;
	req->handle = bo->handle;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_gem_close(struct panthor_client_state *st, struct drm_gem_close *req)
{
	if (req->pad != 0 || req->handle == 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_bo *bo = panthor_bo_lookup_locked(st, req->handle);
	if (bo == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	st->bos[req->handle - 1U] = NULL;
	bo->handle = 0;
	panthor_bo_unlink_flush_list_locked(st, bo);
	panthor_bo_release_locked(st, bo);
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_bo_mmap_offset(struct panthor_client_state *st, struct drm_panthor_bo_mmap_offset *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_bo *bo = panthor_bo_lookup_locked(st, req->handle);
	if (bo == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	if ((bo->create_flags & (uint32_t)DRM_PANTHOR_BO_NO_MMAP) != 0) {
		panthor_lock_release(&st->lock);
		return kIOReturnBadArgument;
	}
	req->offset = (uint64_t)bo->handle << 16;
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_bo_set_label(struct panthor_client_state *st, struct drm_panthor_bo_set_label *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	char buf[PANTHOR_BO_LABEL_MAX];
	memset(buf, 0, sizeof(buf));
	if (req->label != 0) {
		for (uint32_t i = 0; i < PANTHOR_BO_LABEL_MAX - 1U; i++) {
			if (panthor_copyin(req->label + i, &buf[i], 1) != 0) {
				return kIOReturnVMError;
			}
			if (buf[i] == '\0') {
				break;
			}
		}
		buf[PANTHOR_BO_LABEL_MAX - 1U] = '\0';
	}

	panthor_lock_acquire(&st->lock);
	struct panthor_bo *bo = panthor_bo_lookup_locked(st, req->handle);
	if (bo == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	memcpy(bo->label, buf, sizeof(bo->label));
	if (strcmp(bo->label, "Unused (BO cache)") == 0) {
		if (!bo->in_bo_cache) {
			uint64_t cap_seq = st->max_submitted_seq;
			if (bo->exclusive_vm_id != 0U) {
				struct panthor_vm *evm = panthor_vm_lookup_locked(st, bo->exclusive_vm_id);
				if (evm != NULL) {
					cap_seq = evm->last_submitted_seq;
				}
			}
			bo->in_bo_cache = true;
			bo->cache_enter_seq = cap_seq;
		}
	} else {
		bo->in_bo_cache = false;
		bo->cache_enter_seq = 0ULL;
	}
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_set_user_mmio_offset(struct panthor_client_state *st,
    struct drm_panthor_set_user_mmio_offset *req)
{
	if (req->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT &&
	    req->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	st->user_mmio_offset = req->offset;
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_bo_sync(struct panthor_client_state *st, struct drm_panthor_bo_sync *req)
{
	if (req->ops.count == 0) {
		return kIOReturnSuccess;
	}
	if (req->ops.count > PANTHOR_MAX_ARRAY_OPS) {
		return kIOReturnBadArgument;
	}
	uint32_t count = req->ops.count;
	struct drm_panthor_bo_sync_op *ops = panthor_alloc_zero<struct drm_panthor_bo_sync_op>(count);
	if (ops == NULL) {
		return kIOReturnNoMemory;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	for (uint32_t i = 0; i < count; i++) {
		ret = panthor_copyin_obj_array_elem(&req->ops, i, &ops[i]);
		if (ret != kIOReturnSuccess) {
			panthor_free_arr(ops, count);
			return ret;
		}
		if (ops[i].type != (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH &&
		    ops[i].type != (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
			panthor_free_arr(ops, count);
			return kIOReturnBadArgument;
		}
	}

	panthor_lock_acquire(&st->lock);
	for (uint32_t i = 0; i < count; i++) {
		struct panthor_bo *bo = panthor_bo_lookup_locked(st, ops[i].handle);
		if (bo == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
		if (ops[i].offset > bo->backing.size ||
		    ops[i].size > bo->backing.size - ops[i].offset) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (bo->surface != NULL) {
			panthor_surface_refresh_if_snapshot(bo->surface, bo->memory);
		}
		if (st->ops.bo_sync != NULL) {
			if (bo->backing.kva == NULL) {
				panthor_bo_flush_to_poc(bo, ops[i].offset, ops[i].size);
			}
			int err = st->ops.bo_sync(st->ops.ctx, &bo->backing, ops[i].type,
			    ops[i].offset, ops[i].size);
			if (err != 0) {
				ret = panthor_status_to_ioreturn(err);
				break;
			}
		} else {
			panthor_bo_flush_to_poc(bo, ops[i].offset, ops[i].size);
		}
		if (bo->surface == NULL &&
		    (bo->create_flags & (uint32_t)DRM_PANTHOR_BO_WB_MMAP) != 0U &&
		    ops[i].type == (uint32_t)DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
			if (!bo->wb_gpu_written) {
				bo->wb_gpu_written = true;
				uint32_t cur = __atomic_load_n(&st->wb_gpu_written_count, __ATOMIC_RELAXED);
				__atomic_store_n(&st->wb_gpu_written_count, cur + 1U, __ATOMIC_RELEASE);
			}
		}
		if (bo->surface != NULL && ops[i].size > 0ULL) {
			uint64_t surf_size = panthor_surface_alloc_size(bo->surface);
			if (surf_size == 0ULL || surf_size > bo->backing.size) {
				surf_size = bo->backing.size;
			}
			uint32_t cur_seed = panthor_surface_get_seed(bo->surface);
			uint32_t cur_cpu_gen = panthor_surface_get_cpu_gen(bo->surface);
			if (cur_seed != bo->bo_sync_cov_seed || cur_cpu_gen != bo->bo_sync_cov_gen) {
				bo->bo_sync_cov_end = 0ULL;
				bo->bo_sync_cov_seed = cur_seed;
				bo->bo_sync_cov_gen = cur_cpu_gen;
			}
			if (ops[i].offset <= bo->bo_sync_cov_end) {
				uint64_t end_off = ops[i].offset + ops[i].size;
				if (end_off > bo->bo_sync_cov_end) {
					bo->bo_sync_cov_end = end_off;
				}
			}
			uint64_t now_ns = panthor_now_ns(&st->ops);
			uint64_t stamp_ns = (now_ns != 0ULL) ? now_ns : 1ULL;
			if ((ops[i].offset == 0ULL && ops[i].size >= surf_size) ||
			    bo->bo_sync_cov_end >= surf_size) {
				bo->last_seed = cur_seed;
				bo->last_cpu_gen = cur_cpu_gen;
				bo->last_flush_ns = stamp_ns;
			} else if (bo->last_flush_ns != 0ULL &&
			    bo->last_seed == cur_seed && bo->last_cpu_gen == cur_cpu_gen) {
				bo->last_seed = cur_seed;
				bo->last_cpu_gen = cur_cpu_gen;
				bo->last_flush_ns = stamp_ns;
			}
		}
	}
	panthor_lock_release(&st->lock);
	panthor_free_arr(ops, count);
	return ret;
}

static PanthorIOReturn
panthor_handle_bo_query_info(struct panthor_client_state *st, struct drm_panthor_bo_query_info *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_bo *bo = panthor_bo_lookup_locked(st, req->handle);
	if (bo == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	req->create_flags = bo->create_flags;
	req->extra_flags = bo->extra_flags;
	req->pad = 0;
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_group_create(struct panthor_client_state *st, struct drm_panthor_group_create *req)
{
	if (req->pad != 0 || req->priority > (uint8_t)PANTHOR_GROUP_PRIORITY_REALTIME) {
		return kIOReturnBadArgument;
	}
	if (req->queues.count == 0 || req->queues.count > PANTHOR_MAX_QUEUES_PER_GROUP) {
		return kIOReturnBadArgument;
	}
	if (panthor_popcount64(req->compute_core_mask) < req->max_compute_cores ||
	    panthor_popcount64(req->fragment_core_mask) < req->max_fragment_cores ||
	    panthor_popcount64(req->tiler_core_mask) < req->max_tiler_cores) {
		return kIOReturnBadArgument;
	}

	uint32_t qcount = req->queues.count;
	struct drm_panthor_queue_create *queues = panthor_alloc_zero<struct drm_panthor_queue_create>(qcount);
	if (queues == NULL) {
		return kIOReturnNoMemory;
	}
	for (uint32_t i = 0; i < qcount; i++) {
		PanthorIOReturn rc = panthor_copyin_obj_array_elem(&req->queues, i, &queues[i]);
		if (rc != kIOReturnSuccess) {
			panthor_free_arr(queues, qcount);
			return rc;
		}
		if (queues[i].pad[0] != 0 || queues[i].pad[1] != 0 || queues[i].pad[2] != 0 ||
		    queues[i].priority > 15U ||
		    queues[i].ringbuf_size < MTK_PANTHOR_GPU_PAGE_SIZE ||
		    (queues[i].ringbuf_size & (MTK_PANTHOR_GPU_PAGE_SIZE - 1U)) != 0) {
			panthor_free_arr(queues, qcount);
			return kIOReturnBadArgument;
		}
	}

	struct panthor_group *grp = panthor_alloc_zero<struct panthor_group>(1);
	if (grp == NULL) {
		panthor_free_arr(queues, qcount);
		return kIOReturnNoMemory;
	}

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(grp, 1);
		panthor_free_arr(queues, qcount);
		return kIOReturnNotOpen;
	}
	struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->vm_id);
	if (vm == NULL) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(grp, 1);
		panthor_free_arr(queues, qcount);
		return kIOReturnNotFound;
	}
	if (vm->state != DRM_PANTHOR_VM_STATE_USABLE) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(grp, 1);
		panthor_free_arr(queues, qcount);
		return kIOReturnBadArgument;
	}

	uint32_t slot = PANTHOR_MAX_GROUPS;
	for (uint32_t n = 0; n < PANTHOR_MAX_GROUPS; n++) {
		uint32_t idx = (st->next_group_cursor + n) % PANTHOR_MAX_GROUPS;
		if (st->groups[idx] == NULL) {
			slot = idx;
			break;
		}
	}
	if (slot >= PANTHOR_MAX_GROUPS) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(grp, 1);
		panthor_free_arr(queues, qcount);
		return kIOReturnNoMemory;
	}

	if (st->ops.group_create != NULL) {
		struct mtk_panthor_group_create_req greq;
		memset(&greq, 0, sizeof(greq));
		greq.vm_backend = vm->backend;
		greq.queues = queues;
		greq.queue_count = qcount;
		greq.max_compute_cores = req->max_compute_cores;
		greq.max_fragment_cores = req->max_fragment_cores;
		greq.max_tiler_cores = req->max_tiler_cores;
		greq.priority = req->priority;
		greq.compute_core_mask = req->compute_core_mask;
		greq.fragment_core_mask = req->fragment_core_mask;
		greq.tiler_core_mask = req->tiler_core_mask;
		greq.owner_pid = st->owner_pid;
		memcpy(greq.owner_name, st->owner_name, sizeof(greq.owner_name));
		int err = st->ops.group_create(st->ops.ctx, &greq, &grp->backend);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			panthor_free_arr(grp, 1);
			panthor_free_arr(queues, qcount);
			return panthor_status_to_ioreturn(err);
		}
	}

	panthor_vm_retain_locked(vm);
	grp->handle = slot + 1U;
	grp->queue_count = qcount;
	grp->vm = vm;
	st->groups[slot] = grp;
	st->next_group_cursor = (slot + 1U) % PANTHOR_MAX_GROUPS;
	st->live_groups++;
	panthor_lock_release(&st->lock);

	panthor_free_arr(queues, qcount);
	req->group_handle = grp->handle;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_group_destroy(struct panthor_client_state *st, struct drm_panthor_group_destroy *req)
{
	if (req->pad != 0 || req->group_handle == 0 || req->group_handle > PANTHOR_MAX_GROUPS) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_group *grp = st->groups[req->group_handle - 1U];
	if (grp == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	st->groups[req->group_handle - 1U] = NULL;
	if (st->ops.group_destroy != NULL && grp->backend != NULL) {
		st->ops.group_destroy(st->ops.ctx, grp->backend);
		grp->backend = NULL;
	}
	panthor_vm_release_locked(st, grp->vm);
	if (st->live_groups > 0) {
		st->live_groups--;
	}
	panthor_free_arr(grp, 1);
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

struct panthor_pre_doorbell_ctx {
	struct panthor_client_state           *st;
	void                                  *grp_backend;
	const struct drm_panthor_queue_submit *submits;
	struct drm_panthor_sync_op           **sync_lists;
	const uint32_t                        *sync_counts;
	uint32_t                               submit_count;
	struct panthor_pending_signal        **prealloc;
	uint32_t                               prealloc_count;
	uint32_t                               prealloc_used;
	bool                                   invoked;
};

static void
panthor_pre_doorbell_register(void *cb_ctx, uint64_t last_seq,
    const uint64_t *per_submit_seqs, uint32_t submit_count, bool rang_hw)
{
	struct panthor_pre_doorbell_ctx *pctx = static_cast<struct panthor_pre_doorbell_ctx *>(cb_ctx);
	(void)rang_hw;
	if (pctx == NULL || pctx->st == NULL) {
		return;
	}
	struct panthor_client_state *st = pctx->st;
	pctx->invoked = true;
	if (pctx->prealloc_count == 0U) {
		return;
	}

	panthor_sync_dispatch_lock();
	panthor_lock_acquire(&st->sync_lock);
	if (!st->closed) {
		uint32_t nsubs = (submit_count < pctx->submit_count) ? submit_count : pctx->submit_count;
		for (uint32_t i = 0; i < nsubs; i++) {
			uint64_t sseq = (per_submit_seqs != NULL && per_submit_seqs[i] != 0ULL) ?
			    per_submit_seqs[i] : last_seq;
			uint32_t qidx = pctx->submits[i].queue_index;
			const struct drm_panthor_sync_op *sops = pctx->sync_lists[i];
			uint32_t scount = pctx->sync_counts[i];
			for (uint32_t j = 0; j < scount; j++) {
				if ((sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) == 0U) {
					continue;
				}
				struct panthor_syncobj *so = panthor_syncobj_lookup_locked(st, sops[j].handle);
				if (so == NULL || pctx->prealloc_used >= pctx->prealloc_count) {
					continue;
				}
				uint32_t htype = sops[j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
				bool is_tl = (htype == (uint32_t)DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ);
				uint64_t dpt = is_tl ? sops[j].timeline_value : 0ULL;

				if (!is_tl) {
					so->gen++;
					so->signaled = false;
				} else if (dpt > so->last_submitted_point) {
					so->last_submitted_point = dpt;
				}

				struct panthor_pending_signal *node = pctx->prealloc[pctx->prealloc_used++];
				pctx->prealloc[pctx->prealloc_used - 1U] = NULL;
				node->seq = sseq;
				node->handle = sops[j].handle;
				node->dst_point = dpt;
				node->sync_gen = so->gen;
				node->grp_backend = pctx->grp_backend;
				node->queue_index = qidx;
				node->next = st->pending_signals;
				st->pending_signals = node;

				so->has_pending_seq = true;
				so->pending_seq = sseq;
				so->pending_point = dpt;
				so->pending_grp = pctx->grp_backend;
				so->pending_queue = qidx;
			}
		}
	}
	panthor_lock_release(&st->sync_lock);
	panthor_sync_dispatch_unlock();
}

static PanthorIOReturn
panthor_handle_group_submit(struct panthor_client_state *st, struct drm_panthor_group_submit *req)
{
	if (req->pad != 0 || req->group_handle == 0 || req->group_handle > PANTHOR_MAX_GROUPS) {
		return kIOReturnBadArgument;
	}
	if (req->queue_submits.count == 0) {
		return kIOReturnSuccess;
	}
	if (req->queue_submits.count > PANTHOR_MAX_ARRAY_OPS) {
		return kIOReturnBadArgument;
	}

	uint32_t count = req->queue_submits.count;
	struct drm_panthor_queue_submit *submits = panthor_alloc_zero<struct drm_panthor_queue_submit>(count);
	struct drm_panthor_sync_op **sync_lists = panthor_alloc_zero<struct drm_panthor_sync_op *>(count);
	uint32_t *sync_counts = panthor_alloc_zero<uint32_t>(count);
	if (submits == NULL || sync_lists == NULL || sync_counts == NULL) {
		panthor_free_arr(submits, count);
		panthor_free_arr(sync_lists, count);
		panthor_free_arr(sync_counts, count);
		return kIOReturnNoMemory;
	}

	PanthorIOReturn ret = kIOReturnSuccess;
	for (uint32_t i = 0; i < count; i++) {
		ret = panthor_copyin_obj_array_elem(&req->queue_submits, i, &submits[i]);
		if (ret != kIOReturnSuccess) {
			goto out;
		}
		if (submits[i].pad != 0) {
			ret = kIOReturnBadArgument;
			goto out;
		}
		if (submits[i].stream_size == 0) {
			if (submits[i].stream_addr != 0) {
				ret = kIOReturnBadArgument;
				goto out;
			}
		} else {
			if ((submits[i].stream_size & 7U) != 0 ||
			    (submits[i].stream_addr & 63ULL) != 0) {
				ret = kIOReturnBadArgument;
				goto out;
			}
		}
		ret = panthor_copyin_sync_ops(st, &submits[i].syncs, &sync_lists[i], &sync_counts[i]);
		if (ret != kIOReturnSuccess) {
			goto out;
		}
	}

	/* Resolve opaque target group backend key & wait on WAIT syncops (Hazard 3) */
	{
		void *target_grp_backend = NULL;
		panthor_lock_acquire(&st->lock);
		if (st->closed) {
			panthor_lock_release(&st->lock);
			ret = kIOReturnNotOpen;
			goto out;
		}
		struct panthor_group *grp0 = st->groups[req->group_handle - 1U];
		if (grp0 == NULL) {
			panthor_lock_release(&st->lock);
			ret = kIOReturnNotFound;
			goto out;
		}
		target_grp_backend = grp0->backend;
		panthor_lock_release(&st->lock);

		for (uint32_t i = 0; i < count; i++) {
			ret = panthor_wait_sync_ops_for_queue(st, sync_lists[i], sync_counts[i],
			    target_grp_backend, submits[i].queue_index);
			if (ret != kIOReturnSuccess) {
				goto out;
			}
		}
	}

	{
		bool is_async = ((st->ops.flags & MTK_PANTHOR_OPS_FLAG_ASYNC_SUBMIT) != 0U) &&
		    (st->ops.group_submit != NULL);
		struct panthor_pending_signal **prealloc = NULL;
		uint32_t total_signals = 0U;

		if (is_async) {
			for (uint32_t i = 0; i < count; i++) {
				for (uint32_t j = 0; j < sync_counts[i]; j++) {
					if ((sync_lists[i][j].flags & (uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL) != 0U) {
						total_signals++;
					}
				}
			}
			if (total_signals > 0U) {
				prealloc = panthor_alloc_zero<struct panthor_pending_signal *>(total_signals);
				if (prealloc == NULL) {
					ret = kIOReturnNoMemory;
					goto out;
				}
				for (uint32_t k = 0; k < total_signals; k++) {
					prealloc[k] = panthor_alloc_zero<struct panthor_pending_signal>(1);
					if (prealloc[k] == NULL) {
						for (uint32_t u = 0; u < k; u++) {
							panthor_free_arr(prealloc[u], 1);
						}
						panthor_free_arr(prealloc, total_signals);
						ret = kIOReturnNoMemory;
						goto out;
					}
				}
			}
		}

		struct panthor_pre_doorbell_ctx pctx;
		memset(&pctx, 0, sizeof(pctx));
		pctx.st = st;
		pctx.submits = submits;
		pctx.sync_lists = sync_lists;
		pctx.sync_counts = sync_counts;
		pctx.submit_count = count;
		pctx.prealloc = prealloc;
		pctx.prealloc_count = total_signals;

		uint64_t submit_seq = 0ULL;
		bool flushed_surfaces = false;

		/* Hazard 7: Unlock-wait-retry loop on backend BUSY with blocking_seq (never leak EBUSY) */
		for (uint32_t retry = 0; retry < 64U; retry++) {
			uint64_t blocking_seq = 0ULL;
			panthor_lock_acquire(&st->lock);
			if (st->closed) {
				panthor_lock_release(&st->lock);
				ret = kIOReturnNotOpen;
				break;
			}
			struct panthor_group *grp = st->groups[req->group_handle - 1U];
			if (grp == NULL) {
				panthor_lock_release(&st->lock);
				ret = kIOReturnNotFound;
				break;
			}
			if ((grp->state & ((uint32_t)DRM_PANTHOR_GROUP_STATE_TIMEDOUT |
			    (uint32_t)DRM_PANTHOR_GROUP_STATE_FATAL_FAULT)) != 0 ||
			    grp->vm->state != DRM_PANTHOR_VM_STATE_USABLE) {
				panthor_lock_release(&st->lock);
				ret = kIOReturnBadArgument;
				break;
			}
			bool bad_queue = false;
			for (uint32_t i = 0; i < count; i++) {
				if (submits[i].queue_index >= grp->queue_count) {
					bad_queue = true;
					break;
				}
			}
			if (bad_queue) {
				panthor_lock_release(&st->lock);
				ret = kIOReturnBadArgument;
				break;
			}

			panthor_vm_reap_deferred_unmaps_locked(st, grp->vm, false);

			/* Bonus 10: O(dirty imported surfaces); WB_MMAP BOs are synced per-batch via BO_SYNC */
			if (!flushed_surfaces) {
				uint64_t now_ns = panthor_now_ns(&st->ops);
				bool flushed_any = false;
				for (struct panthor_bo *bo = st->surface_bos_head; bo != NULL; bo = bo->flush_next) {
					if (bo->surface == NULL) {
						continue;
					}
					uint32_t cur_seed = panthor_surface_get_seed(bo->surface);
					uint32_t cur_cpu_gen = panthor_surface_get_cpu_gen(bo->surface);
					bool need_flush = (bo->last_flush_ns == 0ULL) ||
					    (cur_seed != bo->last_seed) ||
					    (cur_cpu_gen != bo->last_cpu_gen);
					if (need_flush) {
						panthor_surface_refresh_if_snapshot(bo->surface, bo->memory);
						panthor_bo_flush_to_poc(bo, 0ULL, bo->backing.size);
						bo->last_seed = cur_seed;
						bo->last_cpu_gen = cur_cpu_gen;
						bo->last_flush_ns = (now_ns != 0ULL) ? now_ns : 1ULL;
						bo->bo_sync_cov_end = bo->backing.size;
						bo->bo_sync_cov_seed = cur_seed;
						bo->bo_sync_cov_gen = cur_cpu_gen;
						flushed_any = true;
					}
				}
				if (flushed_any) {
					panthor_dsb_sy();
				}
				flushed_surfaces = true;
			}

			submit_seq = 0ULL;
			if (st->ops.group_submit != NULL) {
				struct mtk_panthor_group_submit_req sreq;
				memset(&sreq, 0, sizeof(sreq));
				sreq.group_backend = grp->backend;
				sreq.submits = submits;
				sreq.submit_count = count;
				sreq.out_seq = &submit_seq;
				sreq.out_blocking_seq = &blocking_seq;
				if (is_async) {
					pctx.grp_backend = grp->backend;
					sreq.pre_doorbell_cb = panthor_pre_doorbell_register;
					sreq.pre_doorbell_ctx = &pctx;
				}
				int err = st->ops.group_submit(st->ops.ctx, &sreq);
				if (err == MTK_PANTHOR_ERR_BUSY && blocking_seq != 0ULL &&
				    st->ops.wait_seq != NULL) {
					panthor_lock_release(&st->lock);
					int wrc = panthor_exec_wait_seq(&st->ops, blocking_seq, 5000000000LL);
					if (wrc != MTK_PANTHOR_OK) {
						ret = panthor_status_to_ioreturn(wrc);
						break;
					}
					continue;
				}
				if (err != 0) {
					panthor_lock_release(&st->lock);
					ret = panthor_status_to_ioreturn(err);
					break;
				}
			}
			if (submit_seq == 0ULL) {
				submit_seq = ++st->next_seq;
			}
			if (submit_seq > grp->vm->last_submitted_seq) {
				grp->vm->last_submitted_seq = submit_seq;
			}
			if (submit_seq > st->max_submitted_seq) {
				st->max_submitted_seq = submit_seq;
			}
			/*
			 * Hazard 4: Skip 0 and 0xFFFFFFFFU sentinel values in gs->pad.
			 */
			uint32_t seq32 = (uint32_t)(submit_seq & 0xffffffffULL);
			if (seq32 == 0U || seq32 == 0xFFFFFFFFU) {
				seq32 = 1U;
			}
			req->pad = seq32;
			panthor_lock_release(&st->lock);
			ret = kIOReturnSuccess;
			break;
		}

		/* Free any unconsumed preallocated pending_signal nodes */
		if (prealloc != NULL) {
			for (uint32_t k = 0; k < total_signals; k++) {
				if (prealloc[k] != NULL) {
					panthor_free_arr(prealloc[k], 1);
				}
			}
			panthor_free_arr(prealloc, total_signals);
		}

		if (ret == kIOReturnSuccess && (!is_async || !pctx.invoked)) {
			for (uint32_t i = 0; i < count; i++) {
				panthor_signal_sync_ops(st, sync_lists[i], sync_counts[i]);
			}
		}
	}

out:
	for (uint32_t i = 0; i < count; i++) {
		if (sync_lists[i] != NULL) {
			panthor_free_arr(sync_lists[i], sync_counts[i]);
		}
	}
	panthor_free_arr(submits, count);
	panthor_free_arr(sync_lists, count);
	panthor_free_arr(sync_counts, count);
	return ret;
}

static PanthorIOReturn
panthor_handle_group_get_state(struct panthor_client_state *st,
    struct drm_panthor_group_get_state *req)
{
	if (req->pad != 0 || req->group_handle == 0 || req->group_handle > PANTHOR_MAX_GROUPS) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_group *grp = st->groups[req->group_handle - 1U];
	if (grp == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	uint32_t state = grp->state;
	uint32_t fatal_queues = grp->fatal_queues;
	if (st->ops.group_get_state != NULL && grp->backend != NULL) {
		int err = st->ops.group_get_state(st->ops.ctx, grp->backend, &state, &fatal_queues);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			return panthor_status_to_ioreturn(err);
		}
		grp->state = state;
		grp->fatal_queues = fatal_queues;
	}
	panthor_lock_release(&st->lock);

	req->state = state;
	req->fatal_queues = fatal_queues;
	req->pad = 0;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_tiler_heap_create(struct panthor_client_state *st,
    struct drm_panthor_tiler_heap_create *req)
{
	if (req->initial_chunk_count == 0 ||
	    req->max_chunks < req->initial_chunk_count ||
	    req->chunk_size < PANTHOR_HEAP_CHUNK_MIN ||
	    req->chunk_size > PANTHOR_HEAP_CHUNK_MAX ||
	    (req->chunk_size & (MTK_PANTHOR_GPU_PAGE_SIZE - 1U)) != 0) {
		return kIOReturnBadArgument;
	}

	struct panthor_tiler_heap *heap = panthor_alloc_zero<struct panthor_tiler_heap>(1);
	if (heap == NULL) {
		return kIOReturnNoMemory;
	}

	uint64_t ctx_va = 0;
	uint64_t first_chunk_va = 0;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(heap, 1);
		return kIOReturnNotOpen;
	}
	struct panthor_vm *vm = panthor_vm_lookup_locked(st, req->vm_id);
	if (vm == NULL) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(heap, 1);
		return kIOReturnNotFound;
	}
	if (vm->state != DRM_PANTHOR_VM_STATE_USABLE) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(heap, 1);
		return kIOReturnBadArgument;
	}

	uint32_t slot = PANTHOR_MAX_HEAPS;
	for (uint32_t n = 0; n < PANTHOR_MAX_HEAPS; n++) {
		uint32_t idx = (st->next_heap_cursor + n) % PANTHOR_MAX_HEAPS;
		if (st->heaps[idx] == NULL) {
			slot = idx;
			break;
		}
	}
	if (slot >= PANTHOR_MAX_HEAPS) {
		panthor_lock_release(&st->lock);
		panthor_free_arr(heap, 1);
		return kIOReturnNoMemory;
	}

	if (st->ops.tiler_heap_create != NULL) {
		struct mtk_panthor_tiler_heap_req hreq;
		memset(&hreq, 0, sizeof(hreq));
		hreq.vm_backend = vm->backend;
		hreq.initial_chunk_count = req->initial_chunk_count;
		hreq.chunk_size = req->chunk_size;
		hreq.max_chunks = req->max_chunks;
		hreq.target_in_flight = req->target_in_flight;
		hreq.out_ctx_gpu_va = &ctx_va;
		hreq.out_first_chunk_gpu_va = &first_chunk_va;
		int err = st->ops.tiler_heap_create(st->ops.ctx, &hreq, &heap->backend);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			panthor_free_arr(heap, 1);
			return panthor_status_to_ioreturn(err);
		}
	} else {
		ctx_va = vm->user_va_range + ((uint64_t)(slot + 1U) << 20);
		first_chunk_va = ctx_va + 0x10000ULL;
	}

	panthor_vm_retain_locked(vm);
	heap->handle = slot + 1U;
	heap->vm = vm;
	st->heaps[slot] = heap;
	st->next_heap_cursor = (slot + 1U) % PANTHOR_MAX_HEAPS;
	st->live_heaps++;
	panthor_lock_release(&st->lock);

	req->handle = heap->handle;
	req->tiler_heap_ctx_gpu_va = ctx_va;
	req->first_heap_chunk_gpu_va = first_chunk_va;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_tiler_heap_destroy(struct panthor_client_state *st,
    struct drm_panthor_tiler_heap_destroy *req)
{
	if (req->pad != 0 || req->handle == 0 || req->handle > PANTHOR_MAX_HEAPS) {
		return kIOReturnBadArgument;
	}
	panthor_lock_acquire(&st->lock);
	struct panthor_tiler_heap *heap = st->heaps[req->handle - 1U];
	if (heap == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotFound;
	}
	for (uint32_t iter = 0; iter < 8U; iter++) {
		if (st->ops.wait_seq == NULL || heap->vm == NULL ||
		    heap->vm->last_submitted_seq <= heap->vm->last_drained_seq) {
			break;
		}
		uint64_t drain_seq = heap->vm->last_submitted_seq;
		panthor_lock_release(&st->lock);
		(void)panthor_exec_wait_seq(&st->ops, drain_seq, 5000000000LL);
		panthor_lock_acquire(&st->lock);
		if (st->closed) {
			panthor_lock_release(&st->lock);
			return kIOReturnNotOpen;
		}
		heap = st->heaps[req->handle - 1U];
		if (heap == NULL) {
			panthor_lock_release(&st->lock);
			return kIOReturnNotFound;
		}
		if (heap->vm != NULL && drain_seq > heap->vm->last_drained_seq) {
			heap->vm->last_drained_seq = drain_seq;
		}
	}
	st->heaps[req->handle - 1U] = NULL;
	if (st->ops.tiler_heap_destroy != NULL && heap->backend != NULL) {
		st->ops.tiler_heap_destroy(st->ops.ctx, heap->backend);
		heap->backend = NULL;
	}
	panthor_vm_release_locked(st, heap->vm);
	if (st->live_heaps > 0) {
		st->live_heaps--;
	}
	panthor_free_arr(heap, 1);
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

/* =========================================================================
 * HakiOS Surface & Fence Sequence Selectors (0x7c, 0x7d, 0x7e)
 * ========================================================================= */
static PanthorIOReturn
panthor_handle_hakios_surface(struct panthor_client_state *st, struct hakios_drm_surface *req)
{
	PanthorSurface *s = panthor_surface_copy(req->surface);
	if (s == NULL) {
		return kIOReturnNotFound;
	}

	uint64_t raw_size = panthor_surface_alloc_size(s);
	uint64_t aligned_size = 0;
	if (!panthor_round_page(raw_size, &aligned_size)) {
		panthor_surface_drop(s);
		return kIOReturnNoMemory;
	}

	panthor_surface_fill_info(s, aligned_size, req);
	if (req->handle == HAKIOS_PANTHOR_GPU_DESCRIBE) {
		req->handle = 0;
		panthor_surface_drop(s);
		return kIOReturnSuccess;
	}

	/* Deduplicate: if this client already imported this IOSurface, return its handle */
	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		panthor_surface_drop(s);
		return kIOReturnNotOpen;
	}
	for (uint32_t i = 0; i < PANTHOR_MAX_BOS; i++) {
		if (st->bos[i] != NULL && st->bos[i]->surface == s) {
			req->handle = st->bos[i]->handle;
			panthor_lock_release(&st->lock);
			panthor_surface_drop(s);
			return kIOReturnSuccess;
		}
	}
	panthor_lock_release(&st->lock);

	uint32_t page_count = (uint32_t)(aligned_size / MTK_PANTHOR_GPU_PAGE_SIZE);
	struct panthor_bo *bo = panthor_alloc_zero<struct panthor_bo>(1);
	uint64_t *phys_pages = panthor_alloc_zero<uint64_t>(page_count);
	if (bo == NULL || phys_pages == NULL) {
		panthor_free_arr(bo, 1);
		panthor_free_arr(phys_pages, page_count);
		panthor_surface_drop(s);
		return kIOReturnNoMemory;
	}

	void *kva = NULL;
	bool read_only = false;
	PanthorMemDesc *mem = panthor_surface_make_mem(s, aligned_size, &kva,
	    phys_pages, page_count, &read_only);
	if (mem == NULL) {
		panthor_free_arr(bo, 1);
		panthor_free_arr(phys_pages, page_count);
		panthor_surface_drop(s);
		return kIOReturnNoMemory;
	}

	bo->refcnt = 1U;
	bo->create_flags = 0;
	bo->extra_flags = (uint32_t)DRM_PANTHOR_BO_IS_IMPORTED;
	bo->read_only = read_only;
	bo->memory = mem;
	bo->surface = s;
	bo->backing.size = aligned_size;
	bo->backing.page_count = page_count;
	bo->backing.flags = 0;
	bo->backing.extra_flags = (uint32_t)DRM_PANTHOR_BO_IS_IMPORTED;
	bo->backing.surface_id = req->surface;
	bo->backing.phys_pages = phys_pages;
	bo->backing.kva = kva;
	bo->backing.read_only = read_only;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		panthor_mem_release(mem);
		panthor_free_arr(phys_pages, page_count);
		panthor_free_arr(bo, 1);
		panthor_surface_drop(s);
		return kIOReturnNotOpen;
	}
	/* Re-check deduplication under lock in case of concurrent import */
	for (uint32_t i = 0; i < PANTHOR_MAX_BOS; i++) {
		if (st->bos[i] != NULL && st->bos[i]->surface == s) {
			req->handle = st->bos[i]->handle;
			panthor_lock_release(&st->lock);
			panthor_mem_release(mem);
			panthor_free_arr(phys_pages, page_count);
			panthor_free_arr(bo, 1);
			panthor_surface_drop(s);
			return kIOReturnSuccess;
		}
	}

	uint32_t slot = PANTHOR_MAX_BOS;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t idx = (st->next_bo_cursor + n) % PANTHOR_MAX_BOS;
		if (st->bos[idx] == NULL) {
			slot = idx;
			break;
		}
	}
	if (slot >= PANTHOR_MAX_BOS) {
		panthor_lock_release(&st->lock);
		panthor_mem_release(mem);
		panthor_free_arr(phys_pages, page_count);
		panthor_free_arr(bo, 1);
		panthor_surface_drop(s);
		return kIOReturnNoMemory;
	}

	if (st->ops.bo_import_iosurface_pages != NULL) {
		int err = st->ops.bo_import_iosurface_pages(st->ops.ctx, req->surface,
		    aligned_size, phys_pages, page_count, read_only, &bo->backing);
		if (err != 0) {
			panthor_lock_release(&st->lock);
			panthor_mem_release(mem);
			panthor_free_arr(phys_pages, page_count);
			panthor_free_arr(bo, 1);
			panthor_surface_drop(s);
			return panthor_status_to_ioreturn(err);
		}
	}

	bo->handle = slot + 1U;
	st->bos[slot] = bo;
	st->next_bo_cursor = (slot + 1U) % PANTHOR_MAX_BOS;
	st->live_bos++;
	panthor_bo_link_flush_list_locked(st, bo, 1U);
	panthor_lock_release(&st->lock);

	req->handle = bo->handle;
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_hakios_surface_seq(struct panthor_client_state *st, struct hakios_surface_seq *req)
{
	if (req->pad != 0) {
		return kIOReturnBadArgument;
	}
	PanthorSurface *s = panthor_surface_copy(req->surface);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	panthor_surface_record_seq(s, req->seq);
	if (st != NULL && req->seq != 0ULL && req->seq != 0xFFFFFFFFULL) {
		panthor_lock_acquire(&st->lock);
		for (struct panthor_bo *bo = st->surface_bos_head; bo != NULL; bo = bo->flush_next) {
			if (bo->surface == s && req->seq > bo->last_surface_seq) {
				bo->last_surface_seq = req->seq;
			}
		}
		panthor_lock_release(&st->lock);
	}
	panthor_surface_drop(s);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_handle_hakios_wait(struct panthor_client_state *st, struct hakios_wait *req)
{
	if (req->seq == 0ULL || req->seq == 0xFFFFFFFFULL) {
		return kIOReturnSuccess;
	}
	if (st->ops.wait_seq != NULL) {
		int wrc = panthor_exec_wait_seq(&st->ops, req->seq, req->timeout_ns);
		if (wrc == MTK_PANTHOR_OK &&
		    __atomic_load_n(&st->wb_gpu_written_count, __ATOMIC_ACQUIRE) > 0U) {
			bool flushed = false;
			panthor_lock_acquire(&st->lock);
			for (struct panthor_bo *bo = st->wb_bos_head; bo != NULL; bo = bo->flush_next) {
				if (!bo->wb_gpu_written) {
					continue;
				}
				panthor_bo_flush_to_poc(bo, 0ULL, bo->backing.size);
				bo->wb_gpu_written = false;
				uint32_t cur = __atomic_load_n(&st->wb_gpu_written_count, __ATOMIC_RELAXED);
				if (cur > 0U) {
					__atomic_store_n(&st->wb_gpu_written_count, cur - 1U, __ATOMIC_RELEASE);
				}
				flushed = true;
			}
			if (flushed) {
				panthor_dsb_sy();
			}
			panthor_lock_release(&st->lock);
		}
		return panthor_status_to_ioreturn(wrc);
	}
	return kIOReturnSuccess;
}

/* =========================================================================
 * Client Core Lifecycle, Memory Mapping, and Selector Dispatch
 * ========================================================================= */
static struct panthor_client_state *
panthor_client_state_create(const struct mtk_panthor_backend_ops *ops)
{
	struct panthor_client_state *st = panthor_alloc_zero<struct panthor_client_state>(1);
	if (st == NULL) {
		return NULL;
	}
	if (ops != NULL) {
		st->ops = *ops;
		st->has_ops = true;
	}
	if (st->ops.flush_id_phys_addr == 0) {
		st->ops.flush_id_phys_addr = MTK_PANTHOR_DEGAS_FLUSH_ID_PA;
	}
	if (st->ops.flush_id_size == 0) {
		st->ops.flush_id_size = MTK_PANTHOR_FLUSH_ID_PAGE_SIZE;
	}
	st->user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET_64BIT;
	st->uc_refs = 1;

	if (!panthor_lock_init(&st->lock) || !panthor_lock_init(&st->sync_lock)) {
		panthor_lock_destroy(&st->lock);
		panthor_lock_destroy(&st->sync_lock);
		panthor_free_arr(st, 1);
		return NULL;
	}

	st->bos = panthor_alloc_zero<struct panthor_bo *>(PANTHOR_MAX_BOS);
	st->vms = panthor_alloc_zero<struct panthor_vm *>(PANTHOR_MAX_VMS);
	st->groups = panthor_alloc_zero<struct panthor_group *>(PANTHOR_MAX_GROUPS);
	st->heaps = panthor_alloc_zero<struct panthor_tiler_heap *>(PANTHOR_MAX_HEAPS);
	st->syncobjs = panthor_alloc_zero<struct panthor_syncobj>(PANTHOR_MAX_SYNCOBJS);
	if (st->bos == NULL || st->vms == NULL || st->groups == NULL ||
	    st->heaps == NULL || st->syncobjs == NULL) {
		panthor_free_arr(st->bos, PANTHOR_MAX_BOS);
		panthor_free_arr(st->vms, PANTHOR_MAX_VMS);
		panthor_free_arr(st->groups, PANTHOR_MAX_GROUPS);
		panthor_free_arr(st->heaps, PANTHOR_MAX_HEAPS);
		panthor_free_arr(st->syncobjs, PANTHOR_MAX_SYNCOBJS);
		panthor_lock_destroy(&st->sync_lock);
		panthor_lock_destroy(&st->lock);
		panthor_free_arr(st, 1);
		return NULL;
	}

	/* Register client for async IRQ completion dispatch (Hazard 6) */
	panthor_sync_dispatch_lock();
	st->global_next = gPanthorClients;
	gPanthorClients = st;
	st->registered_global = true;
	panthor_sync_dispatch_unlock();
	return st;
}

static void
panthor_client_state_close(struct panthor_client_state *st)
{
	if (st == NULL) {
		return;
	}

	/*
	 * Step 1 (Hazard 6): Unregister from global async completion dispatch & purge
	 * pending completion records under gPanthorSyncDispatchLock -> st->sync_lock
	 * BEFORE tearing down resources or freeing st (zero UAF with concurrent IRQs!).
	 */
	struct panthor_pending_signal *stale = NULL;
	panthor_sync_dispatch_lock();
	if (st->registered_global) {
		struct panthor_client_state **pp = &gPanthorClients;
		while (*pp != NULL) {
			if (*pp == st) {
				*pp = st->global_next;
				break;
			}
			pp = &(*pp)->global_next;
		}
		st->global_next = NULL;
		st->registered_global = false;
	}
	panthor_lock_acquire(&st->sync_lock);
	st->closed = true;
	stale = st->pending_signals;
	st->pending_signals = NULL;
	panthor_lock_broadcast(&st->sync_lock, &st->sync_event);
	panthor_lock_release(&st->sync_lock);
	panthor_sync_dispatch_unlock();

	while (stale != NULL) {
		struct panthor_pending_signal *n = stale;
		stale = n->next;
		panthor_free_arr(n, 1);
	}

	/*
	 * Step 2: tear down in strict dependency order under st->lock:
	 *   Groups -> Tiler Heaps -> VMs (unmaps & drops BO refs) -> BOs -> FLUSH_ID page
	 */
	panthor_lock_acquire(&st->lock);
	for (uint32_t i = 0; i < PANTHOR_MAX_GROUPS; i++) {
		struct panthor_group *grp = st->groups[i];
		if (grp != NULL) {
			st->groups[i] = NULL;
			if (st->ops.group_destroy != NULL && grp->backend != NULL) {
				st->ops.group_destroy(st->ops.ctx, grp->backend);
				grp->backend = NULL;
			}
			panthor_vm_release_locked(st, grp->vm);
			if (st->live_groups > 0) {
				st->live_groups--;
			}
			panthor_free_arr(grp, 1);
		}
	}

	for (uint32_t i = 0; i < PANTHOR_MAX_HEAPS; i++) {
		struct panthor_tiler_heap *heap = st->heaps[i];
		if (heap != NULL) {
			st->heaps[i] = NULL;
			if (st->ops.tiler_heap_destroy != NULL && heap->backend != NULL) {
				st->ops.tiler_heap_destroy(st->ops.ctx, heap->backend);
				heap->backend = NULL;
			}
			panthor_vm_release_locked(st, heap->vm);
			if (st->live_heaps > 0) {
				st->live_heaps--;
			}
			panthor_free_arr(heap, 1);
		}
	}

	for (uint32_t i = 0; i < PANTHOR_MAX_VMS; i++) {
		struct panthor_vm *vm = st->vms[i];
		if (vm != NULL) {
			st->vms[i] = NULL;
			vm->id = 0;
			panthor_vm_release_locked(st, vm);
		}
	}

	for (uint32_t i = 0; i < PANTHOR_MAX_BOS; i++) {
		struct panthor_bo *bo = st->bos[i];
		if (bo != NULL) {
			st->bos[i] = NULL;
			bo->handle = 0;
			panthor_bo_release_locked(st, bo);
		}
	}

	if (st->flush_id_mem != NULL) {
		panthor_mem_release(st->flush_id_mem);
		st->flush_id_mem = NULL;
	}
	panthor_lock_release(&st->lock);

	/* Step 3: clear syncobj table */
	panthor_lock_acquire(&st->sync_lock);
	memset(st->syncobjs, 0, sizeof(struct panthor_syncobj) * PANTHOR_MAX_SYNCOBJS);
	st->live_syncobjs = 0;
	panthor_lock_release(&st->sync_lock);
}

static void
panthor_client_state_destroy(struct panthor_client_state *st)
{
	if (st == NULL) {
		return;
	}
	panthor_client_state_close(st);
	panthor_free_arr(st->bos, PANTHOR_MAX_BOS);
	panthor_free_arr(st->vms, PANTHOR_MAX_VMS);
	panthor_free_arr(st->groups, PANTHOR_MAX_GROUPS);
	panthor_free_arr(st->heaps, PANTHOR_MAX_HEAPS);
	panthor_free_arr(st->syncobjs, PANTHOR_MAX_SYNCOBJS);
	panthor_lock_destroy(&st->sync_lock);
	panthor_lock_destroy(&st->lock);
	panthor_free_arr(st, 1);
}

static PanthorIOReturn
panthor_client_map_memory(struct panthor_client_state *st, uint32_t type,
    PanthorOptionBits *options, PanthorMemDesc **memory)
{
	if (st == NULL || options == NULL || memory == NULL) {
		return kIOReturnBadArgument;
	}
	*memory = NULL;
	*options = 0;

	panthor_lock_acquire(&st->lock);
	if (st->closed) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotOpen;
	}

	/*
	 * Magic handle 0xfffffffeU (HAKIOS_PANTHOR_FLUSH_ID_TYPE in hakios_drm.c):
	 * Expose CSF_GPU_LATEST_FLUSH_ID (0x13010000, 4 KiB) strictly READ-ONLY!
	 */
	if (type == HAKIOS_PANTHOR_FLUSH_ID_TYPE) {
		if (st->flush_id_mem == NULL) {
			st->flush_id_mem = panthor_mem_create_phys_ro(
			    st->ops.flush_id_phys_addr, st->ops.flush_id_size);
			if (st->flush_id_mem == NULL) {
				panthor_lock_release(&st->lock);
				return kIOReturnNoMemory;
			}
		}
		panthor_mem_retain(st->flush_id_mem);
		*memory = st->flush_id_mem;
		*options = kIOMapReadOnly | kIOMapInhibitCache;
		panthor_lock_release(&st->lock);
		return kIOReturnSuccess;
	}

	struct panthor_bo *bo = panthor_bo_lookup_locked(st, type);
	if (bo == NULL || bo->memory == NULL) {
		panthor_lock_release(&st->lock);
		return kIOReturnBadArgument;
	}
	if ((bo->create_flags & (uint32_t)DRM_PANTHOR_BO_NO_MMAP) != 0) {
		panthor_lock_release(&st->lock);
		return kIOReturnNotPermitted;
	}

	panthor_mem_retain(bo->memory);
	*memory = bo->memory;
	if (bo->read_only) {
		*options = kIOMapReadOnly;
	} else {
		*options = 0;
	}
	panthor_lock_release(&st->lock);
	return kIOReturnSuccess;
}

static PanthorIOReturn
panthor_client_dispatch(struct panthor_client_state *st, uint32_t selector,
    const void *in_buf, size_t in_size, void *out_buf, size_t *in_out_size)
{
	union {
		struct drm_gem_close                 gem_close;
		struct drm_panthor_dev_query         dev_query;
		struct drm_panthor_vm_create         vm_create;
		struct drm_panthor_vm_destroy        vm_destroy;
		struct drm_panthor_vm_bind           vm_bind;
		struct drm_panthor_vm_get_state      vm_get_state;
		struct drm_panthor_bo_create         bo_create;
		struct drm_panthor_bo_mmap_offset    bo_mmap_offset;
		struct drm_panthor_group_create      group_create;
		struct drm_panthor_group_destroy     group_destroy;
		struct drm_panthor_group_submit      group_submit;
		struct drm_panthor_group_get_state   group_get_state;
		struct drm_panthor_tiler_heap_create heap_create;
		struct drm_panthor_tiler_heap_destroy heap_destroy;
		struct drm_panthor_bo_set_label      bo_set_label;
		struct drm_panthor_set_user_mmio_offset mmio_offset;
		struct drm_panthor_bo_sync           bo_sync;
		struct drm_panthor_bo_query_info     bo_query_info;
		struct drm_syncobj_create            sync_create;
		struct drm_syncobj_destroy           sync_destroy;
		struct drm_syncobj_array             sync_array;
		struct drm_syncobj_wait              sync_wait;
		struct drm_syncobj_timeline_wait     sync_tl_wait;
		struct drm_syncobj_timeline_array    sync_tl_array;
		struct drm_syncobj_transfer          sync_transfer;
		struct hakios_drm_surface            surface;
		struct hakios_surface_seq            surface_seq;
		struct hakios_wait                   wait_seq;
		struct hakios_show                   show;
	} r;

	if (st == NULL || in_buf == NULL || in_size == 0 || in_size > sizeof(r)) {
		return kIOReturnBadArgument;
	}
	if (st->closed) {
		return kIOReturnNotOpen;
	}
	if (st->ops.is_ready != NULL && !st->ops.is_ready(st->ops.ctx)) {
		return kIOReturnNotReady;
	}

	memset(&r, 0, sizeof(r));
	memcpy(&r, in_buf, in_size);

	PanthorIOReturn ret = kIOReturnUnsupported;
	switch (selector) {
	case kPanthorSelGemClose:
		if (in_size < sizeof(r.gem_close)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_gem_close(st, &r.gem_close);
		break;

	case kPanthorSelDevQuery:
		if (in_size < sizeof(r.dev_query)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_dev_query(st, &r.dev_query);
		break;

	case kPanthorSelVmCreate:
		if (in_size < sizeof(r.vm_create)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_vm_create(st, &r.vm_create);
		break;

	case kPanthorSelVmDestroy:
		if (in_size < sizeof(r.vm_destroy)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_vm_destroy(st, &r.vm_destroy);
		break;

	case kPanthorSelVmBind:
		if (in_size < sizeof(r.vm_bind)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_vm_bind(st, &r.vm_bind);
		break;

	case kPanthorSelVmGetState:
		if (in_size < sizeof(r.vm_get_state)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_vm_get_state(st, &r.vm_get_state);
		break;

	case kPanthorSelBoCreate:
		if (in_size < sizeof(r.bo_create)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_bo_create(st, &r.bo_create);
		break;

	case kPanthorSelBoMmapOffset:
		if (in_size < sizeof(r.bo_mmap_offset)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_bo_mmap_offset(st, &r.bo_mmap_offset);
		break;

	case kPanthorSelGroupCreate:
		if (in_size < sizeof(r.group_create)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_group_create(st, &r.group_create);
		break;

	case kPanthorSelGroupDestroy:
		if (in_size < sizeof(r.group_destroy)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_group_destroy(st, &r.group_destroy);
		break;

	case kPanthorSelGroupSubmit:
		if (in_size < sizeof(r.group_submit)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_group_submit(st, &r.group_submit);
		break;

	case kPanthorSelGroupGetState:
		if (in_size < sizeof(r.group_get_state)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_group_get_state(st, &r.group_get_state);
		break;

	case kPanthorSelTilerHeapCreate:
		if (in_size < sizeof(r.heap_create)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_tiler_heap_create(st, &r.heap_create);
		break;

	case kPanthorSelTilerHeapDestroy:
		if (in_size < sizeof(r.heap_destroy)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_tiler_heap_destroy(st, &r.heap_destroy);
		break;

	case kPanthorSelBoSetLabel:
		if (in_size < sizeof(r.bo_set_label)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_bo_set_label(st, &r.bo_set_label);
		break;

	case kPanthorSelSetUserMmioOffset:
		if (in_size < sizeof(r.mmio_offset)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_set_user_mmio_offset(st, &r.mmio_offset);
		break;

	case kPanthorSelBoSync:
		if (in_size < sizeof(r.bo_sync)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_bo_sync(st, &r.bo_sync);
		break;

	case kPanthorSelBoQueryInfo:
		if (in_size < sizeof(r.bo_query_info)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_bo_query_info(st, &r.bo_query_info);
		break;

	/* Syncobj selectors: BOTH compact HakiOS 0x70..0x78 and Linux DRM 0xbf..0xcd */
	case kPanthorSelSyncobjCreate:
	case kPanthorSelDrmSyncobjCreate:
		if (in_size < sizeof(r.sync_create)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_create(st, &r.sync_create);
		break;

	case kPanthorSelSyncobjDestroy:
	case kPanthorSelDrmSyncobjDestroy:
		if (in_size < sizeof(r.sync_destroy)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_destroy(st, &r.sync_destroy);
		break;

	case kPanthorSelSyncobjWait:
	case kPanthorSelDrmSyncobjWait:
		if (in_size < offsetof(struct drm_syncobj_wait, deadline_nsec)) {
			return kIOReturnBadArgument;
		}
		if (r.sync_wait.pad != 0) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_wait_common(st, r.sync_wait.handles, 0,
		    r.sync_wait.count_handles, r.sync_wait.timeout_nsec,
		    r.sync_wait.flags, &r.sync_wait.first_signaled);
		break;

	case kPanthorSelSyncobjTimelineWait:
	case kPanthorSelDrmSyncobjTimelineWait:
		if (in_size < offsetof(struct drm_syncobj_timeline_wait, deadline_nsec)) {
			return kIOReturnBadArgument;
		}
		if (r.sync_tl_wait.pad != 0) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_wait_common(st, r.sync_tl_wait.handles,
		    r.sync_tl_wait.points, r.sync_tl_wait.count_handles,
		    r.sync_tl_wait.timeout_nsec, r.sync_tl_wait.flags,
		    &r.sync_tl_wait.first_signaled);
		break;

	case kPanthorSelSyncobjReset:
	case kPanthorSelDrmSyncobjReset:
		if (in_size < sizeof(r.sync_array)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_reset(st, &r.sync_array);
		break;

	case kPanthorSelSyncobjSignal:
	case kPanthorSelDrmSyncobjSignal:
		if (in_size < sizeof(r.sync_array)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_signal(st, &r.sync_array);
		break;

	case kPanthorSelSyncobjTimelineSig:
	case kPanthorSelDrmSyncobjTimelineSig:
		if (in_size < sizeof(r.sync_tl_array)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_timeline_signal(st, &r.sync_tl_array);
		break;

	case kPanthorSelSyncobjQuery:
	case kPanthorSelDrmSyncobjQuery:
		if (in_size < sizeof(r.sync_tl_array)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_query(st, &r.sync_tl_array);
		break;

	case kPanthorSelSyncobjTransfer:
	case kPanthorSelDrmSyncobjTransfer:
		if (in_size < sizeof(r.sync_transfer)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_syncobj_transfer(st, &r.sync_transfer);
		break;

	case kPanthorSelHakiosSurfaceSeq:
		if (in_size < sizeof(r.surface_seq)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_hakios_surface_seq(st, &r.surface_seq);
		break;

	case kPanthorSelHakiosWait:
		if (in_size < sizeof(r.wait_seq)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_hakios_wait(st, &r.wait_seq);
		break;

	case kPanthorSelHakiosSurface:
		if (in_size < sizeof(r.surface)) {
			return kIOReturnBadArgument;
		}
		ret = panthor_handle_hakios_surface(st, &r.surface);
		break;

#if defined(KERNEL) && !defined(BOARD_PANTHOR_HOST_TEST)
	case kPanthorSelHakiosShow: {
		if (in_size < sizeof(r.show) || r.show.pad != 0 ||
		    r.show.width == 0 || r.show.width > 4096U ||
		    r.show.height == 0 || r.show.height > 4096U ||
		    r.show.row_bytes < 4U * r.show.width) {
			return kIOReturnBadArgument;
		}
		uint64_t bytes = (uint64_t)r.show.row_bytes * (uint64_t)r.show.height;
		uint8_t *pixels = static_cast<uint8_t *>(panthor_malloc_bytes((size_t)bytes));
		if (pixels == NULL) {
			return kIOReturnNoMemory;
		}
		if (panthor_copyin(r.show.pixels, pixels, (size_t)bytes) != 0) {
			ret = kIOReturnVMError;
		} else {
			MiniIOMobileFramebufferShow(pixels, r.show.width, r.show.height, r.show.row_bytes);
			ret = kIOReturnSuccess;
		}
		panthor_free_bytes(pixels, (size_t)bytes);
		break;
	}
#endif

	default:
		panthor_log("HakiosPanthor: unsupported selector %#x (%zu bytes)\n", selector, in_size);
		return kIOReturnUnsupported;
	}

	if (out_buf != NULL && in_out_size != NULL && *in_out_size >= in_size) {
		memcpy(out_buf, &r, in_size);
		*in_out_size = in_size;
	}
	return ret;
}

/* =========================================================================
 * Real Darwin 27 (XNU 12377) IOKit Service & UserClient Classes
 * ========================================================================= */
#if defined(KERNEL) && !defined(BOARD_PANTHOR_HOST_TEST)

static HakiosPanthor *gPanthorService = NULL;
static IOLock *gPanthorGlobalLock = NULL;

static bool
panthor_snapshot_global_ops(struct mtk_panthor_backend_ops *out_ops)
{
	IOLock *lk = gPanthorGlobalLock;
	if (lk == NULL) {
		return false;
	}
	IOLockLock(lk);
	bool valid = gPanthorOpsValid;
	if (valid && out_ops != NULL) {
		*out_ops = gPanthorOps;
	}
	IOLockUnlock(lk);
	return valid;
}

OSDefineMetaClassAndStructors(HakiosPanthor, IOService);

bool
HakiosPanthor::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, HAKIOS_PANTHOR_USERCLIENT_CLASS);
	setName(HAKIOS_PANTHOR_SERVICE_NAME);
	registerService();
	return true;
}

void
HakiosPanthor::stop(IOService *provider)
{
	IOService::stop(provider);
}

extern "C" void
HakiosPanthorStart(const struct mtk_panthor_backend_ops *ops)
{
	if (ops == NULL) {
		IOLog("HakiosPanthor: cannot start with NULL backend ops\n");
		return;
	}
	if (gPanthorGlobalLock == NULL) {
		gPanthorGlobalLock = IOLockAlloc();
		if (gPanthorGlobalLock == NULL) {
			IOLog("HakiosPanthor: cannot allocate global lock\n");
			return;
		}
		panthor_dsb_sy();
	}
	panthor_sync_dispatch_ensure_lock();
	IOLockLock(gPanthorGlobalLock);
	if (gPanthorService != NULL) {
		gPanthorOps = *ops;
		gPanthorOpsValid = true;
		IOLockUnlock(gPanthorGlobalLock);
		return;
	}
	gPanthorOps = *ops;
	gPanthorOpsValid = true;
	IOLockUnlock(gPanthorGlobalLock);

	IOService *provider = IOService::getPlatform();
	HakiosPanthor *gpu = OSTypeAlloc(HakiosPanthor);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLockLock(gPanthorGlobalLock);
		gPanthorOpsValid = false;
		memset(&gPanthorOps, 0, sizeof(gPanthorOps));
		IOLockUnlock(gPanthorGlobalLock);
		IOLog("HakiosPanthor: cannot create service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		gpu->release();
		IOLockLock(gPanthorGlobalLock);
		gPanthorOpsValid = false;
		memset(&gPanthorOps, 0, sizeof(gPanthorOps));
		IOLockUnlock(gPanthorGlobalLock);
		IOLog("HakiosPanthor: service start failed\n");
		return;
	}
	gPanthorService = gpu;
	IOLog("HakiosPanthor: published Mali-G615 CSF IOKit service\n");
}

extern "C" void
HakiosPanthorStop(void)
{
	if (gPanthorGlobalLock != NULL) {
		IOLockLock(gPanthorGlobalLock);
		gPanthorOpsValid = false;
		memset(&gPanthorOps, 0, sizeof(gPanthorOps));
		IOLockUnlock(gPanthorGlobalLock);
	} else {
		gPanthorOpsValid = false;
	}
	if (gPanthorService != NULL) {
		gPanthorService->terminate();
		OSSafeReleaseNULL(gPanthorService);
	}
}

extern "C" bool
HakiosPanthorReady(void)
{
	struct mtk_panthor_backend_ops ops;
	if (!panthor_snapshot_global_ops(&ops)) {
		return false;
	}
	if (ops.is_ready != NULL) {
		return ops.is_ready(ops.ctx);
	}
	return true;
}

extern "C" bool
HakiosPanthorWaitSeq(uint64_t seq, uint64_t milliseconds)
{
	if (seq == 0ULL || seq == 0xFFFFFFFFULL) {
		return true;
	}
	struct mtk_panthor_backend_ops ops;
	if (!panthor_snapshot_global_ops(&ops)) {
		return true;
	}
	if (ops.wait_seq == NULL) {
		return true;
	}
	int64_t timeout_ns;
	if (milliseconds >= (uint64_t)(INT64_MAX / 1000000ULL)) {
		timeout_ns = INT64_MAX;
	} else {
		timeout_ns = (int64_t)(milliseconds * 1000000ULL);
	}
	return panthor_exec_wait_seq(&ops, seq, timeout_ns) == MTK_PANTHOR_OK;
}

static void
panthor_client_state_release_uc(struct panthor_client_state *st)
{
	if (st == NULL) {
		return;
	}
	if (__atomic_sub_fetch(&st->uc_refs, 1, __ATOMIC_ACQ_REL) == 0) {
		panthor_client_state_destroy(st);
	}
}

OSDefineMetaClassAndStructors(HakiosPanthorUserClient, IOUserClient);

struct panthor_client_state *
HakiosPanthorUserClient::retainState(void)
{
	if (fStateLock == NULL) {
		return NULL;
	}
	IOLockLock(fStateLock);
	struct panthor_client_state *st = fState;
	if (st != NULL) {
		__atomic_add_fetch(&st->uc_refs, 1, __ATOMIC_RELAXED);
	}
	IOLockUnlock(fStateLock);
	return st;
}

bool
HakiosPanthorUserClient::start(IOService *provider)
{
	struct mtk_panthor_backend_ops ops;
	if (!panthor_snapshot_global_ops(&ops) ||
	    (ops.is_ready != NULL && !ops.is_ready(ops.ctx)) ||
	    !IOUserClient::start(provider)) {
		IOLog("HakiosPanthor: user client rejected (not ready)\n");
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanFalse);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
	fStateLock = IOLockAlloc();
	if (fStateLock == NULL) {
		IOLog("HakiosPanthor: failed to allocate fStateLock\n");
		return false;
	}
	struct panthor_client_state *st = panthor_client_state_create(&ops);
	if (st == NULL) {
		IOLockFree(fStateLock);
		fStateLock = NULL;
		IOLog("HakiosPanthor: failed to allocate client state\n");
		return false;
	}
	st->owner_pid = (int32_t)proc_selfpid();
	proc_selfname(st->owner_name, (int)sizeof(st->owner_name));
	st->owner_name[sizeof(st->owner_name) - 1] = '\0';
	IOLockLock(fStateLock);
	fState = st;
	IOLockUnlock(fStateLock);
	return true;
}

IOReturn
HakiosPanthorUserClient::clientClose(void)
{
	struct panthor_client_state *st = retainState();
	if (st != NULL) {
		panthor_client_state_close(st);
		panthor_client_state_release_uc(st);
	}
	terminate();
	return kIOReturnSuccess;
}

void
HakiosPanthorUserClient::free(void)
{
	struct panthor_client_state *st = NULL;
	if (fStateLock != NULL) {
		IOLockLock(fStateLock);
		st = fState;
		fState = NULL;
		IOLockUnlock(fStateLock);
		panthor_client_state_release_uc(st);
		IOLockFree(fStateLock);
		fStateLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
HakiosPanthorUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	struct panthor_client_state *st = retainState();
	if (st == NULL) {
		return kIOReturnNotOpen;
	}
	IOReturn ret = panthor_client_map_memory(st, (uint32_t)type, options, memory);
	panthor_client_state_release_uc(st);
	return ret;
}

IOReturn
HakiosPanthorUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;

	if (args == NULL) {
		return kIOReturnBadArgument;
	}
	struct panthor_client_state *st = retainState();
	if (st == NULL) {
		return kIOReturnNotOpen;
	}
	size_t out_size = args->structureOutput != NULL ? (size_t)args->structureOutputSize : 0;
	IOReturn ret = panthor_client_dispatch(st, selector, args->structureInput,
	    (size_t)args->structureInputSize, args->structureOutput,
	    args->structureOutput != NULL ? &out_size : NULL);
	if (args->structureOutput != NULL && ret == kIOReturnSuccess) {
		args->structureOutputSize = (uint32_t)out_size;
	}
	panthor_client_state_release_uc(st);
	return ret;
}

#else /* BOARD_PANTHOR_HOST_TEST */

struct panthor_host_client {
	struct panthor_client_state *state;
};

static pthread_mutex_t gPanthorGlobalLock = PTHREAD_MUTEX_INITIALIZER;

static bool
panthor_snapshot_global_ops(struct mtk_panthor_backend_ops *out_ops)
{
	pthread_mutex_lock(&gPanthorGlobalLock);
	bool valid = gPanthorOpsValid;
	if (valid && out_ops != NULL) {
		*out_ops = gPanthorOps;
	}
	pthread_mutex_unlock(&gPanthorGlobalLock);
	return valid;
}

extern "C" void
HakiosPanthorStart(const struct mtk_panthor_backend_ops *ops)
{
	if (ops != NULL) {
		pthread_mutex_lock(&gPanthorGlobalLock);
		gPanthorOps = *ops;
		gPanthorOpsValid = true;
		pthread_mutex_unlock(&gPanthorGlobalLock);
	}
}

extern "C" void
HakiosPanthorStop(void)
{
	pthread_mutex_lock(&gPanthorGlobalLock);
	gPanthorOpsValid = false;
	memset(&gPanthorOps, 0, sizeof(gPanthorOps));
	pthread_mutex_unlock(&gPanthorGlobalLock);
}

extern "C" bool
HakiosPanthorReady(void)
{
	struct mtk_panthor_backend_ops ops;
	if (!panthor_snapshot_global_ops(&ops)) {
		return false;
	}
	if (ops.is_ready != NULL) {
		return ops.is_ready(ops.ctx);
	}
	return true;
}

extern "C" bool
HakiosPanthorWaitSeq(uint64_t seq, uint64_t milliseconds)
{
	if (seq == 0ULL || seq == 0xFFFFFFFFULL) {
		return true;
	}
	struct mtk_panthor_backend_ops ops;
	if (!panthor_snapshot_global_ops(&ops)) {
		return true;
	}
	if (ops.wait_seq == NULL) {
		return true;
	}
	int64_t timeout_ns;
	if (milliseconds >= (uint64_t)(INT64_MAX / 1000000ULL)) {
		timeout_ns = INT64_MAX;
	} else {
		timeout_ns = (int64_t)(milliseconds * 1000000ULL);
	}
	return panthor_exec_wait_seq(&ops, seq, timeout_ns) == MTK_PANTHOR_OK;
}

extern "C" const char *
panthor_host_service_name(void)
{
	return HAKIOS_PANTHOR_SERVICE_NAME;
}

extern "C" const char *
panthor_host_userclient_class(void)
{
	return HAKIOS_PANTHOR_USERCLIENT_CLASS;
}

extern "C" void
panthor_host_reset_globals(void)
{
	pthread_mutex_lock(&gHostSurfMtx);
	memset(gHostSurfaces, 0, sizeof(gHostSurfaces));
	memset(gHostSurfaceUsed, 0, sizeof(gHostSurfaceUsed));
	gHostLiveSurfaceHolds = 0;
	pthread_mutex_unlock(&gHostSurfMtx);
	gHostLiveMemDescs = 0;
	gHostNextSynthPa = 0x180000000ULL;
	gHostFaultCopyin = false;
	gHostFaultCopyout = false;
	gHostFailAllocMem = false;
	gHostDcacheFlushCalls = 0;
	gHostDcacheFlushBytes = 0;
	gPanthorWaitCalls = 0ULL;
	gPanthorWaitTotalNs = 0ULL;
	panthor_sync_dispatch_lock();
	gPanthorClients = NULL;
	panthor_sync_dispatch_unlock();
	HakiosPanthorStop();
}

extern "C" int
panthor_host_surface_register(const struct panthor_host_surface_desc *desc)
{
	if (desc == NULL || desc->sid == 0) {
		return kIOReturnBadArgument;
	}
	pthread_mutex_lock(&gHostSurfMtx);
	for (uint32_t i = 0; i < 64; i++) {
		if (!gHostSurfaceUsed[i]) {
			gHostSurfaces[i] = *desc;
			gHostSurfaces[i].active_holds = 0;
			gHostSurfaceUsed[i] = true;
			pthread_mutex_unlock(&gHostSurfMtx);
			return kIOReturnSuccess;
		}
	}
	pthread_mutex_unlock(&gHostSurfMtx);
	return kIOReturnNoMemory;
}

extern "C" void
panthor_host_surface_unregister(uint32_t sid)
{
	pthread_mutex_lock(&gHostSurfMtx);
	for (uint32_t i = 0; i < 64; i++) {
		if (gHostSurfaceUsed[i] && gHostSurfaces[i].sid == sid) {
			gHostSurfaceUsed[i] = false;
			memset(&gHostSurfaces[i], 0, sizeof(gHostSurfaces[i]));
			break;
		}
	}
	pthread_mutex_unlock(&gHostSurfMtx);
}

extern "C" bool
panthor_host_surface_query(uint32_t sid, struct panthor_host_surface_desc *out)
{
	bool found = false;
	pthread_mutex_lock(&gHostSurfMtx);
	for (uint32_t i = 0; i < 64; i++) {
		if (gHostSurfaceUsed[i] && gHostSurfaces[i].sid == sid) {
			if (out != NULL) {
				*out = gHostSurfaces[i];
			}
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&gHostSurfMtx);
	return found;
}

extern "C" bool
panthor_host_surface_set_gens(uint32_t sid, uint32_t seed, uint32_t cpu_write_gen)
{
	bool found = false;
	pthread_mutex_lock(&gHostSurfMtx);
	for (uint32_t i = 0; i < 64; i++) {
		if (gHostSurfaceUsed[i] && gHostSurfaces[i].sid == sid) {
			__atomic_store_n(&gHostSurfaces[i].seed, seed, __ATOMIC_RELEASE);
			__atomic_store_n(&gHostSurfaces[i].cpu_write_gen, cpu_write_gen, __ATOMIC_RELEASE);
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&gHostSurfMtx);
	return found;
}

extern "C" void
panthor_host_dcache_flush_stats(uint64_t *out_calls, uint64_t *out_bytes)
{
	if (out_calls != NULL) {
		*out_calls = __atomic_load_n(&gHostDcacheFlushCalls, __ATOMIC_RELAXED);
	}
	if (out_bytes != NULL) {
		*out_bytes = __atomic_load_n(&gHostDcacheFlushBytes, __ATOMIC_RELAXED);
	}
}

extern "C" void
panthor_host_dcache_flush_reset(void)
{
	__atomic_store_n(&gHostDcacheFlushCalls, 0ULL, __ATOMIC_RELAXED);
	__atomic_store_n(&gHostDcacheFlushBytes, 0ULL, __ATOMIC_RELAXED);
}

extern "C" void
panthor_host_set_fault_copyin(bool fail)
{
	gHostFaultCopyin = fail;
}

extern "C" void
panthor_host_set_fault_copyout(bool fail)
{
	gHostFaultCopyout = fail;
}

extern "C" void
panthor_host_set_fail_alloc_mem(bool fail)
{
	gHostFailAllocMem = fail;
}

extern "C" struct panthor_host_client *
panthor_host_client_create(const struct mtk_panthor_backend_ops *ops)
{
	struct panthor_host_client *c = static_cast<struct panthor_host_client *>(calloc(1, sizeof(*c)));
	if (c == NULL) {
		return NULL;
	}
	c->state = panthor_client_state_create(ops);
	if (c->state == NULL) {
		free(c);
		return NULL;
	}
	return c;
}

extern "C" int
panthor_host_client_call(struct panthor_host_client *client, uint32_t selector,
    void *in_out_buf, size_t size)
{
	if (client == NULL || client->state == NULL) {
		return kIOReturnBadArgument;
	}
	size_t out_size = size;
	return panthor_client_dispatch(client->state, selector, in_out_buf, size,
	    in_out_buf, &out_size);
}

extern "C" int
panthor_host_client_call_split(struct panthor_host_client *client, uint32_t selector,
    const void *in_buf, size_t in_size, void *out_buf, size_t *in_out_size)
{
	if (client == NULL || client->state == NULL) {
		return kIOReturnBadArgument;
	}
	return panthor_client_dispatch(client->state, selector, in_buf, in_size,
	    out_buf, in_out_size);
}

extern "C" int
panthor_host_client_map_memory(struct panthor_host_client *client, uint32_t type,
    uint32_t *out_options, struct panthor_host_mem_desc **out_mem)
{
	if (client == NULL || client->state == NULL) {
		return kIOReturnBadArgument;
	}
	return panthor_client_map_memory(client->state, type, out_options, out_mem);
}

extern "C" void
panthor_host_mem_release(struct panthor_host_mem_desc *mem)
{
	panthor_mem_release(mem);
}

extern "C" int
panthor_host_client_close(struct panthor_host_client *client)
{
	if (client == NULL || client->state == NULL) {
		return kIOReturnBadArgument;
	}
	panthor_client_state_close(client->state);
	return kIOReturnSuccess;
}

extern "C" void
panthor_host_client_destroy(struct panthor_host_client *client)
{
	if (client == NULL) {
		return;
	}
	panthor_client_state_destroy(client->state);
	free(client);
}

extern "C" void
panthor_host_client_stats(const struct panthor_host_client *client,
    struct panthor_host_client_stats *out)
{
	if (client == NULL || client->state == NULL || out == NULL) {
		return;
	}
	struct panthor_client_state *st = client->state;
	panthor_lock_acquire(&st->lock);
	out->live_bos = st->live_bos;
	out->live_vms = st->live_vms;
	out->live_groups = st->live_groups;
	out->live_heaps = st->live_heaps;
	out->flush_id_cached = (st->flush_id_mem != NULL);
	panthor_lock_release(&st->lock);

	panthor_lock_acquire(&st->sync_lock);
	out->live_syncobjs = st->live_syncobjs;
	out->closed = st->closed;
	panthor_lock_release(&st->sync_lock);

	out->live_mem_descs = __atomic_load_n(&gHostLiveMemDescs, __ATOMIC_RELAXED);
	out->live_surface_holds = __atomic_load_n(&gHostLiveSurfaceHolds, __ATOMIC_RELAXED);
}

#endif /* KERNEL / BOARD_PANTHOR_HOST_TEST */
