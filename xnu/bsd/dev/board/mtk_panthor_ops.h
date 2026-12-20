/* SPDX-License-Identifier: MIT */
/*
 * HakiOS-degas Panthor Backend Operations Contract
 *
 * Clean C vtable bridging BoardPanthor.cpp (IOKit IOService / IOUserClient)
 * to the hardware mtk_mali_csf driver (GPUEB + 48-bit LPAE MMU + CSF MCU + CSG/CS).
 */
#ifndef _HAKIOS_MTK_PANTHOR_OPS_H_
#define _HAKIOS_MTK_PANTHOR_OPS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mtk_panthor_uapi.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* Verified Xiaomi 14T (degas / MT6897) Mali-G615 MC6 hardware defaults */
#define MTK_PANTHOR_DEGAS_GPU_ID              0xB8A31030U /* Valhall Arch 11.8.10 r1p3 */
#define MTK_PANTHOR_DEGAS_SHADER_PRESENT      0x00130013ULL /* 6 fused shader cores (MC6) */
#define MTK_PANTHOR_DEGAS_TILER_PRESENT       0x00000001ULL
#define MTK_PANTHOR_DEGAS_L2_PRESENT          0x00000001ULL
#define MTK_PANTHOR_DEGAS_AS_PRESENT          0x000000FFU
#define MTK_PANTHOR_DEGAS_FLUSH_ID_PA         0x13010000ULL /* CSF_GPU_LATEST_FLUSH_ID RO page */
#define MTK_PANTHOR_FLUSH_ID_PAGE_SIZE        4096U

#define MTK_PANTHOR_GPU_PAGE_SIZE             4096U
#define MTK_PANTHOR_DEFAULT_VA_BITS           48U
#define MTK_PANTHOR_DEFAULT_USER_VA_RANGE     (1ULL << 47) /* 128 TiB user / 128 TiB kernel */

/* struct mtk_panthor_backend_ops.flags bits */
#define MTK_PANTHOR_OPS_FLAG_ASYNC_SUBMIT     (1U << 0)
#define MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH   (1U << 1)

/* Backend return status codes (mapped to IOReturn by BoardPanthor.cpp) */
enum mtk_panthor_status {
	MTK_PANTHOR_OK             = 0,
	MTK_PANTHOR_ERR_INVAL      = -22,  /* EINVAL -> kIOReturnBadArgument */
	MTK_PANTHOR_ERR_NOMEM      = -12,  /* ENOMEM -> kIOReturnNoMemory */
	MTK_PANTHOR_ERR_NOENT      = -2,   /* ENOENT -> kIOReturnNotFound */
	MTK_PANTHOR_ERR_BUSY       = -16,  /* EBUSY  -> kIOReturnBusy */
	MTK_PANTHOR_ERR_TIMEDOUT   = -110, /* ETIMEDOUT -> kIOReturnTimeout */
	MTK_PANTHOR_ERR_NOSYS      = -38,  /* ENOSYS -> kIOReturnUnsupported */
	MTK_PANTHOR_ERR_PERM       = -1,   /* EPERM  -> kIOReturnNotPermitted */
	MTK_PANTHOR_ERR_FAULT      = -14,  /* EFAULT -> kIOReturnVMError */
	MTK_PANTHOR_ERR_IO         = -5,   /* EIO    -> kIOReturnError */
};

/*
 * Backing physical page table owned jointly by BoardPanthor and the backend.
 *
 * BoardPanthor populates `size`, `page_count`, `phys_pages`, and `kva` from
 * its wired IOBufferMemoryDescriptor / MiniIOSurface descriptor before calling
 * `bo_alloc_pages` or `bo_import_iosurface_pages`; the backend may attach
 * per-BO metadata in `backend_handle` and release it in `bo_free_pages`.
 */
struct mtk_panthor_bo_backing {
	void     *backend_handle;
	uint64_t  size;
	uint32_t  page_count;
	uint32_t  flags;        /* drm_panthor_bo_flags */
	uint32_t  extra_flags;  /* drm_panthor_bo_extra_flags */
	uint32_t  surface_id;   /* 0 unless imported from MiniIOSurface */
	uint64_t *phys_pages;   /* array of `page_count` 4 KiB physical addresses */
	void     *kva;          /* optional kernel virtual mapping for cache sync */
	bool      read_only;
};

#define MTK_PANTHOR_VM_BIND_OP_FLUSH_RANGE  0x100U
#define MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH  (1U << 0)
#define MTK_PANTHOR_VM_BIND_BATCH_FLUSH_MEM (1U << 1)

#define MTK_PANTHOR_VM_BIND_OP_FLUSH_RANGE  0x100U
#define MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH  (1U << 0)
#define MTK_PANTHOR_VM_BIND_BATCH_FLUSH_MEM (1U << 1)

struct mtk_panthor_vm_bind_req {
	uint32_t                             op_type;     /* DRM_PANTHOR_VM_BIND_OP_TYPE_* or FLUSH_RANGE */
	uint32_t                             map_flags;   /* DRM_PANTHOR_VM_BIND_OP_MAP_* */
	uint64_t                             va;
	uint64_t                             size;
	uint64_t                             bo_offset;
	const struct mtk_panthor_bo_backing *bo;          /* NULL for UNMAP / SPARSE / SYNC_ONLY / FLUSH_RANGE */
	uint32_t                             batch_flags; /* MTK_PANTHOR_VM_BIND_BATCH_* */
};

struct mtk_panthor_group_create_req {
	void                                 *vm_backend;
	const struct drm_panthor_queue_create *queues;
	uint32_t                              queue_count;
	uint8_t                               max_compute_cores;
	uint8_t                               max_fragment_cores;
	uint8_t                               max_tiler_cores;
	uint8_t                               priority;
	uint64_t                              compute_core_mask;
	uint64_t                              fragment_core_mask;
	uint64_t                              tiler_core_mask;
	int32_t                               owner_pid;
	char                                  owner_name[32];
};

typedef void (*mtk_panthor_pre_doorbell_fn)(void *cb_ctx, uint64_t last_seq,
    const uint64_t *per_submit_seqs, uint32_t submit_count, bool rang_hw);

struct mtk_panthor_group_submit_req {
	void                                  *group_backend;
	const struct drm_panthor_queue_submit *submits;
	uint32_t                               submit_count;
	uint64_t                              *out_seq;          /* optional monotonic hardware fence seq */
	mtk_panthor_pre_doorbell_fn            pre_doorbell_cb;  /* optional pre-HW-visibility hook */
	void                                  *pre_doorbell_ctx;
	uint64_t                              *out_blocking_seq; /* optional oldest pending seq on BUSY */
};

struct mtk_panthor_tiler_heap_req {
	void     *vm_backend;
	uint32_t  initial_chunk_count;
	uint32_t  chunk_size;
	uint32_t  max_chunks;
	uint32_t  target_in_flight;
	uint64_t *out_ctx_gpu_va;
	uint64_t *out_first_chunk_gpu_va;
};

/*
 * Hardware driver vtable passed to HakiosPanthorStart().
 */
struct mtk_panthor_backend_ops {
	void     *ctx;

	/* Physical address & size of read-only CSF_GPU_LATEST_FLUSH_ID MMIO page (0x13010000, 4096 B) */
	uint64_t  flush_id_phys_addr;
	uint32_t  flush_id_size;
	uint32_t  flags;        /* MTK_PANTHOR_OPS_FLAG_* */

	/* Optional readiness gate (default ready if NULL) */
	bool (*is_ready)(void *ctx);

	/*
	 * Device query: populates gpu_info (0xB8A31030, shader_present=0x00130013),
	 * csif_info, timestamp_info, group_priorities_info, or mmu_info.
	 * If out_buf == NULL, sets *in_out_size to full struct size and returns 0.
	 */
	int  (*dev_query)(void *ctx, uint32_t query_type, void *out_buf, uint32_t *in_out_size);

	/* Per-client 48-bit LPAE GPU VM management */
	int  (*vm_create)(void *ctx, uint64_t *in_out_user_va_range, void **out_vm);
	void (*vm_destroy)(void *ctx, void *vm);
	int  (*vm_bind)(void *ctx, void *vm, const struct mtk_panthor_vm_bind_req *req);
	int  (*vm_get_state)(void *ctx, void *vm, uint32_t *out_state);

	/* BO backing page lifecycle & IOSurface import */
	int  (*bo_alloc_pages)(void *ctx, uint64_t size, uint32_t create_flags,
	                       struct mtk_panthor_bo_backing *backing);
	void (*bo_free_pages)(void *ctx, struct mtk_panthor_bo_backing *backing);
	int  (*bo_import_iosurface_pages)(void *ctx, uint32_t surface_id, uint64_t size,
	                                  const uint64_t *phys_pages, uint32_t page_count,
	                                  bool read_only, struct mtk_panthor_bo_backing *backing);
	int  (*bo_sync)(void *ctx, struct mtk_panthor_bo_backing *backing,
	                uint32_t sync_type, uint64_t offset, uint64_t size);

	/* CSF scheduling group lifecycle & submission */
	int  (*group_create)(void *ctx, const struct mtk_panthor_group_create_req *req, void **out_group);
	void (*group_destroy)(void *ctx, void *group);
	int  (*group_submit)(void *ctx, const struct mtk_panthor_group_submit_req *req);
	int  (*group_get_state)(void *ctx, void *group, uint32_t *out_state, uint32_t *out_fatal_queues);

	/* CSF tiler heap management */
	int  (*tiler_heap_create)(void *ctx, const struct mtk_panthor_tiler_heap_req *req, void **out_heap);
	void (*tiler_heap_destroy)(void *ctx, void *heap);

	/* Optional sequence fence wait & monotonic clock (for kHakiosWait / syncobj waits) */
	int      (*wait_seq)(void *ctx, uint64_t seq, int64_t timeout_ns);
	uint64_t (*now_monotonic_ns)(void *ctx);
};

#if defined(__cplusplus)
}
#endif

#endif /* _HAKIOS_MTK_PANTHOR_OPS_H_ */
