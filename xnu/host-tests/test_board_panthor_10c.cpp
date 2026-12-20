/* SPDX-License-Identifier: MIT */
/*
 * HakiOS-degas Stage 4 Host ASan + UBSan Unit Test Suite for BoardPanthor.cpp
 *
 * Proves:
 *   1. 100% ABI lock against Mesa's xf86drm.h, drm-uapi/drm.h, drm-uapi/panthor_drm.h,
 *      and hakios_drm.c (every struct size, field offset, selector, and magic handle).
 *   2. DEV_QUERY (all 5 query types, size probe, partial copy, copyout fault).
 *   3. BO create/mmap_offset/map/label/sync/query_info/close/invalid-handle/OOM.
 *   4. FLUSH_ID (0xfffffffeU) strict RO 4 KiB physical mapping guard (0x13010000).
 *   5. IOSurface describe (0xffffffffU), import, dedup, RO guard, and surface_seq (0x7c).
 *   6. VM create/get_state/bind/overlap/sparse/partial-unmap/deferred-BO-free/destroy.
 *   7. Binary & timeline syncobj (both 0x70..0x78 and Linux 0xbf..0xcd): real blocking
 *      multithreaded wait/wakeup, WAIT_ALL vs WAIT_ANY first_signaled, timeout, reset,
 *      query, transfer, and clientClose() waiter wakeup.
 *   8. Scheduling groups (create/submit/get_state/destroy) & tiler heaps (create/destroy),
 *      including VM refcounting across VM_DESTROY.
 *   9. Full clientClose() teardown with zero BO/VM/Group/Heap/Syncobj/MemDesc/Surface leaks.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "BoardPanthor.h"

/* =========================================================================
 * Cross-TU Mesa ABI Bridge Declarations (test_abi_mesa_bridge.c)
 * ========================================================================= */
extern "C" {
struct abi_layout_entry {
	const char *name;
	size_t      size;
	size_t      off0;
	size_t      off1;
	size_t      off2;
	size_t      off3;
};

struct abi_selector_entry {
	const char *name;
	uint32_t    selector;
};

const struct abi_layout_entry *mesa_panthor_abi_layouts(size_t *out_count);
const struct abi_selector_entry *mesa_panthor_abi_selectors(size_t *out_count);
}

/* =========================================================================
 * Lightweight Assertion Accounting
 * ========================================================================= */
static int gTestsPassed = 0;
static int gTestsFailed = 0;

#define CHECK(cond) do { \
	if (cond) { \
		gTestsPassed++; \
	} else { \
		gTestsFailed++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __func__, __LINE__, #cond); \
	} \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
	uint64_t _a = (uint64_t)(a); \
	uint64_t _b = (uint64_t)(b); \
	if (_a == _b) { \
		gTestsPassed++; \
	} else { \
		gTestsFailed++; \
		fprintf(stderr, "FAIL [%s:%d]: %s (0x%llx) != %s (0x%llx)\n", \
		    __func__, __LINE__, #a, (unsigned long long)_a, #b, (unsigned long long)_b); \
	} \
} while (0)

#define CHECK_EQ_I32(a, b) do { \
	int32_t _a = (int32_t)(a); \
	int32_t _b = (int32_t)(b); \
	if (_a == _b) { \
		gTestsPassed++; \
	} else { \
		gTestsFailed++; \
		fprintf(stderr, "FAIL [%s:%d]: %s (%d / 0x%x) != %s (%d / 0x%x)\n", \
		    __func__, __LINE__, #a, _a, (unsigned)_a, #b, _b, (unsigned)_b); \
	} \
} while (0)

static uint64_t
host_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* =========================================================================
 * Mock Hardware Backend (mtk_mali_csf stand-in with full resource tracking)
 * ========================================================================= */
struct mock_vm_obj {
	uint32_t magic;
	uint32_t state;
	uint32_t map_count;
	uint32_t unmap_count;
	uint32_t last_map_flags;
	uint64_t last_map_va;
	uint64_t last_map_size;
};

struct mock_group_obj {
	uint32_t magic;
	struct mock_vm_obj *vm;
	uint32_t queue_count;
	uint32_t state;
	uint32_t fatal_queues;
	uint32_t submit_count;
	uint64_t last_stream_addr;
	uint32_t last_stream_size;
};

struct mock_heap_obj {
	uint32_t magic;
	struct mock_vm_obj *vm;
	uint32_t chunk_size;
	uint32_t initial_chunks;
	uint32_t max_chunks;
};

struct mock_bo_tag {
	uint32_t magic;
	uint64_t size;
	uint32_t page_count;
	uint32_t surface_id;
	bool     read_only;
};

struct mock_backend_ctx {
	bool     ready;
	bool     fail_bo_alloc;
	bool     fail_vm_create;
	bool     fail_vm_bind;
	bool     fail_group_create;
	bool     fail_group_submit;
	bool     fail_heap_create;
	bool     wait_seq_timeout;

	uint32_t live_vms;
	uint32_t live_bos;
	uint32_t live_groups;
	uint32_t live_heaps;

	uint32_t bo_alloc_calls;
	uint32_t bo_import_calls;
	uint32_t bo_free_calls;
	uint32_t bo_sync_calls;
	uint32_t vm_bind_map_calls;
	uint32_t vm_bind_unmap_calls;
	uint32_t group_submit_calls;
	uint32_t wait_seq_calls;
	uint64_t last_waited_seq;
	uint64_t seq_counter;

	struct mock_vm_obj    *last_vm;
	struct mock_group_obj *last_group;

	/* Run 10C async VM_BIND + batch flush tracking */
	uint32_t vm_bind_flush_calls;
	uint32_t vm_bind_no_flush_map_calls;
	uint32_t vm_bind_no_flush_unmap_calls;
	uint64_t last_flush_va;
	uint64_t last_flush_size;
	bool     use_seq_gate;
	uint64_t completed_seq;
	bool     auto_complete_on_blocking_wait;
	uint32_t nonblocking_wait_calls;
	uint32_t blocking_wait_calls;
};

static bool
mock_is_ready(void *vctx)
{
	return static_cast<struct mock_backend_ctx *>(vctx)->ready;
}

static int
mock_dev_query(void *vctx, uint32_t query_type, void *out_buf, uint32_t *in_out_size)
{
	(void)vctx;
	switch (query_type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO: {
		*in_out_size = (uint32_t)sizeof(struct drm_panthor_gpu_info);
		if (out_buf != NULL) {
			struct drm_panthor_gpu_info *gi =
			    static_cast<struct drm_panthor_gpu_info *>(out_buf);
			memset(gi, 0, sizeof(*gi));
			gi->gpu_id = MTK_PANTHOR_DEGAS_GPU_ID;         /* 0xB8A31030 */
			gi->gpu_rev = 0;
			gi->csf_id = (3U << 26) | (2U << 20) | (2U << 10) | (5U << 4);
			gi->l2_features = 0x07130206U;
			gi->tiler_features = 0x00000809U;
			gi->mem_features = 0x00000001U;
			gi->mmu_features = (40U << 8) | 48U;           /* PA=40, VA=48 */
			gi->thread_features = 0x0a040000U;
			gi->max_threads = 256U;
			gi->thread_max_workgroup_size = 256U;
			gi->thread_max_barrier_size = 256U;
			gi->coherency_features = 0x00000001U;
			gi->as_present = MTK_PANTHOR_DEGAS_AS_PRESENT; /* 0xFF */
			gi->selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
			gi->shader_present = MTK_PANTHOR_DEGAS_SHADER_PRESENT; /* 0x00130013 */
			gi->l2_present = MTK_PANTHOR_DEGAS_L2_PRESENT;
			gi->tiler_present = MTK_PANTHOR_DEGAS_TILER_PRESENT;
		}
		return MTK_PANTHOR_OK;
	}
	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO: {
		*in_out_size = (uint32_t)sizeof(struct drm_panthor_csif_info);
		if (out_buf != NULL) {
			struct drm_panthor_csif_info *ci =
			    static_cast<struct drm_panthor_csif_info *>(out_buf);
			memset(ci, 0, sizeof(*ci));
			ci->csg_slot_count = 8U;
			ci->cs_slot_count = 8U;
			ci->cs_reg_count = 96U;
			ci->scoreboard_slot_count = 8U;
			ci->unpreserved_cs_reg_count = 4U;
		}
		return MTK_PANTHOR_OK;
	}
	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO: {
		*in_out_size = (uint32_t)sizeof(struct drm_panthor_timestamp_info);
		if (out_buf != NULL) {
			struct drm_panthor_timestamp_info *ti =
			    static_cast<struct drm_panthor_timestamp_info *>(out_buf);
			uint32_t flags = ti->flags;
			memset(ti, 0, sizeof(*ti));
			ti->flags = flags;
			ti->timestamp_frequency = 13000000ULL;
			ti->current_timestamp = 0x12345678ULL;
			ti->cycle_count = 0x87654321ULL;
		}
		return MTK_PANTHOR_OK;
	}
	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO: {
		*in_out_size = (uint32_t)sizeof(struct drm_panthor_group_priorities_info);
		if (out_buf != NULL) {
			struct drm_panthor_group_priorities_info *pi =
			    static_cast<struct drm_panthor_group_priorities_info *>(out_buf);
			memset(pi, 0, sizeof(*pi));
			pi->allowed_mask = 0x0fU;
		}
		return MTK_PANTHOR_OK;
	}
	case DRM_PANTHOR_DEV_QUERY_MMU_INFO: {
		*in_out_size = (uint32_t)sizeof(struct drm_panthor_mmu_info);
		if (out_buf != NULL) {
			struct drm_panthor_mmu_info *mi =
			    static_cast<struct drm_panthor_mmu_info *>(out_buf);
			memset(mi, 0, sizeof(*mi));
			mi->page_size_bitmap = MTK_PANTHOR_GPU_PAGE_SIZE;
		}
		return MTK_PANTHOR_OK;
	}
	default:
		return MTK_PANTHOR_ERR_INVAL;
	}
}

static int
mock_vm_create(void *vctx, uint64_t *in_out_va_range, void **out_vm)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	if (ctx->fail_vm_create) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	struct mock_vm_obj *vm = static_cast<struct mock_vm_obj *>(calloc(1, sizeof(*vm)));
	if (vm == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	vm->magic = 0x564d4f4bU;
	vm->state = DRM_PANTHOR_VM_STATE_USABLE;
	ctx->live_vms++;
	ctx->last_vm = vm;
	*out_vm = vm;
	(void)in_out_va_range;
	return MTK_PANTHOR_OK;
}

static void
mock_vm_destroy(void *vctx, void *vvm)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_vm_obj *vm = static_cast<struct mock_vm_obj *>(vvm);
	CHECK_EQ_U64(vm->magic, 0x564d4f4bU);
	vm->magic = 0;
	free(vm);
	ctx->live_vms--;
}

static int
mock_vm_bind(void *vctx, void *vvm, const struct mtk_panthor_vm_bind_req *req)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_vm_obj *vm = static_cast<struct mock_vm_obj *>(vvm);
	if (ctx->fail_vm_bind) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	CHECK_EQ_U64(vm->magic, 0x564d4f4bU);
	if (req->op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
		ctx->vm_bind_map_calls++;
		vm->map_count++;
		vm->last_map_flags = req->map_flags;
		vm->last_map_va = req->va;
		vm->last_map_size = req->size;
		if (req->batch_flags & MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH) {
			ctx->vm_bind_no_flush_map_calls++;
		}
	} else if (req->op_type == (uint32_t)DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
		ctx->vm_bind_unmap_calls++;
		vm->unmap_count++;
		if (req->batch_flags & MTK_PANTHOR_VM_BIND_BATCH_NO_FLUSH) {
			ctx->vm_bind_no_flush_unmap_calls++;
		}
	} else if (req->op_type == MTK_PANTHOR_VM_BIND_OP_FLUSH_RANGE) {
		ctx->vm_bind_flush_calls++;
		ctx->last_flush_va = req->va;
		ctx->last_flush_size = req->size;
	}
	return MTK_PANTHOR_OK;
}

static int
mock_vm_get_state(void *vctx, void *vvm, uint32_t *out_state)
{
	(void)vctx;
	struct mock_vm_obj *vm = static_cast<struct mock_vm_obj *>(vvm);
	CHECK_EQ_U64(vm->magic, 0x564d4f4bU);
	*out_state = vm->state;
	return MTK_PANTHOR_OK;
}

static int
mock_bo_alloc_pages(void *vctx, uint64_t size, uint32_t create_flags,
    struct mtk_panthor_bo_backing *backing)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	(void)create_flags;
	ctx->bo_alloc_calls++;
	if (ctx->fail_bo_alloc) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	struct mock_bo_tag *tag = static_cast<struct mock_bo_tag *>(calloc(1, sizeof(*tag)));
	if (tag == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	tag->magic = 0x424f4f4bU;
	tag->size = size;
	tag->page_count = backing->page_count;
	backing->backend_handle = tag;
	ctx->live_bos++;
	return MTK_PANTHOR_OK;
}

static int
mock_bo_import_iosurface(void *vctx, uint32_t surface_id, uint64_t size,
    const uint64_t *phys_pages, uint32_t page_count, bool read_only,
    struct mtk_panthor_bo_backing *backing)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	ctx->bo_import_calls++;
	if (ctx->fail_bo_alloc) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	CHECK(phys_pages != NULL && page_count > 0);
	struct mock_bo_tag *tag = static_cast<struct mock_bo_tag *>(calloc(1, sizeof(*tag)));
	if (tag == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	tag->magic = 0x424f4f4bU;
	tag->size = size;
	tag->page_count = page_count;
	tag->surface_id = surface_id;
	tag->read_only = read_only;
	backing->backend_handle = tag;
	ctx->live_bos++;
	return MTK_PANTHOR_OK;
}

static void
mock_bo_free_pages(void *vctx, struct mtk_panthor_bo_backing *backing)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_bo_tag *tag = static_cast<struct mock_bo_tag *>(backing->backend_handle);
	ctx->bo_free_calls++;
	if (tag != NULL) {
		CHECK_EQ_U64(tag->magic, 0x424f4f4bU);
		tag->magic = 0;
		free(tag);
		backing->backend_handle = NULL;
		ctx->live_bos--;
	}
}

static int
mock_bo_sync(void *vctx, struct mtk_panthor_bo_backing *backing,
    uint32_t sync_type, uint64_t offset, uint64_t size)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	(void)backing;
	(void)sync_type;
	(void)offset;
	(void)size;
	ctx->bo_sync_calls++;
	return MTK_PANTHOR_OK;
}

static int
mock_group_create(void *vctx, const struct mtk_panthor_group_create_req *req, void **out_group)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	if (ctx->fail_group_create) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	struct mock_group_obj *g = static_cast<struct mock_group_obj *>(calloc(1, sizeof(*g)));
	if (g == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	g->magic = 0x4752504bU;
	g->vm = static_cast<struct mock_vm_obj *>(req->vm_backend);
	g->queue_count = req->queue_count;
	ctx->live_groups++;
	ctx->last_group = g;
	*out_group = g;
	return MTK_PANTHOR_OK;
}

static void
mock_group_destroy(void *vctx, void *vgrp)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_group_obj *g = static_cast<struct mock_group_obj *>(vgrp);
	CHECK_EQ_U64(g->magic, 0x4752504bU);
	g->magic = 0;
	free(g);
	ctx->live_groups--;
}

static int
mock_group_submit(void *vctx, const struct mtk_panthor_group_submit_req *req)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_group_obj *g = static_cast<struct mock_group_obj *>(req->group_backend);
	if (ctx->fail_group_submit) {
		return MTK_PANTHOR_ERR_IO;
	}
	CHECK_EQ_U64(g->magic, 0x4752504bU);
	g->submit_count += req->submit_count;
	if (req->submit_count > 0) {
		g->last_stream_addr = req->submits[req->submit_count - 1U].stream_addr;
		g->last_stream_size = req->submits[req->submit_count - 1U].stream_size;
	}
	ctx->group_submit_calls++;
	ctx->seq_counter += 10ULL;
	if (req->out_seq != NULL) {
		*req->out_seq = ctx->seq_counter;
	}
	return MTK_PANTHOR_OK;
}

static int
mock_group_get_state(void *vctx, void *vgrp, uint32_t *out_state, uint32_t *out_fatal_queues)
{
	(void)vctx;
	struct mock_group_obj *g = static_cast<struct mock_group_obj *>(vgrp);
	CHECK_EQ_U64(g->magic, 0x4752504bU);
	*out_state = g->state;
	*out_fatal_queues = g->fatal_queues;
	return MTK_PANTHOR_OK;
}

static int
mock_heap_create(void *vctx, const struct mtk_panthor_tiler_heap_req *req, void **out_heap)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	if (ctx->fail_heap_create) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	struct mock_heap_obj *h = static_cast<struct mock_heap_obj *>(calloc(1, sizeof(*h)));
	if (h == NULL) {
		return MTK_PANTHOR_ERR_NOMEM;
	}
	h->magic = 0x48454150U;
	h->vm = static_cast<struct mock_vm_obj *>(req->vm_backend);
	h->chunk_size = req->chunk_size;
	h->initial_chunks = req->initial_chunk_count;
	h->max_chunks = req->max_chunks;
	*req->out_ctx_gpu_va = 0x800000010000ULL;
	*req->out_first_chunk_gpu_va = 0x800000100000ULL;
	ctx->live_heaps++;
	*out_heap = h;
	return MTK_PANTHOR_OK;
}

static void
mock_heap_destroy(void *vctx, void *vheap)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	struct mock_heap_obj *h = static_cast<struct mock_heap_obj *>(vheap);
	CHECK_EQ_U64(h->magic, 0x48454150U);
	h->magic = 0;
	free(h);
	ctx->live_heaps--;
}

static int
mock_wait_seq(void *vctx, uint64_t seq, int64_t timeout_ns)
{
	struct mock_backend_ctx *ctx = static_cast<struct mock_backend_ctx *>(vctx);
	ctx->wait_seq_calls++;
	ctx->last_waited_seq = seq;
	if (timeout_ns == 0) {
		ctx->nonblocking_wait_calls++;
	} else {
		ctx->blocking_wait_calls++;
	}
	if (ctx->use_seq_gate) {
		if (ctx->completed_seq >= seq) {
			return MTK_PANTHOR_OK;
		}
		if (timeout_ns > 0 && ctx->auto_complete_on_blocking_wait) {
			ctx->completed_seq = seq;
			return MTK_PANTHOR_OK;
		}
		return MTK_PANTHOR_ERR_TIMEDOUT;
	}
	return ctx->wait_seq_timeout ? MTK_PANTHOR_ERR_TIMEDOUT : MTK_PANTHOR_OK;
}

static struct mtk_panthor_backend_ops
make_mock_ops(struct mock_backend_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->ready = true;
	struct mtk_panthor_backend_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.ctx = ctx;
	ops.flush_id_phys_addr = MTK_PANTHOR_DEGAS_FLUSH_ID_PA;
	ops.flush_id_size = MTK_PANTHOR_FLUSH_ID_PAGE_SIZE;
	ops.is_ready = mock_is_ready;
	ops.dev_query = mock_dev_query;
	ops.vm_create = mock_vm_create;
	ops.vm_destroy = mock_vm_destroy;
	ops.vm_bind = mock_vm_bind;
	ops.vm_get_state = mock_vm_get_state;
	ops.bo_alloc_pages = mock_bo_alloc_pages;
	ops.bo_free_pages = mock_bo_free_pages;
	ops.bo_import_iosurface_pages = mock_bo_import_iosurface;
	ops.bo_sync = mock_bo_sync;
	ops.group_create = mock_group_create;
	ops.group_destroy = mock_group_destroy;
	ops.group_submit = mock_group_submit;
	ops.group_get_state = mock_group_get_state;
	ops.tiler_heap_create = mock_heap_create;
	ops.tiler_heap_destroy = mock_heap_destroy;
	ops.wait_seq = mock_wait_seq;
	return ops;
}

/* =========================================================================
 * Test 1: 100% Compile-Time & Cross-TU ABI Lock Against Mesa hakios-drm
 * ========================================================================= */
static void
test_abi_lock_against_mesa(void)
{
	static const struct abi_layout_entry k_kern_layouts[] = {
		{ "drm_gem_close", sizeof(struct drm_gem_close),
		  offsetof(struct drm_gem_close, handle),
		  offsetof(struct drm_gem_close, pad), 0, 0 },
		{ "drm_panthor_obj_array", sizeof(struct drm_panthor_obj_array),
		  offsetof(struct drm_panthor_obj_array, stride),
		  offsetof(struct drm_panthor_obj_array, count),
		  offsetof(struct drm_panthor_obj_array, array), 0 },
		{ "drm_panthor_sync_op", sizeof(struct drm_panthor_sync_op),
		  offsetof(struct drm_panthor_sync_op, flags),
		  offsetof(struct drm_panthor_sync_op, handle),
		  offsetof(struct drm_panthor_sync_op, timeline_value), 0 },
		{ "drm_panthor_gpu_info", sizeof(struct drm_panthor_gpu_info),
		  offsetof(struct drm_panthor_gpu_info, gpu_id),
		  offsetof(struct drm_panthor_gpu_info, mmu_features),
		  offsetof(struct drm_panthor_gpu_info, shader_present),
		  offsetof(struct drm_panthor_gpu_info, gpu_features) },
		{ "drm_panthor_csif_info", sizeof(struct drm_panthor_csif_info),
		  offsetof(struct drm_panthor_csif_info, csg_slot_count),
		  offsetof(struct drm_panthor_csif_info, cs_reg_count),
		  offsetof(struct drm_panthor_csif_info, unpreserved_cs_reg_count),
		  offsetof(struct drm_panthor_csif_info, pad) },
		{ "drm_panthor_timestamp_info", sizeof(struct drm_panthor_timestamp_info),
		  offsetof(struct drm_panthor_timestamp_info, timestamp_frequency),
		  offsetof(struct drm_panthor_timestamp_info, flags),
		  offsetof(struct drm_panthor_timestamp_info, cycle_count),
		  offsetof(struct drm_panthor_timestamp_info, cpu_timestamp_nsec) },
		{ "drm_panthor_mmu_info", sizeof(struct drm_panthor_mmu_info),
		  offsetof(struct drm_panthor_mmu_info, page_size_bitmap), 0, 0, 0 },
		{ "drm_panthor_group_priorities_info", sizeof(struct drm_panthor_group_priorities_info),
		  offsetof(struct drm_panthor_group_priorities_info, allowed_mask),
		  offsetof(struct drm_panthor_group_priorities_info, pad), 0, 0 },
		{ "drm_panthor_dev_query", sizeof(struct drm_panthor_dev_query),
		  offsetof(struct drm_panthor_dev_query, type),
		  offsetof(struct drm_panthor_dev_query, size),
		  offsetof(struct drm_panthor_dev_query, pointer), 0 },
		{ "drm_panthor_vm_create", sizeof(struct drm_panthor_vm_create),
		  offsetof(struct drm_panthor_vm_create, flags),
		  offsetof(struct drm_panthor_vm_create, id),
		  offsetof(struct drm_panthor_vm_create, user_va_range), 0 },
		{ "drm_panthor_vm_destroy", sizeof(struct drm_panthor_vm_destroy),
		  offsetof(struct drm_panthor_vm_destroy, id),
		  offsetof(struct drm_panthor_vm_destroy, pad), 0, 0 },
		{ "drm_panthor_vm_bind_op", sizeof(struct drm_panthor_vm_bind_op),
		  offsetof(struct drm_panthor_vm_bind_op, bo_handle),
		  offsetof(struct drm_panthor_vm_bind_op, bo_offset),
		  offsetof(struct drm_panthor_vm_bind_op, va),
		  offsetof(struct drm_panthor_vm_bind_op, syncs) },
		{ "drm_panthor_vm_bind", sizeof(struct drm_panthor_vm_bind),
		  offsetof(struct drm_panthor_vm_bind, vm_id),
		  offsetof(struct drm_panthor_vm_bind, flags),
		  offsetof(struct drm_panthor_vm_bind, ops), 0 },
		{ "drm_panthor_vm_get_state", sizeof(struct drm_panthor_vm_get_state),
		  offsetof(struct drm_panthor_vm_get_state, vm_id),
		  offsetof(struct drm_panthor_vm_get_state, state), 0, 0 },
		{ "drm_panthor_bo_create", sizeof(struct drm_panthor_bo_create),
		  offsetof(struct drm_panthor_bo_create, size),
		  offsetof(struct drm_panthor_bo_create, flags),
		  offsetof(struct drm_panthor_bo_create, exclusive_vm_id),
		  offsetof(struct drm_panthor_bo_create, handle) },
		{ "drm_panthor_bo_mmap_offset", sizeof(struct drm_panthor_bo_mmap_offset),
		  offsetof(struct drm_panthor_bo_mmap_offset, handle),
		  offsetof(struct drm_panthor_bo_mmap_offset, pad),
		  offsetof(struct drm_panthor_bo_mmap_offset, offset), 0 },
		{ "drm_panthor_queue_create", sizeof(struct drm_panthor_queue_create),
		  offsetof(struct drm_panthor_queue_create, priority),
		  offsetof(struct drm_panthor_queue_create, pad),
		  offsetof(struct drm_panthor_queue_create, ringbuf_size), 0 },
		{ "drm_panthor_group_create", sizeof(struct drm_panthor_group_create),
		  offsetof(struct drm_panthor_group_create, queues),
		  offsetof(struct drm_panthor_group_create, compute_core_mask),
		  offsetof(struct drm_panthor_group_create, vm_id),
		  offsetof(struct drm_panthor_group_create, group_handle) },
		{ "drm_panthor_group_destroy", sizeof(struct drm_panthor_group_destroy),
		  offsetof(struct drm_panthor_group_destroy, group_handle),
		  offsetof(struct drm_panthor_group_destroy, pad), 0, 0 },
		{ "drm_panthor_queue_submit", sizeof(struct drm_panthor_queue_submit),
		  offsetof(struct drm_panthor_queue_submit, stream_size),
		  offsetof(struct drm_panthor_queue_submit, stream_addr),
		  offsetof(struct drm_panthor_queue_submit, latest_flush),
		  offsetof(struct drm_panthor_queue_submit, syncs) },
		{ "drm_panthor_group_submit", sizeof(struct drm_panthor_group_submit),
		  offsetof(struct drm_panthor_group_submit, group_handle),
		  offsetof(struct drm_panthor_group_submit, pad),
		  offsetof(struct drm_panthor_group_submit, queue_submits), 0 },
		{ "drm_panthor_group_get_state", sizeof(struct drm_panthor_group_get_state),
		  offsetof(struct drm_panthor_group_get_state, group_handle),
		  offsetof(struct drm_panthor_group_get_state, state),
		  offsetof(struct drm_panthor_group_get_state, fatal_queues),
		  offsetof(struct drm_panthor_group_get_state, pad) },
		{ "drm_panthor_tiler_heap_create", sizeof(struct drm_panthor_tiler_heap_create),
		  offsetof(struct drm_panthor_tiler_heap_create, vm_id),
		  offsetof(struct drm_panthor_tiler_heap_create, handle),
		  offsetof(struct drm_panthor_tiler_heap_create, tiler_heap_ctx_gpu_va),
		  offsetof(struct drm_panthor_tiler_heap_create, first_heap_chunk_gpu_va) },
		{ "drm_panthor_tiler_heap_destroy", sizeof(struct drm_panthor_tiler_heap_destroy),
		  offsetof(struct drm_panthor_tiler_heap_destroy, handle),
		  offsetof(struct drm_panthor_tiler_heap_destroy, pad), 0, 0 },
		{ "drm_panthor_bo_set_label", sizeof(struct drm_panthor_bo_set_label),
		  offsetof(struct drm_panthor_bo_set_label, handle),
		  offsetof(struct drm_panthor_bo_set_label, pad),
		  offsetof(struct drm_panthor_bo_set_label, label), 0 },
		{ "drm_panthor_set_user_mmio_offset", sizeof(struct drm_panthor_set_user_mmio_offset),
		  offsetof(struct drm_panthor_set_user_mmio_offset, offset), 0, 0, 0 },
		{ "drm_panthor_bo_sync_op", sizeof(struct drm_panthor_bo_sync_op),
		  offsetof(struct drm_panthor_bo_sync_op, handle),
		  offsetof(struct drm_panthor_bo_sync_op, type),
		  offsetof(struct drm_panthor_bo_sync_op, offset),
		  offsetof(struct drm_panthor_bo_sync_op, size) },
		{ "drm_panthor_bo_sync", sizeof(struct drm_panthor_bo_sync),
		  offsetof(struct drm_panthor_bo_sync, ops), 0, 0, 0 },
		{ "drm_panthor_bo_query_info", sizeof(struct drm_panthor_bo_query_info),
		  offsetof(struct drm_panthor_bo_query_info, handle),
		  offsetof(struct drm_panthor_bo_query_info, extra_flags),
		  offsetof(struct drm_panthor_bo_query_info, create_flags),
		  offsetof(struct drm_panthor_bo_query_info, pad) },
		{ "drm_syncobj_create", sizeof(struct drm_syncobj_create),
		  offsetof(struct drm_syncobj_create, handle),
		  offsetof(struct drm_syncobj_create, flags), 0, 0 },
		{ "drm_syncobj_destroy", sizeof(struct drm_syncobj_destroy),
		  offsetof(struct drm_syncobj_destroy, handle),
		  offsetof(struct drm_syncobj_destroy, pad), 0, 0 },
		{ "drm_syncobj_array", sizeof(struct drm_syncobj_array),
		  offsetof(struct drm_syncobj_array, handles),
		  offsetof(struct drm_syncobj_array, count_handles),
		  offsetof(struct drm_syncobj_array, pad), 0 },
		{ "drm_syncobj_wait", sizeof(struct drm_syncobj_wait),
		  offsetof(struct drm_syncobj_wait, handles),
		  offsetof(struct drm_syncobj_wait, timeout_nsec),
		  offsetof(struct drm_syncobj_wait, first_signaled),
		  offsetof(struct drm_syncobj_wait, deadline_nsec) },
		{ "drm_syncobj_timeline_wait", sizeof(struct drm_syncobj_timeline_wait),
		  offsetof(struct drm_syncobj_timeline_wait, handles),
		  offsetof(struct drm_syncobj_timeline_wait, points),
		  offsetof(struct drm_syncobj_timeline_wait, first_signaled),
		  offsetof(struct drm_syncobj_timeline_wait, deadline_nsec) },
		{ "drm_syncobj_timeline_array", sizeof(struct drm_syncobj_timeline_array),
		  offsetof(struct drm_syncobj_timeline_array, handles),
		  offsetof(struct drm_syncobj_timeline_array, points),
		  offsetof(struct drm_syncobj_timeline_array, count_handles),
		  offsetof(struct drm_syncobj_timeline_array, flags) },
		{ "drm_syncobj_transfer", sizeof(struct drm_syncobj_transfer),
		  offsetof(struct drm_syncobj_transfer, src_handle),
		  offsetof(struct drm_syncobj_transfer, dst_handle),
		  offsetof(struct drm_syncobj_transfer, src_point),
		  offsetof(struct drm_syncobj_transfer, dst_point) },
		{ "hakios_drm_surface", sizeof(struct hakios_drm_surface),
		  offsetof(struct hakios_drm_surface, surface),
		  offsetof(struct hakios_drm_surface, handle),
		  offsetof(struct hakios_drm_surface, size),
		  offsetof(struct hakios_drm_surface, planes) },
	};

	static const struct abi_selector_entry k_kern_selectors[] = {
		{ "DRM_IOCTL_GEM_CLOSE",                 kPanthorSelGemClose },
		{ "DRM_IOCTL_PANTHOR_DEV_QUERY",         kPanthorSelDevQuery },
		{ "DRM_IOCTL_PANTHOR_VM_CREATE",         kPanthorSelVmCreate },
		{ "DRM_IOCTL_PANTHOR_VM_DESTROY",        kPanthorSelVmDestroy },
		{ "DRM_IOCTL_PANTHOR_VM_BIND",           kPanthorSelVmBind },
		{ "DRM_IOCTL_PANTHOR_VM_GET_STATE",      kPanthorSelVmGetState },
		{ "DRM_IOCTL_PANTHOR_BO_CREATE",         kPanthorSelBoCreate },
		{ "DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET",    kPanthorSelBoMmapOffset },
		{ "DRM_IOCTL_PANTHOR_GROUP_CREATE",      kPanthorSelGroupCreate },
		{ "DRM_IOCTL_PANTHOR_GROUP_DESTROY",     kPanthorSelGroupDestroy },
		{ "DRM_IOCTL_PANTHOR_GROUP_SUBMIT",      kPanthorSelGroupSubmit },
		{ "DRM_IOCTL_PANTHOR_GROUP_GET_STATE",   kPanthorSelGroupGetState },
		{ "DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE", kPanthorSelTilerHeapCreate },
		{ "DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY",kPanthorSelTilerHeapDestroy },
		{ "DRM_IOCTL_PANTHOR_BO_SET_LABEL",      kPanthorSelBoSetLabel },
		{ "DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET", kPanthorSelSetUserMmioOffset },
		{ "DRM_IOCTL_PANTHOR_BO_SYNC",           kPanthorSelBoSync },
		{ "DRM_IOCTL_PANTHOR_BO_QUERY_INFO",     kPanthorSelBoQueryInfo },
		{ "DRM_IOCTL_SYNCOBJ_CREATE",            kPanthorSelDrmSyncobjCreate },
		{ "DRM_IOCTL_SYNCOBJ_DESTROY",           kPanthorSelDrmSyncobjDestroy },
		{ "DRM_IOCTL_SYNCOBJ_WAIT",              kPanthorSelDrmSyncobjWait },
		{ "DRM_IOCTL_SYNCOBJ_RESET",             kPanthorSelDrmSyncobjReset },
		{ "DRM_IOCTL_SYNCOBJ_SIGNAL",            kPanthorSelDrmSyncobjSignal },
		{ "DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT",     kPanthorSelDrmSyncobjTimelineWait },
		{ "DRM_IOCTL_SYNCOBJ_QUERY",             kPanthorSelDrmSyncobjQuery },
		{ "DRM_IOCTL_SYNCOBJ_TRANSFER",          kPanthorSelDrmSyncobjTransfer },
		{ "DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL",   kPanthorSelDrmSyncobjTimelineSig },
	};

	size_t mesa_layout_count = 0;
	const struct abi_layout_entry *mesa_layouts = mesa_panthor_abi_layouts(&mesa_layout_count);
	size_t kern_layout_count = sizeof(k_kern_layouts) / sizeof(k_kern_layouts[0]);
	CHECK_EQ_U64(kern_layout_count, mesa_layout_count);

	for (size_t i = 0; i < kern_layout_count && i < mesa_layout_count; i++) {
		CHECK(strcmp(k_kern_layouts[i].name, mesa_layouts[i].name) == 0);
		CHECK_EQ_U64(k_kern_layouts[i].size, mesa_layouts[i].size);
		CHECK_EQ_U64(k_kern_layouts[i].off0, mesa_layouts[i].off0);
		CHECK_EQ_U64(k_kern_layouts[i].off1, mesa_layouts[i].off1);
		CHECK_EQ_U64(k_kern_layouts[i].off2, mesa_layouts[i].off2);
		CHECK_EQ_U64(k_kern_layouts[i].off3, mesa_layouts[i].off3);
	}

	size_t mesa_sel_count = 0;
	const struct abi_selector_entry *mesa_sels = mesa_panthor_abi_selectors(&mesa_sel_count);
	size_t kern_sel_count = sizeof(k_kern_selectors) / sizeof(k_kern_selectors[0]);
	CHECK_EQ_U64(kern_sel_count, mesa_sel_count);

	for (size_t i = 0; i < kern_sel_count && i < mesa_sel_count; i++) {
		CHECK(strcmp(k_kern_selectors[i].name, mesa_sels[i].name) == 0);
		CHECK_EQ_U64(k_kern_selectors[i].selector, mesa_sels[i].selector);
	}

	/* Verify hakios_drm.c verbatim defines */
	CHECK(strcmp(panthor_host_service_name(), "HakiosPanthor") == 0);
	CHECK(strcmp(panthor_host_userclient_class(), "HakiosPanthorUserClient") == 0);
	CHECK_EQ_U64(HAKIOS_PANTHOR_FLUSH_ID_TYPE, 0xfffffffeU);
	CHECK_EQ_U64(HAKIOS_PANTHOR_GPU_DESCRIBE, 0xffffffffU);
	CHECK_EQ_U64(kPanthorSelHakiosSurfaceSeq, 0x7cU);
	CHECK_EQ_U64(kPanthorSelHakiosWait, 0x7dU);
	CHECK_EQ_U64(kPanthorSelHakiosSurface, 0x7eU);
	CHECK_EQ_U64(kPanthorSelGemClose, 0x09U);
	CHECK_EQ_U64(kPanthorSelSyncobjCreate, 0x70U);
	CHECK_EQ_U64(kPanthorSelSyncobjSignal, 0x75U);

	/* Directly read Mesa hakios_drm.c to double-verify its verbatim #define macros */
	FILE *fp = fopen("/home/boxd/HakiOS-degas/work/degas-mali-mesa-10c/mesa-26.2.5/src/hakios-drm/hakios_drm.c", "r");
	CHECK(fp != NULL);
	if (fp != NULL) {
		fseek(fp, 0, SEEK_END);
		long fsz = ftell(fp);
		fseek(fp, 0, SEEK_SET);
		char *src = static_cast<char *>(calloc(1, (size_t)fsz + 1));
		CHECK(src != NULL);
		if (src != NULL) {
			size_t nread = fread(src, 1, (size_t)fsz, fp);
			CHECK_EQ_U64(nread, (uint64_t)fsz);
			CHECK(strstr(src, "#define HAKIOS_PANTHOR_SERVICE        \"HakiosPanthor\"") != NULL);
			CHECK(strstr(src, "#define HAKIOS_PANTHOR_FLUSH_ID_TYPE  0xfffffffeU") != NULL);
			CHECK(strstr(src, "#define HAKIOS_GPU_SURFACE            0x7e") != NULL);
			CHECK(strstr(src, "#define HAKIOS_GPU_DESCRIBE           0xffffffffu") != NULL);
			CHECK(strstr(src, "#define HAKIOS_WAIT                   0x7d") != NULL);
			CHECK(strstr(src, "#define HAKIOS_SURFACE_SEQ            0x7c") != NULL);
			free(src);
		}
		fclose(fp);
	}
}

/* =========================================================================
 * Test 2: DEV_QUERY & SET_USER_MMIO_OFFSET
 * ========================================================================= */
static void
test_dev_query_and_mmio_offset(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);
	CHECK(c != NULL);

	/* Size probe (pointer == 0) */
	struct drm_panthor_dev_query q;
	memset(&q, 0, sizeof(q));
	q.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(q.size, sizeof(struct drm_panthor_gpu_info));

	/* Full GPU_INFO query */
	struct drm_panthor_gpu_info gi;
	memset(&gi, 0, sizeof(gi));
	q.pointer = (uint64_t)(uintptr_t)&gi;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(gi.gpu_id, 0xB8A31030U);
	CHECK_EQ_U64(gi.shader_present, 0x00130013ULL);
	CHECK_EQ_U64(gi.as_present, 0xFFU);
	CHECK_EQ_U64(DRM_PANTHOR_MMU_VA_BITS(gi.mmu_features), 48U);
	CHECK_EQ_U64(gi.selected_coherency, DRM_PANTHOR_GPU_COHERENCY_NONE);

	/* CSIF_INFO */
	struct drm_panthor_csif_info ci;
	memset(&ci, 0, sizeof(ci));
	q.type = DRM_PANTHOR_DEV_QUERY_CSIF_INFO;
	q.size = sizeof(ci);
	q.pointer = (uint64_t)(uintptr_t)&ci;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(ci.csg_slot_count, 8U);
	CHECK_EQ_U64(ci.cs_reg_count, 96U);
	CHECK_EQ_U64(ci.unpreserved_cs_reg_count, 4U);

	/* TIMESTAMP_INFO (preserves input flags) */
	struct drm_panthor_timestamp_info ti;
	memset(&ti, 0, sizeof(ti));
	ti.flags = DRM_PANTHOR_TIMESTAMP_GPU | DRM_PANTHOR_TIMESTAMP_FREQ;
	q.type = DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO;
	q.size = sizeof(ti);
	q.pointer = (uint64_t)(uintptr_t)&ti;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(ti.timestamp_frequency, 13000000ULL);
	CHECK_EQ_U64(ti.flags, (uint32_t)(DRM_PANTHOR_TIMESTAMP_GPU | DRM_PANTHOR_TIMESTAMP_FREQ));

	/* GROUP_PRIORITIES_INFO */
	struct drm_panthor_group_priorities_info pi;
	memset(&pi, 0, sizeof(pi));
	q.type = DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO;
	q.size = sizeof(pi);
	q.pointer = (uint64_t)(uintptr_t)&pi;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(pi.allowed_mask, 0x0fU);

	/* MMU_INFO */
	struct drm_panthor_mmu_info mi;
	memset(&mi, 0, sizeof(mi));
	q.type = DRM_PANTHOR_DEV_QUERY_MMU_INFO;
	q.size = sizeof(mi);
	q.pointer = (uint64_t)(uintptr_t)&mi;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(mi.page_size_bitmap, 4096ULL);

	/* Truncated buffer copy (forward/backward compatibility) */
	uint32_t gpu_id_only = 0;
	q.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
	q.size = 4;
	q.pointer = (uint64_t)(uintptr_t)&gpu_id_only;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnSuccess);
	CHECK_EQ_U64(q.size, 4U);
	CHECK_EQ_U64(gpu_id_only, 0xB8A31030U);

	/* Invalid query type */
	q.type = 99U;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnBadArgument);

	/* Faulting copyout */
	panthor_host_set_fault_copyout(true);
	q.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
	q.size = sizeof(gi);
	q.pointer = (uint64_t)(uintptr_t)&gi;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnVMError);
	panthor_host_set_fault_copyout(false);

	/* SET_USER_MMIO_OFFSET */
	struct drm_panthor_set_user_mmio_offset mmio = { DRM_PANTHOR_USER_MMIO_OFFSET_64BIT };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSetUserMmioOffset, &mmio, sizeof(mmio)), kIOReturnSuccess);
	mmio.offset = DRM_PANTHOR_USER_MMIO_OFFSET_32BIT;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSetUserMmioOffset, &mmio, sizeof(mmio)), kIOReturnSuccess);
	mmio.offset = 0x12345000ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSetUserMmioOffset, &mmio, sizeof(mmio)), kIOReturnBadArgument);

	/* Not-ready gate */
	ctx.ready = false;
	q.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO;
	q.pointer = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDevQuery, &q, sizeof(q)), kIOReturnNotReady);
	ctx.ready = true;

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 3: BO Lifecycle, Mapping, OOM, Labels, Sync, Invalid Handles
 * ========================================================================= */
static void
test_bo_lifecycle_and_oom(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	/* Reject invalid BO_CREATE arguments */
	struct drm_panthor_bo_create bc;
	memset(&bc, 0, sizeof(bc));
	bc.size = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnBadArgument);

	bc.size = (5ULL << 30); /* > 4 GiB PANTHOR_MAX_BO_SIZE cap */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnBadArgument);

	bc.size = 4096;
	bc.flags = 0x1000U; /* unknown flag */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnBadArgument);

	bc.flags = 0;
	bc.pad = 1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnBadArgument);

	bc.pad = 0;
	bc.exclusive_vm_id = 77; /* non-existent VM */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnNotFound);

	/* Create valid normal BO (1 byte rounds up to 16 KiB host page) */
	memset(&bc, 0, sizeof(bc));
	bc.size = 1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnSuccess);
	CHECK_EQ_U64(bc.size, 16384ULL);
	CHECK(bc.handle > 0);
	uint32_t h1 = bc.handle;

	/* BO_MMAP_OFFSET + clientMemoryForType(h1) */
	struct drm_panthor_bo_mmap_offset mo = { h1, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoMmapOffset, &mo, sizeof(mo)), kIOReturnSuccess);
	CHECK_EQ_U64(mo.offset, (uint64_t)h1 << 16);

	uint32_t map_opts = 0xdeadbeefU;
	struct panthor_host_mem_desc *mem = NULL;
	CHECK_EQ_I32(panthor_host_client_map_memory(c, h1, &map_opts, &mem), kIOReturnSuccess);
	CHECK(mem != NULL);
	CHECK_EQ_U64(map_opts & kIOMapReadOnly, 0U);
	CHECK_EQ_U64(mem->length, 16384ULL);
	CHECK_EQ_U64(mem->refcnt, 2U); /* BO table + caller mapping */
	panthor_host_mem_release(mem);

	/* BO_SET_LABEL + BO_QUERY_INFO + BO_SYNC */
	const char *lbl = "panthor-vtx-buf";
	struct drm_panthor_bo_set_label sl = { h1, 0, (uint64_t)(uintptr_t)lbl };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoSetLabel, &sl, sizeof(sl)), kIOReturnSuccess);

	struct drm_panthor_bo_query_info qi = { h1, 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoQueryInfo, &qi, sizeof(qi)), kIOReturnSuccess);
	CHECK_EQ_U64(qi.create_flags, 0U);
	CHECK_EQ_U64(qi.extra_flags, 0U);

	struct drm_panthor_bo_sync_op sync_ops[2] = {
		{ h1, DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH, 0, 4096 },
		{ h1, DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE, 4096, 4096 },
	};
	struct drm_panthor_bo_sync bs;
	bs.ops.stride = sizeof(sync_ops[0]);
	bs.ops.count = 2;
	bs.ops.array = (uint64_t)(uintptr_t)sync_ops;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoSync, &bs, sizeof(bs)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.bo_sync_calls, 2U);

	/* Out-of-bounds BO_SYNC rejected */
	sync_ops[0].offset = 16384;
	sync_ops[0].size = 4096;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoSync, &bs, sizeof(bs)), kIOReturnBadArgument);

	/* Create NO_MMAP + WB BO */
	memset(&bc, 0, sizeof(bc));
	bc.size = 32768;
	bc.flags = DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnSuccess);
	uint32_t h_nommap = bc.handle;

	mo = { h_nommap, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoMmapOffset, &mo, sizeof(mo)), kIOReturnBadArgument);
	CHECK_EQ_I32(panthor_host_client_map_memory(c, h_nommap, &map_opts, &mem), kIOReturnNotPermitted);
	CHECK(mem == NULL);

	/* OOM injection: both memory allocator and backend bo_alloc_pages */
	panthor_host_set_fail_alloc_mem(true);
	memset(&bc, 0, sizeof(bc));
	bc.size = 16384;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnNoMemory);
	panthor_host_set_fail_alloc_mem(false);

	ctx.fail_bo_alloc = true;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnNoMemory);
	ctx.fail_bo_alloc = false;

	/* GEM_CLOSE + double-close + invalid handle */
	struct drm_gem_close gc = { h1, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnSuccess);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnNotFound);
	CHECK_EQ_I32(panthor_host_client_map_memory(c, h1, &map_opts, &mem), kIOReturnBadArgument);

	gc.handle = h_nommap;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnSuccess);

	gc.handle = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnBadArgument);

	struct panthor_host_client_stats stats;
	panthor_host_client_stats(c, &stats);
	CHECK_EQ_U64(stats.live_bos, 0U);
	CHECK_EQ_U64(stats.live_mem_descs, 0U);
	CHECK_EQ_U64(ctx.live_bos, 0U);

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 4: FLUSH_ID Read-Only Physical Mapping Guard (0xfffffffeU)
 * ========================================================================= */
static void
test_flush_id_ro_mapping_guard(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	uint32_t opts = 0;
	struct panthor_host_mem_desc *m1 = NULL;
	struct panthor_host_mem_desc *m2 = NULL;

	/* 0xfffffffeU MUST return RO 4 KiB physical mapping of 0x13010000 */
	CHECK_EQ_I32(panthor_host_client_map_memory(c, HAKIOS_PANTHOR_FLUSH_ID_TYPE, &opts, &m1),
	    kIOReturnSuccess);
	CHECK(m1 != NULL);
	CHECK(m1->is_physical);
	CHECK_EQ_U64(m1->phys_addr, 0x13010000ULL);
	CHECK_EQ_U64(m1->length, 4096ULL);
	CHECK_EQ_U64(m1->direction, kIODirectionIn); /* RO direction */
	CHECK((opts & kIOMapReadOnly) != 0);         /* RO mapping bit enforced */
	CHECK((opts & kIOMapInhibitCache) != 0);     /* Device/uncached MMIO */

	/* Second map reuses the cached descriptor without allocating a second one */
	CHECK_EQ_I32(panthor_host_client_map_memory(c, HAKIOS_PANTHOR_FLUSH_ID_TYPE, &opts, &m2),
	    kIOReturnSuccess);
	CHECK(m1 == m2);
	CHECK_EQ_U64(m1->refcnt, 3U); /* client cache + m1 + m2 */

	/* 0xffffffffU (GPU_DESCRIBE) and 0 MUST be rejected */
	struct panthor_host_mem_desc *bad = NULL;
	CHECK_EQ_I32(panthor_host_client_map_memory(c, 0xffffffffU, &opts, &bad), kIOReturnBadArgument);
	CHECK(bad == NULL);
	CHECK_EQ_I32(panthor_host_client_map_memory(c, 0U, &opts, &bad), kIOReturnBadArgument);

	panthor_host_mem_release(m1);
	panthor_host_mem_release(m2);
	panthor_host_client_close(c);

	struct panthor_host_client_stats stats;
	panthor_host_client_stats(c, &stats);
	CHECK(!stats.flush_id_cached);
	CHECK_EQ_U64(stats.live_mem_descs, 0U);

	/* Mapping after clientClose must fail with kIOReturnNotOpen */
	CHECK_EQ_I32(panthor_host_client_map_memory(c, HAKIOS_PANTHOR_FLUSH_ID_TYPE, &opts, &bad),
	    kIOReturnNotOpen);

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 5: IOSurface Describe, Import, Dedup, RO Guard & SurfaceSeq / Wait
 * ========================================================================= */
static void
test_iosurface_import_and_display_sync(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	uint8_t dummy_pixels[65536];
	memset(dummy_pixels, 0x5a, sizeof(dummy_pixels));

	struct panthor_host_surface_desc sd;
	memset(&sd, 0, sizeof(sd));
	sd.sid = 42;
	sd.alloc_size = 65536;
	sd.offset = 0;
	sd.bytes_per_row = 512;
	sd.width = 128;
	sd.height = 128;
	sd.pixel_format = 0x42475241U; /* 'BGRA' */
	sd.plane_count = 1;
	sd.phys_base = 0x200000000ULL;
	sd.pixels = dummy_pixels;
	CHECK_EQ_I32(panthor_host_surface_register(&sd), kIOReturnSuccess);

	/* Describe only (handle == 0xffffffffU) -> NO BO created, NO surface leak */
	struct hakios_drm_surface req;
	memset(&req, 0, sizeof(req));
	req.surface = 42;
	req.handle = HAKIOS_PANTHOR_GPU_DESCRIBE;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurface, &req, sizeof(req)), kIOReturnSuccess);
	CHECK_EQ_U64(req.handle, 0U);
	CHECK_EQ_U64(req.size, 65536ULL);
	CHECK_EQ_U64(req.width, 128U);
	CHECK_EQ_U64(req.height, 128U);
	CHECK_EQ_U64(req.row_bytes, 512U);
	CHECK_EQ_U64(req.pixel_format, 0x42475241U);
	CHECK_EQ_U64(req.planes, 1U);

	struct panthor_host_client_stats stats;
	panthor_host_client_stats(c, &stats);
	CHECK_EQ_U64(stats.live_bos, 0U);
	CHECK_EQ_U64(stats.live_surface_holds, 0U);

	/* Import IOSurface -> creates BO flagged DRM_PANTHOR_BO_IS_IMPORTED */
	memset(&req, 0, sizeof(req));
	req.surface = 42;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurface, &req, sizeof(req)), kIOReturnSuccess);
	uint32_t surf_handle = req.handle;
	CHECK(surf_handle > 0);
	CHECK_EQ_U64(ctx.bo_import_calls, 1U);

	/* Re-import same IOSurface -> returns identical handle, zero extra holds */
	memset(&req, 0, sizeof(req));
	req.surface = 42;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurface, &req, sizeof(req)), kIOReturnSuccess);
	CHECK_EQ_U64(req.handle, surf_handle);
	CHECK_EQ_U64(ctx.bo_import_calls, 1U);
	panthor_host_client_stats(c, &stats);
	CHECK_EQ_U64(stats.live_surface_holds, 1U);

	/* BO_QUERY_INFO confirms DRM_PANTHOR_BO_IS_IMPORTED */
	struct drm_panthor_bo_query_info qi = { surf_handle, 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoQueryInfo, &qi, sizeof(qi)), kIOReturnSuccess);
	CHECK_EQ_U64(qi.extra_flags, DRM_PANTHOR_BO_IS_IMPORTED);

	/* Read-only client-backed IOSurface -> RO mapping + forced RO VM_BIND */
	struct panthor_host_surface_desc ro_sd = sd;
	ro_sd.sid = 43;
	ro_sd.client_backed = true;
	ro_sd.client_read_only = true;
	CHECK_EQ_I32(panthor_host_surface_register(&ro_sd), kIOReturnSuccess);

	memset(&req, 0, sizeof(req));
	req.surface = 43;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurface, &req, sizeof(req)), kIOReturnSuccess);
	uint32_t ro_handle = req.handle;

	uint32_t map_opts = 0;
	struct panthor_host_mem_desc *ro_mem = NULL;
	CHECK_EQ_I32(panthor_host_client_map_memory(c, ro_handle, &map_opts, &ro_mem), kIOReturnSuccess);
	CHECK((map_opts & kIOMapReadOnly) != 0);
	panthor_host_mem_release(ro_mem);

	/* Bind RO surface into VM -> backend must receive DRM_PANTHOR_VM_BIND_OP_MAP_READONLY */
	struct drm_panthor_vm_create vc = { 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc, sizeof(vc)), kIOReturnSuccess);
	struct drm_panthor_vm_bind_op bop;
	memset(&bop, 0, sizeof(bop));
	bop.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
	bop.bo_handle = ro_handle;
	bop.va = 0x100000ULL;
	bop.size = 65536ULL;
	struct drm_panthor_vm_bind vb;
	memset(&vb, 0, sizeof(vb));
	vb.vm_id = vc.id;
	vb.ops.stride = sizeof(bop);
	vb.ops.count = 1;
	vb.ops.array = (uint64_t)(uintptr_t)&bop;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);
	CHECK((ctx.last_vm->last_map_flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY) != 0);

	/* kHakiosSurfaceSeq (0x7c) & kHakiosWait (0x7d) */
	struct hakios_surface_seq sseq = { 42, 0, 999ULL };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurfaceSeq, &sseq, sizeof(sseq)),
	    kIOReturnSuccess);
	struct panthor_host_surface_desc queried;
	CHECK(panthor_host_surface_query(42, &queried));
	CHECK_EQ_U64(queried.last_seq, 999ULL);

	struct hakios_wait hw = { 999ULL, 10000000LL };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, &hw, sizeof(hw)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.last_waited_seq, 999ULL);
	ctx.wait_seq_timeout = true;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, &hw, sizeof(hw)), kIOReturnTimeout);
	ctx.wait_seq_timeout = false;

	panthor_host_client_destroy(c);
	CHECK_EQ_U64(ctx.live_bos, 0U);
	CHECK_EQ_U64(ctx.live_vms, 0U);
}

/* =========================================================================
 * Test 6: VM Bind, Partial Split Unmap, Sparse, Deferred BO Release
 * ========================================================================= */
static void
test_vm_bind_unmap_and_deferred_bo_release(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	/* Create VM1 (default user_va_range -> 2^47) & VM2 */
	struct drm_panthor_vm_create vc1 = { 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc1, sizeof(vc1)), kIOReturnSuccess);
	CHECK_EQ_U64(vc1.user_va_range, (1ULL << 47));

	struct drm_panthor_vm_create vc2 = { 0, 0, (1ULL << 40) };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc2, sizeof(vc2)), kIOReturnSuccess);

	/* Create 64 KiB BO exclusive to VM1 */
	struct drm_panthor_bo_create bc;
	memset(&bc, 0, sizeof(bc));
	bc.size = 65536;
	bc.exclusive_vm_id = vc1.id;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnSuccess);
	uint32_t bo1 = bc.handle;

	/* Reject binding VM1-exclusive BO into VM2 */
	struct drm_panthor_vm_bind_op op;
	memset(&op, 0, sizeof(op));
	op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
	op.bo_handle = bo1;
	op.va = 0x200000ULL;
	op.size = 65536ULL;
	struct drm_panthor_vm_bind vb = { vc2.id, 0, { sizeof(op), 1, (uint64_t)(uintptr_t)&op } };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnBadArgument);

	/* Bind BO1 into VM1 at 0x200000..0x210000 */
	vb.vm_id = vc1.id;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);

	/* Overlap at 0x208000 must be rejected */
	op.va = 0x208000ULL;
	op.size = 16384ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnBadArgument);

	/* Sparse mapping (requires NOEXEC + bo_handle == 0) */
	memset(&op, 0, sizeof(op));
	op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE;
	op.va = 0x400000ULL;
	op.size = 16384ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnBadArgument);
	op.flags |= DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);

	/* Close BO1 handle WHILE STILL MAPPED in VM1 -> backing stays alive! */
	struct drm_gem_close gc = { bo1, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 1U); /* still held by VM1 mapping! */

	/* Middle-hole partial unmap of 0x204000..0x208000 splits mapping into 2 pieces */
	memset(&op, 0, sizeof(op));
	op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
	op.va = 0x204000ULL;
	op.size = 16384ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 1U); /* still held by left & right halves */

	/* Unmap entire 0x200000..0x210000 -> drops both halves -> BO1 finally freed! */
	op.va = 0x200000ULL;
	op.size = 65536ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 0U);
	CHECK_EQ_U64(ctx.bo_free_calls, 1U);

	/* VM_GET_STATE reflects backend UNUSABLE and rejects subsequent MAPs */
	struct drm_panthor_vm_get_state vs = { vc2.id, 99 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmGetState, &vs, sizeof(vs)), kIOReturnSuccess);
	CHECK_EQ_U64(vs.state, DRM_PANTHOR_VM_STATE_USABLE);

	ctx.last_vm->state = DRM_PANTHOR_VM_STATE_UNUSABLE;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmGetState, &vs, sizeof(vs)), kIOReturnSuccess);
	CHECK_EQ_U64(vs.state, DRM_PANTHOR_VM_STATE_UNUSABLE);

	/* Async VM_BIND with SYNC_ONLY + timeline syncobj */
	struct drm_syncobj_create sc = { 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjCreate, &sc, sizeof(sc)), kIOReturnSuccess);
	struct drm_panthor_sync_op sop = {
		(uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ,
		sc.handle,
		77ULL
	};
	memset(&op, 0, sizeof(op));
	op.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY;
	op.syncs = { sizeof(sop), 1, (uint64_t)(uintptr_t)&sop };
	vb.vm_id = vc1.id;
	vb.flags = 0; /* sync VM_BIND must reject syncs */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnBadArgument);

	vb.flags = DRM_PANTHOR_VM_BIND_ASYNC;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);

	uint64_t qpt = 0;
	struct drm_syncobj_timeline_array qa = {
		(uint64_t)(uintptr_t)&sc.handle, (uint64_t)(uintptr_t)&qpt, 1, 0
	};
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjQuery, &qa, sizeof(qa)), kIOReturnSuccess);
	CHECK_EQ_U64(qpt, 77ULL);

	/* Destroy VMs cleanly */
	struct drm_panthor_vm_destroy vd = { vc1.id, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmDestroy, &vd, sizeof(vd)), kIOReturnSuccess);
	vd.id = vc2.id;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmDestroy, &vd, sizeof(vd)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_vms, 0U);

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 7: Binary & Timeline Syncobj (Real Blocking Wait / Wakeup / Timeout)
 * ========================================================================= */
struct waiter_args {
	struct panthor_host_client *client;
	uint32_t selector;
	uint32_t handles[2];
	uint64_t points[2];
	uint32_t count;
	uint32_t flags;
	uint64_t rel_timeout_ns;
	int      result;
	uint32_t first_signaled;
};

static void *
syncobj_waiter_thread(void *arg)
{
	struct waiter_args *w = static_cast<struct waiter_args *>(arg);
	int64_t abs_deadline = (int64_t)(host_now_ns() + w->rel_timeout_ns);
	if (w->selector == kPanthorSelSyncobjTimelineWait ||
	    w->selector == kPanthorSelDrmSyncobjTimelineWait) {
		struct drm_syncobj_timeline_wait req;
		memset(&req, 0, sizeof(req));
		req.handles = (uint64_t)(uintptr_t)w->handles;
		req.points = (uint64_t)(uintptr_t)w->points;
		req.timeout_nsec = abs_deadline;
		req.count_handles = w->count;
		req.flags = w->flags;
		w->result = panthor_host_client_call(w->client, w->selector, &req, sizeof(req));
		w->first_signaled = req.first_signaled;
	} else {
		struct drm_syncobj_wait req;
		memset(&req, 0, sizeof(req));
		req.handles = (uint64_t)(uintptr_t)w->handles;
		req.timeout_nsec = abs_deadline;
		req.count_handles = w->count;
		req.flags = w->flags;
		w->result = panthor_host_client_call(w->client, w->selector, &req, sizeof(req));
		w->first_signaled = req.first_signaled;
	}
	return NULL;
}

static void
test_syncobj_timeline_and_concurrency(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	/* Create via compact 0x70 and Linux DRM 0xbf */
	struct drm_syncobj_create sc1 = { 0, 0 };
	struct drm_syncobj_create sc2 = { 0, DRM_SYNCOBJ_CREATE_SIGNALED };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjCreate, &sc1, sizeof(sc1)), kIOReturnSuccess);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDrmSyncobjCreate, &sc2, sizeof(sc2)), kIOReturnSuccess);
	CHECK(sc1.handle != 0 && sc2.handle != 0 && sc1.handle != sc2.handle);

	/* Pre-signaled sc2 succeeds immediately even with timeout == 0 */
	struct drm_syncobj_wait sw;
	memset(&sw, 0, sizeof(sw));
	sw.handles = (uint64_t)(uintptr_t)&sc2.handle;
	sw.timeout_nsec = 0;
	sw.count_handles = 1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjWait, &sw, sizeof(sw)), kIOReturnSuccess);

	/* Unsignaled sc1 times out immediately with timeout == 0 */
	sw.handles = (uint64_t)(uintptr_t)&sc1.handle;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDrmSyncobjWait, &sw, sizeof(sw)), kIOReturnTimeout);

	/* Real blocking timeout test (~25 ms) */
	uint64_t t0 = host_now_ns();
	sw.timeout_nsec = (int64_t)(t0 + 25000000ULL);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjWait, &sw, sizeof(sw)), kIOReturnTimeout);
	uint64_t elapsed_ms = (host_now_ns() - t0) / 1000000ULL;
	CHECK(elapsed_ms >= 15ULL);

	/* Real multi-threaded timeline wait (waits for point 10, ignores intermediate point 5) */
	struct waiter_args w;
	memset(&w, 0, sizeof(w));
	w.client = c;
	w.selector = kPanthorSelSyncobjTimelineWait;
	w.handles[0] = sc1.handle;
	w.points[0] = 10ULL;
	w.count = 1;
	w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
	w.rel_timeout_ns = 1000000000ULL; /* 1 s */

	pthread_t tid;
	CHECK_EQ_I32(pthread_create(&tid, NULL, syncobj_waiter_thread, &w), 0);

	usleep(15000); /* 15 ms: signal intermediate point 5 */
	uint64_t pt = 5ULL;
	struct drm_syncobj_timeline_array sig = {
		(uint64_t)(uintptr_t)&sc1.handle, (uint64_t)(uintptr_t)&pt, 1, 0
	};
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjTimelineSig, &sig, sizeof(sig)),
	    kIOReturnSuccess);

	usleep(15000); /* 15 ms: signal target point 10 -> wakes waiter */
	pt = 10ULL;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDrmSyncobjTimelineSig, &sig, sizeof(sig)),
	    kIOReturnSuccess);

	pthread_join(tid, NULL);
	CHECK_EQ_I32(w.result, kIOReturnSuccess);

	/* Reset sc1 & sc2, then test WAIT_ANY returning first_signaled == 1 */
	uint32_t both[2] = { sc1.handle, sc2.handle };
	struct drm_syncobj_array arr = { (uint64_t)(uintptr_t)both, 2, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjReset, &arr, sizeof(arr)), kIOReturnSuccess);

	memset(&w, 0, sizeof(w));
	w.client = c;
	w.selector = kPanthorSelDrmSyncobjWait;
	w.handles[0] = sc1.handle;
	w.handles[1] = sc2.handle;
	w.count = 2;
	w.flags = 0; /* WAIT_ANY */
	w.rel_timeout_ns = 1000000000ULL;

	CHECK_EQ_I32(pthread_create(&tid, NULL, syncobj_waiter_thread, &w), 0);
	usleep(15000);
	struct drm_syncobj_array sig2 = { (uint64_t)(uintptr_t)&sc2.handle, 1, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjSignal, &sig2, sizeof(sig2)),
	    kIOReturnSuccess);

	pthread_join(tid, NULL);
	CHECK_EQ_I32(w.result, kIOReturnSuccess);
	CHECK_EQ_U64(w.first_signaled, 1U);

	/* Transfer signaled sc2 -> timeline sc1 at point 42 */
	struct drm_syncobj_transfer tr = { sc2.handle, sc1.handle, 0, 42ULL, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjTransfer, &tr, sizeof(tr)),
	    kIOReturnSuccess);
	uint64_t qpt = 0;
	struct drm_syncobj_timeline_array qreq = {
		(uint64_t)(uintptr_t)&sc1.handle, (uint64_t)(uintptr_t)&qpt, 1, 0
	};
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDrmSyncobjQuery, &qreq, sizeof(qreq)),
	    kIOReturnSuccess);
	CHECK_EQ_U64(qpt, 42ULL);

	/* Verify clientClose() wakes any sleeping waiter with kIOReturnAborted */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelDrmSyncobjReset, &arr, sizeof(arr)),
	    kIOReturnSuccess);
	memset(&w, 0, sizeof(w));
	w.client = c;
	w.selector = kPanthorSelSyncobjWait;
	w.handles[0] = sc1.handle;
	w.count = 1;
	w.rel_timeout_ns = 2000000000ULL;
	CHECK_EQ_I32(pthread_create(&tid, NULL, syncobj_waiter_thread, &w), 0);
	usleep(15000);
	panthor_host_client_close(c);
	pthread_join(tid, NULL);
	CHECK_EQ_I32(w.result, kIOReturnAborted);

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 8: Scheduling Groups, Command Submission & Tiler Heaps
 * ========================================================================= */
static void
test_groups_and_tiler_heaps(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	struct drm_panthor_vm_create vc = { 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc, sizeof(vc)), kIOReturnSuccess);

	/* Create 2-queue group on MC6 mask 0x00130013 */
	struct drm_panthor_queue_create queues[2] = {
		{ 8, { 0, 0, 0 }, 16384 },
		{ 4, { 0, 0, 0 }, 8192 },
	};
	struct drm_panthor_group_create gc;
	memset(&gc, 0, sizeof(gc));
	gc.queues = { sizeof(queues[0]), 2, (uint64_t)(uintptr_t)queues };
	gc.max_compute_cores = 6;
	gc.max_fragment_cores = 6;
	gc.max_tiler_cores = 1;
	gc.priority = PANTHOR_GROUP_PRIORITY_MEDIUM;
	gc.compute_core_mask = MTK_PANTHOR_DEGAS_SHADER_PRESENT;
	gc.fragment_core_mask = MTK_PANTHOR_DEGAS_SHADER_PRESENT;
	gc.tiler_core_mask = MTK_PANTHOR_DEGAS_TILER_PRESENT;
	gc.vm_id = vc.id;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupCreate, &gc, sizeof(gc)), kIOReturnSuccess);
	uint32_t grp_h = gc.group_handle;
	CHECK(grp_h > 0);

	/* Reject core count exceeding popcount(mask) */
	gc.max_compute_cores = 7; /* MC6 only has 6 bits set */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupCreate, &gc, sizeof(gc)), kIOReturnBadArgument);

	/* Create syncobj for GROUP_SUBMIT signal */
	struct drm_syncobj_create sc = { 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjCreate, &sc, sizeof(sc)), kIOReturnSuccess);

	struct drm_panthor_sync_op sig_op = {
		(uint32_t)DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ,
		sc.handle,
		5ULL
	};
	struct drm_panthor_queue_submit qs;
	memset(&qs, 0, sizeof(qs));
	qs.queue_index = 1;
	qs.stream_size = 64;
	qs.stream_addr = 0x100040ULL; /* 64B aligned */
	qs.latest_flush = 1;
	qs.syncs = { sizeof(sig_op), 1, (uint64_t)(uintptr_t)&sig_op };

	struct drm_panthor_group_submit gs;
	memset(&gs, 0, sizeof(gs));
	gs.group_handle = grp_h;
	gs.queue_submits = { sizeof(qs), 1, (uint64_t)(uintptr_t)&qs };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnSuccess);
	CHECK_EQ_U64(gs.pad, 10U); /* backend returned seq=10 in pad for hakios_drm.c */
	CHECK_EQ_U64(ctx.group_submit_calls, 1U);

	/* Verify timeline syncobj reached point 5 */
	uint64_t pt = 0;
	struct drm_syncobj_timeline_array qa = {
		(uint64_t)(uintptr_t)&sc.handle, (uint64_t)(uintptr_t)&pt, 1, 0
	};
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjQuery, &qa, sizeof(qa)), kIOReturnSuccess);
	CHECK_EQ_U64(pt, 5ULL);

	/* Reject misaligned stream_addr, invalid queue_index, and non-zero pad on input */
	qs.stream_addr = 0x100004ULL;
	gs.pad = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnBadArgument);
	qs.stream_addr = 0x100040ULL;
	qs.queue_index = 2; /* out of bounds */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnBadArgument);

	/* GROUP_GET_STATE reflects backend FATAL_FAULT & rejects further submits */
	ctx.last_group->state = DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
	ctx.last_group->fatal_queues = 0x2U;
	struct drm_panthor_group_get_state ggs = { grp_h, 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupGetState, &ggs, sizeof(ggs)), kIOReturnSuccess);
	CHECK_EQ_U64(ggs.state, DRM_PANTHOR_GROUP_STATE_FATAL_FAULT);
	CHECK_EQ_U64(ggs.fatal_queues, 0x2U);

	qs.queue_index = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnBadArgument);

	/* TILER_HEAP_CREATE & validation */
	struct drm_panthor_tiler_heap_create hc;
	memset(&hc, 0, sizeof(hc));
	hc.vm_id = vc.id;
	hc.initial_chunk_count = 2;
	hc.chunk_size = 256U << 10; /* 256 KiB */
	hc.max_chunks = 16;
	hc.target_in_flight = 5;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapCreate, &hc, sizeof(hc)), kIOReturnSuccess);
	uint32_t heap_h = hc.handle;
	CHECK(heap_h > 0);
	CHECK_EQ_U64(hc.tiler_heap_ctx_gpu_va, 0x800000010000ULL);
	CHECK_EQ_U64(hc.first_heap_chunk_gpu_va, 0x800000100000ULL);

	/* Reject invalid chunk sizes (<128 KiB, >8 MiB, max < initial) */
	hc.chunk_size = 64U << 10;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapCreate, &hc, sizeof(hc)), kIOReturnBadArgument);
	hc.chunk_size = 16U << 20;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapCreate, &hc, sizeof(hc)), kIOReturnBadArgument);
	hc.chunk_size = 256U << 10;
	hc.max_chunks = 1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapCreate, &hc, sizeof(hc)), kIOReturnBadArgument);

	/* Destroy VM while group & heap still hold refs -> VM stays alive until both destroyed */
	struct drm_panthor_vm_destroy vd = { vc.id, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmDestroy, &vd, sizeof(vd)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_vms, 1U);

	struct drm_panthor_tiler_heap_destroy hd = { heap_h, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapDestroy, &hd, sizeof(hd)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_heaps, 0U);
	CHECK_EQ_U64(ctx.live_vms, 1U); /* still held by group */

	struct drm_panthor_group_destroy gd = { grp_h, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupDestroy, &gd, sizeof(gd)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_groups, 0U);
	CHECK_EQ_U64(ctx.live_vms, 0U); /* VM released once last group destroyed! */

	panthor_host_client_destroy(c);
}

/* =========================================================================
 * Test 9: Full clientClose() Teardown Stress (Zero Leaks Under LSan)
 * ========================================================================= */
static void
test_full_client_close_teardown_zero_leaks(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	struct panthor_host_client *c = panthor_host_client_create(&ops);

	/* Register 2 IOSurfaces */
	uint8_t px[16384];
	memset(px, 0x33, sizeof(px));
	for (uint32_t sid = 100; sid < 102; sid++) {
		struct panthor_host_surface_desc sd;
		memset(&sd, 0, sizeof(sd));
		sd.sid = sid;
		sd.alloc_size = sizeof(px);
		sd.bytes_per_row = 256;
		sd.width = 64;
		sd.height = 64;
		sd.pixel_format = 0x42475241U;
		sd.plane_count = 1;
		sd.pixels = px;
		CHECK_EQ_I32(panthor_host_surface_register(&sd), kIOReturnSuccess);
	}

	/* Create 4 VMs */
	uint32_t vms[4];
	for (int i = 0; i < 4; i++) {
		struct drm_panthor_vm_create vc = { 0, 0, 0 };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc, sizeof(vc)), kIOReturnSuccess);
		vms[i] = vc.id;
	}

	/* Create 10 BOs + 2 imported IOSurfaces, bind them into VMs, close 2 while mapped */
	uint32_t bos[12];
	for (int i = 0; i < 10; i++) {
		struct drm_panthor_bo_create bc = { 32768ULL, (i & 1) ? (uint32_t)DRM_PANTHOR_BO_WB_MMAP : 0U, 0, 0, 0 };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnSuccess);
		bos[i] = bc.handle;
	}
	for (int i = 0; i < 2; i++) {
		struct hakios_drm_surface sr;
		memset(&sr, 0, sizeof(sr));
		sr.surface = 100U + (uint32_t)i;
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosSurface, &sr, sizeof(sr)), kIOReturnSuccess);
		bos[10 + i] = sr.handle;
	}

	for (int i = 0; i < 12; i++) {
		struct drm_panthor_vm_bind_op bop;
		memset(&bop, 0, sizeof(bop));
		bop.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
		bop.bo_handle = bos[i];
		bop.va = 0x100000ULL + (uint64_t)i * 0x20000ULL;
		bop.size = 16384ULL;
		struct drm_panthor_vm_bind vb = { vms[i % 4], 0, { sizeof(bop), 1, (uint64_t)(uintptr_t)&bop } };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);
	}
	/* Close 2 BOs while still bound -> exercises deferred release during clientClose */
	for (int i = 0; i < 2; i++) {
		struct drm_gem_close gc = { bos[i], 0 };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gc, sizeof(gc)), kIOReturnSuccess);
	}

	/* Create 3 Groups & 4 Tiler Heaps */
	struct drm_panthor_queue_create qc = { 8, { 0, 0, 0 }, 16384 };
	for (int i = 0; i < 3; i++) {
		struct drm_panthor_group_create gc;
		memset(&gc, 0, sizeof(gc));
		gc.queues = { sizeof(qc), 1, (uint64_t)(uintptr_t)&qc };
		gc.max_compute_cores = 6;
		gc.max_fragment_cores = 6;
		gc.max_tiler_cores = 1;
		gc.compute_core_mask = MTK_PANTHOR_DEGAS_SHADER_PRESENT;
		gc.fragment_core_mask = MTK_PANTHOR_DEGAS_SHADER_PRESENT;
		gc.tiler_core_mask = MTK_PANTHOR_DEGAS_TILER_PRESENT;
		gc.vm_id = vms[i];
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupCreate, &gc, sizeof(gc)), kIOReturnSuccess);
	}
	for (int i = 0; i < 4; i++) {
		struct drm_panthor_tiler_heap_create hc = { vms[i], 1, 128U << 10, 4, 2, 0, 0, 0 };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelTilerHeapCreate, &hc, sizeof(hc)), kIOReturnSuccess);
	}

	/* Create 16 Syncobjs & map FLUSH_ID page */
	for (int i = 0; i < 16; i++) {
		struct drm_syncobj_create sc = { 0, 0 };
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjCreate, &sc, sizeof(sc)), kIOReturnSuccess);
	}
	uint32_t opts = 0;
	struct panthor_host_mem_desc *flush_mem = NULL;
	CHECK_EQ_I32(panthor_host_client_map_memory(c, HAKIOS_PANTHOR_FLUSH_ID_TYPE, &opts, &flush_mem),
	    kIOReturnSuccess);

	/* Drop everything via clientClose() without manual destroys! */
	CHECK_EQ_I32(panthor_host_client_close(c), kIOReturnSuccess);

	/* Release user mapping ref of FLUSH_ID */
	panthor_host_mem_release(flush_mem);

	struct panthor_host_client_stats stats;
	panthor_host_client_stats(c, &stats);
	CHECK(stats.closed);
	CHECK_EQ_U64(stats.live_bos, 0U);
	CHECK_EQ_U64(stats.live_vms, 0U);
	CHECK_EQ_U64(stats.live_groups, 0U);
	CHECK_EQ_U64(stats.live_heaps, 0U);
	CHECK_EQ_U64(stats.live_syncobjs, 0U);
	CHECK_EQ_U64(stats.live_mem_descs, 0U);
	CHECK_EQ_U64(stats.live_surface_holds, 0U);
	CHECK(!stats.flush_id_cached);

	CHECK_EQ_U64(ctx.live_bos, 0U);
	CHECK_EQ_U64(ctx.live_vms, 0U);
	CHECK_EQ_U64(ctx.live_groups, 0U);
	CHECK_EQ_U64(ctx.live_heaps, 0U);

	/* Calls after close must fail with kIOReturnNotOpen */
	struct drm_panthor_vm_create vc = { 0, 0, 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc, sizeof(vc)), kIOReturnNotOpen);

	panthor_host_client_destroy(c);
}

static int
mock_wait_seq_run8d(void *ctx, uint64_t seq, int64_t timeout_ns)
{
	uint64_t *done = static_cast<uint64_t *>(ctx);
	(void)timeout_ns;
	return (*done >= seq) ? MTK_PANTHOR_OK : MTK_PANTHOR_ERR_TIMEDOUT;
}

static void
test_run8d_hakios_panthor_wait_seq(void)
{
	panthor_host_reset_globals();
	CHECK(!HakiosPanthorReady());
	CHECK(HakiosPanthorWaitSeq(1ULL, 5ULL));

	uint64_t completed = 5ULL;
	struct mtk_panthor_backend_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.ctx = &completed;
	ops.wait_seq = mock_wait_seq_run8d;
	HakiosPanthorStart(&ops);
	CHECK(HakiosPanthorReady());
	CHECK(HakiosPanthorWaitSeq(0ULL, 0ULL));
	CHECK(HakiosPanthorWaitSeq(5ULL, 100ULL));
	CHECK(!HakiosPanthorWaitSeq(6ULL, 10ULL));
	completed = 6ULL;
	CHECK(HakiosPanthorWaitSeq(6ULL, 10ULL));
	HakiosPanthorStop();
	CHECK(!HakiosPanthorReady());
	CHECK(HakiosPanthorWaitSeq(99ULL, 10ULL));
}


static void
test_run10c_async_vmb_batch_flush_and_wb_sync(void)
{
	panthor_host_reset_globals();
	struct mock_backend_ctx ctx;
	struct mtk_panthor_backend_ops ops = make_mock_ops(&ctx);
	ops.flags = MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH;
	ctx.use_seq_gate = true;
	ctx.completed_seq = 0;
	ctx.auto_complete_on_blocking_wait = false;

	HakiosPanthorStart(&ops);
	struct panthor_host_client *c = panthor_host_client_create(&ops);
	CHECK(c != NULL);

	/* 1. Create VM + Group + 4 BOs */
	struct drm_panthor_vm_create vc;
	memset(&vc, 0, sizeof(vc));
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmCreate, &vc, sizeof(vc)), kIOReturnSuccess);

	struct drm_panthor_queue_create q = {};
	q.priority = 1;
	q.ringbuf_size = 4096;
	struct drm_panthor_group_create gc;
	memset(&gc, 0, sizeof(gc));
	gc.queues.array = (uint64_t)(uintptr_t)&q;
	gc.queues.count = 1;
	gc.queues.stride = sizeof(q);
	gc.vm_id = vc.id;
	gc.max_compute_cores = 6;
	gc.max_fragment_cores = 6;
	gc.max_tiler_cores = 1;
	gc.priority = 1;
	gc.compute_core_mask = 0x3f;
	gc.fragment_core_mask = 0x3f;
	gc.tiler_core_mask = 0x1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupCreate, &gc, sizeof(gc)), kIOReturnSuccess);

	uint32_t bo_handles[4] = {0};
	for (int i = 0; i < 4; i++) {
		struct drm_panthor_bo_create bc = {};
		bc.size = 4096;
		bc.flags = DRM_PANTHOR_BO_WB_MMAP;
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoCreate, &bc, sizeof(bc)), kIOReturnSuccess);
		bo_handles[i] = bc.handle;
		struct drm_panthor_bo_mmap_offset mo = {};
		mo.handle = bc.handle;
		CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoMmapOffset, &mo, sizeof(mo)), kIOReturnSuccess);
		uint32_t mopts = 0;
		struct panthor_host_mem_desc *mmem = NULL;
		CHECK_EQ_I32(panthor_host_client_map_memory(c, bo_handles[i], &mopts, &mmem), kIOReturnSuccess);
		CHECK(mmem != NULL && mmem->length >= 4096ULL);
		panthor_host_mem_release(mmem);
	}

	/* 2. Multi-op VM_BIND batch MMU flush coalescing: 3 MAP ops -> 1 FLUSH_RANGE */
	struct drm_panthor_vm_bind_op bops[3];
	memset(bops, 0, sizeof(bops));
	for (int i = 0; i < 3; i++) {
		bops[i].flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
		bops[i].bo_handle = bo_handles[i];
		bops[i].bo_offset = 0;
		bops[i].va = 0x100000ULL + (uint64_t)i * 0x10000ULL;
		bops[i].size = 4096;
	}
	struct drm_panthor_vm_bind vb = {};
	vb.vm_id = vc.id;
	vb.flags = 0;
	vb.ops.array = (uint64_t)(uintptr_t)bops;
	vb.ops.count = 3;
	vb.ops.stride = sizeof(bops[0]);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vb, sizeof(vb)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.vm_bind_map_calls, 3U);
	CHECK_EQ_U64(ctx.vm_bind_no_flush_map_calls, 3U);
	CHECK_EQ_U64(ctx.vm_bind_flush_calls, 1U);
	CHECK_EQ_U64(ctx.last_flush_va, 0x100000ULL);
	CHECK_EQ_U64(ctx.last_flush_size, 0x21000ULL);

	/* 3. WB_MMAP targeted sync: GROUP_SUBMIT & 0x7d must NOT unconditionally flush all 4 WB BOs */
	panthor_host_dcache_flush_reset();
	struct drm_panthor_queue_submit qs = {};
	qs.queue_index = 0;
	qs.stream_size = 64;
	qs.stream_addr = 0x100000ULL;
	struct drm_panthor_group_submit gs = {};
	gs.group_handle = gc.group_handle;
	gs.queue_submits.array = (uint64_t)(uintptr_t)&qs;
	gs.queue_submits.count = 1;
	gs.queue_submits.stride = sizeof(qs);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnSuccess);
	/* seq_counter is now 10, completed_seq is still 0 (GPU in flight!) */
	CHECK_EQ_U64(ctx.seq_counter, 10ULL);
	uint64_t fcalls = 0, fbytes = 0;
	panthor_host_dcache_flush_stats(&fcalls, &fbytes);
	CHECK_EQ_U64(fcalls, 0ULL); /* GROUP_SUBMIT did 0 unconditional WB flushes! */

	/* Mark seq 10 complete temporarily to test 0x7d with wb_gpu_written_count == 0 */
	ctx.completed_seq = 10ULL;
	uint64_t wait_args[2] = { 10ULL, 1000000ULL };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, wait_args, sizeof(wait_args)), kIOReturnSuccess);
	panthor_host_dcache_flush_stats(&fcalls, &fbytes);
	CHECK_EQ_U64(fcalls, 0ULL); /* 0x7d did 0 flushes when wb_gpu_written_count == 0! */

	/* CLEAN sync on bo0 must NOT mark wb_gpu_written */
	struct drm_panthor_bo_sync_op sop_clean = {};
	sop_clean.handle = bo_handles[0];
	sop_clean.type = DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH;
	sop_clean.offset = 0;
	sop_clean.size = 4096;
	struct drm_panthor_bo_sync bsync = {};
	bsync.ops.array = (uint64_t)(uintptr_t)&sop_clean;
	bsync.ops.count = 1;
	bsync.ops.stride = sizeof(sop_clean);
	uint32_t bs_before = ctx.bo_sync_calls;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoSync, &bsync, sizeof(bsync)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.bo_sync_calls, bs_before + 1U);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, wait_args, sizeof(wait_args)), kIOReturnSuccess);
	panthor_host_dcache_flush_stats(&fcalls, &fbytes);
	CHECK_EQ_U64(fcalls, 0ULL); /* CLEAN did not dirty wb_gpu_written -> 0x7d skips flush! */

	/* FLUSH_AND_INVALIDATE on bo1 MUST mark ONLY bo1 -> next 0x7d flushes ONLY bo1 (+1), then resets */
	struct drm_panthor_bo_sync_op sop_fi = {};
	sop_fi.handle = bo_handles[1];
	sop_fi.type = DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE;
	sop_fi.offset = 0;
	sop_fi.size = 4096;
	bsync.ops.array = (uint64_t)(uintptr_t)&sop_fi;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelBoSync, &bsync, sizeof(bsync)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.bo_sync_calls, bs_before + 2U);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, wait_args, sizeof(wait_args)), kIOReturnSuccess);
	panthor_host_dcache_flush_stats(&fcalls, &fbytes);
	CHECK_EQ_U64(fcalls, 1ULL); /* flushed ONLY bo1, not bo0/bo2/bo3! */
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelHakiosWait, wait_args, sizeof(wait_args)), kIOReturnSuccess);
	panthor_host_dcache_flush_stats(&fcalls, &fbytes);
	CHECK_EQ_U64(fcalls, 1ULL); /* cleared after 0x7d! */

	/* 4. True async VM_BIND(UNMAP) while GPU seq 20 is in flight */
	gs.pad = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.seq_counter, 20ULL); /* completed_seq is still 10 < 20 */

	/* Create timeline syncobj for async VM_BIND SIGNAL */
	struct drm_syncobj_create sc = {};
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjCreate, &sc, sizeof(sc)), kIOReturnSuccess);

	struct drm_panthor_sync_op sigop = {};
	sigop.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
	sigop.handle = sc.handle;
	sigop.timeline_value = 1ULL;

	struct drm_panthor_vm_bind_op u0 = {};
	u0.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
	u0.va = 0x100000ULL;
	u0.size = 4096;
	u0.syncs.array = (uint64_t)(uintptr_t)&sigop;
	u0.syncs.count = 1;
	u0.syncs.stride = sizeof(sigop);

	struct drm_panthor_vm_bind vba = {};
	vba.vm_id = vc.id;
	vba.flags = DRM_PANTHOR_VM_BIND_ASYNC;
	vba.ops.array = (uint64_t)(uintptr_t)&u0;
	vba.ops.count = 1;
	vba.ops.stride = sizeof(u0);

	uint32_t block_before = ctx.blocking_wait_calls;
	uint32_t unmap_before = ctx.vm_bind_unmap_calls;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vba, sizeof(vba)), kIOReturnSuccess);
	/* Must NOT block waiting for GPU, and backend unmap must be deferred until seq 20 completes! */
	CHECK_EQ_U64(ctx.blocking_wait_calls, block_before);
	CHECK_EQ_U64(ctx.vm_bind_unmap_calls, unmap_before);

	/* Close bo0 handle now: BO must stay alive (deferred unmap holds BO ref!) */
	struct drm_gem_close gcl = { bo_handles[0], 0 };
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gcl, sizeof(gcl)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 4U); /* bo0 NOT freed yet while seq 20 in flight! */

	/* Timeline syncobj must NOT be signaled yet */
	uint32_t qh = sc.handle;
	uint64_t qpt = 999ULL;
	struct drm_syncobj_timeline_array qa = {};
	qa.handles = (uint64_t)(uintptr_t)&qh;
	qa.points = (uint64_t)(uintptr_t)&qpt;
	qa.count_handles = 1;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjQuery, &qa, sizeof(qa)), kIOReturnSuccess);
	CHECK_EQ_U64(qpt, 0ULL);

	/* 5. Conflicting MAP at 0x100000 MUST drain ONLY that deferred unmap, free bo0, and map bo3 */
	ctx.auto_complete_on_blocking_wait = true;
	struct drm_panthor_vm_bind_op m3 = {};
	m3.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP;
	m3.bo_handle = bo_handles[3];
	m3.va = 0x100000ULL;
	m3.size = 4096;
	struct drm_panthor_vm_bind vbm = {};
	vbm.vm_id = vc.id;
	vbm.flags = 0;
	vbm.ops.array = (uint64_t)(uintptr_t)&m3;
	vbm.ops.count = 1;
	vbm.ops.stride = sizeof(m3);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vbm, sizeof(vbm)), kIOReturnSuccess);
	CHECK(ctx.blocking_wait_calls > block_before);
	CHECK_EQ_U64(ctx.last_waited_seq, 20ULL);
	CHECK_EQ_U64(ctx.vm_bind_unmap_calls, unmap_before + 1U);
	CHECK_EQ_U64(ctx.live_bos, 3U); /* bo0 freed upon overlap drain! */

	/* 6. Trigger HakiosPanthorOnSeqComplete(20, 0) -> async VM_BIND timeline signal must fire! */
	HakiosPanthorOnSeqComplete(20ULL, 0);
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelSyncobjQuery, &qa, sizeof(qa)), kIOReturnSuccess);
	CHECK_EQ_U64(qpt, 1ULL);

	/* 7. Second async UNMAP (va 0x110000, bo1) reaped cleanly when seq 30 completes */
	ctx.auto_complete_on_blocking_wait = false;
	gs.pad = 0;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGroupSubmit, &gs, sizeof(gs)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.seq_counter, 30ULL); /* completed_seq is 20 < 30 */

	struct drm_panthor_vm_bind_op u1 = {};
	u1.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
	u1.va = 0x110000ULL;
	u1.size = 4096;
	vba.ops.array = (uint64_t)(uintptr_t)&u1;
	vba.ops.count = 1;
	uint32_t unmap_before2 = ctx.vm_bind_unmap_calls;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vba, sizeof(vba)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.vm_bind_unmap_calls, unmap_before2);
	gcl.handle = bo_handles[1];
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelGemClose, &gcl, sizeof(gcl)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 3U); /* bo1 held by deferred unmap */

	/* Advance completed_seq=30 & call VM_BIND(0 ops or next unmap) -> opportunistic reap frees bo1! */
	ctx.completed_seq = 30ULL;
	HakiosPanthorOnSeqComplete(30ULL, 0);
	struct drm_panthor_vm_bind_op u2 = {};
	u2.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP;
	u2.va = 0x120000ULL;
	u2.size = 4096;
	vba.ops.array = (uint64_t)(uintptr_t)&u2;
	CHECK_EQ_I32(panthor_host_client_call(c, kPanthorSelVmBind, &vba, sizeof(vba)), kIOReturnSuccess);
	CHECK_EQ_U64(ctx.live_bos, 2U); /* bo1 reaped & freed! */

	/* Full teardown with zero leaks */
	panthor_host_client_close(c);
	panthor_host_client_destroy(c);
	CHECK_EQ_U64(ctx.live_bos, 0U);
	CHECK_EQ_U64(ctx.live_vms, 0U);
	CHECK_EQ_U64(ctx.live_groups, 0U);
	CHECK_EQ_U64(ctx.live_heaps, 0U);
	HakiosPanthorStop();
}

int
main(void)
{
	test_abi_lock_against_mesa();
	test_dev_query_and_mmio_offset();
	test_bo_lifecycle_and_oom();
	test_flush_id_ro_mapping_guard();
	test_iosurface_import_and_display_sync();
	test_vm_bind_unmap_and_deferred_bo_release();
	test_syncobj_timeline_and_concurrency();
	test_groups_and_tiler_heaps();
	test_full_client_close_teardown_zero_leaks();
	test_run8d_hakios_panthor_wait_seq();
	test_run10c_async_vmb_batch_flush_and_wb_sync();

	if (gTestsFailed != 0) {
		fprintf(stderr, "BOARD_PANTHOR HOST UNIT TESTS FAILED: %d passed, %d failed\n",
		    gTestsPassed, gTestsFailed);
		return 1;
	}
	printf("ALL BOARD_PANTHOR HOST UNIT TESTS PASSED: %d/%d\n", gTestsPassed, gTestsPassed);
	return 0;
}
