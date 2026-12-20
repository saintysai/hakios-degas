/* SPDX-License-Identifier: MIT */
/*
 * HakiOS-degas Panthor CSF UAPI Contract (ABI-locked to Mesa hakios-drm & panthor_drm.h)
 *
 * Authoritative userland references:
 *   - work/degas-mali-mesa-02/mesa-26.2.5/src/hakios-drm/xf86drm.h
 *   - work/degas-mali-mesa-02/mesa-26.2.5/src/hakios-drm/hakios_drm.c
 *   - work/degas-mali-mesa-02/mesa-26.2.5/include/drm-uapi/drm.h
 *   - work/degas-mali-mesa-02/mesa-26.2.5/include/drm-uapi/panthor_drm.h
 */
#ifndef _HAKIOS_MTK_PANTHOR_UAPI_H_
#define _HAKIOS_MTK_PANTHOR_UAPI_H_

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#if defined(__cplusplus)
#define MTK_PANTHOR_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define MTK_PANTHOR_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* =========================================================================
 * IOKit Service, UserClient & Special Memory Type Contract
 * Must match hakios_drm.c verbatim!
 * ========================================================================= */
#define HAKIOS_PANTHOR_SERVICE_NAME          "HakiosPanthor"
#define HAKIOS_PANTHOR_USERCLIENT_CLASS      "HakiosPanthorUserClient"

/* clientMemoryForType() magic type for read-only CSF_GPU_LATEST_FLUSH_ID page */
#define HAKIOS_PANTHOR_FLUSH_ID_TYPE         0xfffffffeU

/* hakios_drm_surface.handle sentinel: describe only (no BO allocation) */
#define HAKIOS_PANTHOR_GPU_DESCRIBE          0xffffffffU

/* hakios_surface_seq.seq sentinel: draw in flight, not yet submitted */
#define HAKIOS_PANTHOR_SEQ_PENDING           (~0ULL)

/* Standard DRM command base (low byte of Linux DRM_IOWR ioctl numbers) */
#define DRM_PANTHOR_COMMAND_BASE             0x40U

/* User MMIO offsets matching panthor_drm.h */
#define DRM_PANTHOR_USER_MMIO_OFFSET_32BIT   (1ULL << 43)
#define DRM_PANTHOR_USER_MMIO_OFFSET_64BIT   (1ULL << 56)
#define DRM_PANTHOR_USER_MMIO_OFFSET         (sizeof(unsigned long) < 8 ? \
                                              DRM_PANTHOR_USER_MMIO_OFFSET_32BIT : \
                                              DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)
#define DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET (DRM_PANTHOR_USER_MMIO_OFFSET | 0ULL)

/* =========================================================================
 * Panthor DRM Command IDs (relative to DRM_COMMAND_BASE = 0x40)
 * ========================================================================= */
enum drm_panthor_ioctl_id {
	DRM_PANTHOR_DEV_QUERY = 0,
	DRM_PANTHOR_VM_CREATE,
	DRM_PANTHOR_VM_DESTROY,
	DRM_PANTHOR_VM_BIND,
	DRM_PANTHOR_VM_GET_STATE,
	DRM_PANTHOR_BO_CREATE,
	DRM_PANTHOR_BO_MMAP_OFFSET,
	DRM_PANTHOR_GROUP_CREATE,
	DRM_PANTHOR_GROUP_DESTROY,
	DRM_PANTHOR_GROUP_SUBMIT,
	DRM_PANTHOR_GROUP_GET_STATE,
	DRM_PANTHOR_TILER_HEAP_CREATE,
	DRM_PANTHOR_TILER_HEAP_DESTROY,
	DRM_PANTHOR_BO_SET_LABEL,
	DRM_PANTHOR_SET_USER_MMIO_OFFSET,
	DRM_PANTHOR_BO_SYNC,
	DRM_PANTHOR_BO_QUERY_INFO,
};

/* =========================================================================
 * Exact IOKit External Method Selectors (request & 0xff)
 * Matches hakios_drm.c, drm.h, and panthor_drm.h byte-for-byte.
 * ========================================================================= */
enum hakios_panthor_selector {
	/* DRM core GEM close */
	kPanthorSelGemClose            = 0x09U,

	/* Panthor CSF IOCTLs (DRM_COMMAND_BASE + DRM_PANTHOR_*) */
	kPanthorSelDevQuery            = 0x40U,
	kPanthorSelVmCreate            = 0x41U,
	kPanthorSelVmDestroy           = 0x42U,
	kPanthorSelVmBind              = 0x43U,
	kPanthorSelVmGetState          = 0x44U,
	kPanthorSelBoCreate            = 0x45U,
	kPanthorSelBoMmapOffset        = 0x46U,
	kPanthorSelGroupCreate         = 0x47U,
	kPanthorSelGroupDestroy        = 0x48U,
	kPanthorSelGroupSubmit         = 0x49U,
	kPanthorSelGroupGetState       = 0x4aU,
	kPanthorSelTilerHeapCreate     = 0x4bU,
	kPanthorSelTilerHeapDestroy    = 0x4cU,
	kPanthorSelBoSetLabel          = 0x4dU,
	kPanthorSelSetUserMmioOffset   = 0x4eU,
	kPanthorSelBoSync              = 0x4fU,
	kPanthorSelBoQueryInfo         = 0x50U,

	/* HakiOS compact kernel syncobj selectors (0x70..0x78) */
	kPanthorSelSyncobjCreate       = 0x70U,
	kPanthorSelSyncobjDestroy      = 0x71U,
	kPanthorSelSyncobjWait         = 0x72U,
	kPanthorSelSyncobjTimelineWait = 0x73U,
	kPanthorSelSyncobjReset        = 0x74U,
	kPanthorSelSyncobjSignal       = 0x75U,
	kPanthorSelSyncobjTimelineSig  = 0x76U,
	kPanthorSelSyncobjQuery        = 0x77U,
	kPanthorSelSyncobjTransfer     = 0x78U,

	/* HakiOS display / surface / sequence selectors (hakios_drm.c verbatim) */
	kPanthorSelHakiosSurfaceSeq    = 0x7cU,
	kPanthorSelHakiosWait          = 0x7dU,
	kPanthorSelHakiosSurface       = 0x7eU,
	kPanthorSelHakiosShow          = 0x7fU,

	/* Standard Linux DRM syncobj ioctl low-byte selectors (drm.h verbatim) */
	kPanthorSelDrmSyncobjCreate       = 0xbfU,
	kPanthorSelDrmSyncobjDestroy      = 0xc0U,
	kPanthorSelDrmSyncobjWait         = 0xc3U,
	kPanthorSelDrmSyncobjReset        = 0xc4U,
	kPanthorSelDrmSyncobjSignal       = 0xc5U,
	kPanthorSelDrmSyncobjTimelineWait = 0xcaU,
	kPanthorSelDrmSyncobjQuery        = 0xcbU,
	kPanthorSelDrmSyncobjTransfer     = 0xccU,
	kPanthorSelDrmSyncobjTimelineSig  = 0xcdU,
};

/* =========================================================================
 * DRM Core & Syncobj Structures (exact match to drm-uapi/drm.h)
 * ========================================================================= */
struct drm_gem_close {
	uint32_t handle;
	uint32_t pad;
};

#define DRM_SYNCOBJ_CREATE_SIGNALED                (1U << 0)
struct drm_syncobj_create {
	uint32_t handle;
	uint32_t flags;
};

struct drm_syncobj_destroy {
	uint32_t handle;
	uint32_t pad;
};

struct drm_syncobj_array {
	uint64_t handles;
	uint32_t count_handles;
	uint32_t pad;
};

#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL            (1U << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT     (1U << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE      (1U << 2)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE       (1U << 3)

struct drm_syncobj_wait {
	uint64_t handles;
	int64_t  timeout_nsec;
	uint32_t count_handles;
	uint32_t flags;
	uint32_t first_signaled;
	uint32_t pad;
	uint64_t deadline_nsec;
};

struct drm_syncobj_timeline_wait {
	uint64_t handles;
	uint64_t points;
	int64_t  timeout_nsec;
	uint32_t count_handles;
	uint32_t flags;
	uint32_t first_signaled;
	uint32_t pad;
	uint64_t deadline_nsec;
};

#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED     (1U << 0)
struct drm_syncobj_timeline_array {
	uint64_t handles;
	uint64_t points;
	uint32_t count_handles;
	uint32_t flags;
};

struct drm_syncobj_transfer {
	uint32_t src_handle;
	uint32_t dst_handle;
	uint64_t src_point;
	uint64_t dst_point;
	uint32_t flags;
	uint32_t pad;
};

/* =========================================================================
 * Panthor CSF UAPI Structures (exact match to drm-uapi/panthor_drm.h)
 * ========================================================================= */
struct drm_panthor_obj_array {
	uint32_t stride;
	uint32_t count;
	uint64_t array;
};

#define DRM_PANTHOR_OBJ_ARRAY(cnt, ptr) \
	{ .stride = (uint32_t)sizeof((ptr)[0]), .count = (cnt), .array = (uint64_t)(uintptr_t)(ptr) }

enum drm_panthor_sync_op_flags {
	DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK             = 0xff,
	DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ          = 0,
	DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ = 1,
	DRM_PANTHOR_SYNC_OP_WAIT                         = 0 << 31,
	DRM_PANTHOR_SYNC_OP_SIGNAL                       = (int)(1U << 31),
};

struct drm_panthor_sync_op {
	uint32_t flags;
	uint32_t handle;
	uint64_t timeline_value;
};

enum drm_panthor_dev_query_type {
	DRM_PANTHOR_DEV_QUERY_GPU_INFO              = 0,
	DRM_PANTHOR_DEV_QUERY_CSIF_INFO             = 1,
	DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO        = 2,
	DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO = 3,
	DRM_PANTHOR_DEV_QUERY_MMU_INFO              = 4,
};

enum drm_panthor_gpu_coherency {
	DRM_PANTHOR_GPU_COHERENCY_ACE_LITE = 0,
	DRM_PANTHOR_GPU_COHERENCY_ACE      = 1,
	DRM_PANTHOR_GPU_COHERENCY_NONE     = 31,
};

struct drm_panthor_gpu_info {
	uint32_t gpu_id;
#define DRM_PANTHOR_ARCH_MAJOR(x)         ((x) >> 28)
#define DRM_PANTHOR_ARCH_MINOR(x)         (((x) >> 24) & 0xfU)
#define DRM_PANTHOR_ARCH_REV(x)           (((x) >> 20) & 0xfU)
#define DRM_PANTHOR_PRODUCT_MAJOR(x)      (((x) >> 16) & 0xfU)
#define DRM_PANTHOR_VERSION_MAJOR(x)      (((x) >> 12) & 0xfU)
#define DRM_PANTHOR_VERSION_MINOR(x)      (((x) >> 4) & 0xffU)
#define DRM_PANTHOR_VERSION_STATUS(x)     ((x) & 0xfU)
	uint32_t gpu_rev;
	uint32_t csf_id;
#define DRM_PANTHOR_CSHW_MAJOR(x)         (((x) >> 26) & 0x3fU)
#define DRM_PANTHOR_CSHW_MINOR(x)         (((x) >> 20) & 0x3fU)
#define DRM_PANTHOR_CSHW_REV(x)           (((x) >> 16) & 0xfU)
#define DRM_PANTHOR_MCU_MAJOR(x)          (((x) >> 10) & 0x3fU)
#define DRM_PANTHOR_MCU_MINOR(x)          (((x) >> 4) & 0x3fU)
#define DRM_PANTHOR_MCU_REV(x)            ((x) & 0xfU)
	uint32_t l2_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
#define DRM_PANTHOR_MMU_VA_BITS(x)        ((x) & 0xffU)
	uint32_t thread_features;
	uint32_t max_threads;
	uint32_t thread_max_workgroup_size;
	uint32_t thread_max_barrier_size;
	uint32_t coherency_features;
	uint32_t texture_features[4];
	uint32_t as_present;
	uint32_t selected_coherency;
	uint64_t shader_present;
	uint64_t l2_present;
	uint64_t tiler_present;
	uint32_t core_features;
	uint32_t pad;
	uint64_t gpu_features;
};

struct drm_panthor_csif_info {
	uint32_t csg_slot_count;
	uint32_t cs_slot_count;
	uint32_t cs_reg_count;
	uint32_t scoreboard_slot_count;
	uint32_t unpreserved_cs_reg_count;
	uint32_t pad;
};

enum drm_panthor_timestamp_info_flags {
	DRM_PANTHOR_TIMESTAMP_GPU               = 1 << 0,
	DRM_PANTHOR_TIMESTAMP_CPU_NONE          = 0 << 1,
	DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC     = 1 << 1,
	DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC_RAW = 2 << 1,
	DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK     = 7 << 1,
	DRM_PANTHOR_TIMESTAMP_GPU_OFFSET        = 1 << 4,
	DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT   = 1 << 5,
	DRM_PANTHOR_TIMESTAMP_FREQ              = 1 << 6,
	DRM_PANTHOR_TIMESTAMP_DURATION          = 1 << 7,
};

struct drm_panthor_timestamp_info {
	uint64_t timestamp_frequency;
	uint64_t current_timestamp;
	uint64_t timestamp_offset;
	uint32_t flags;
	uint32_t duration_nsec;
	uint64_t cycle_count;
	uint64_t cpu_timestamp_sec;
	uint64_t cpu_timestamp_nsec;
};

struct drm_panthor_mmu_info {
	uint64_t page_size_bitmap;
};

struct drm_panthor_group_priorities_info {
	uint8_t allowed_mask;
	uint8_t pad[3];
};

struct drm_panthor_dev_query {
	uint32_t type;
	uint32_t size;
	uint64_t pointer;
};

struct drm_panthor_vm_create {
	uint32_t flags;
	uint32_t id;
	uint64_t user_va_range;
};

struct drm_panthor_vm_destroy {
	uint32_t id;
	uint32_t pad;
};

enum drm_panthor_vm_bind_op_flags {
	DRM_PANTHOR_VM_BIND_OP_MAP_READONLY    = 1 << 0,
	DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC      = 1 << 1,
	DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED    = 1 << 2,
	DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE      = 1 << 3,
	DRM_PANTHOR_VM_BIND_OP_TYPE_MASK       = (int)(0xfU << 28),
	DRM_PANTHOR_VM_BIND_OP_TYPE_MAP        = 0 << 28,
	DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP      = 1 << 28,
	DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY  = 2 << 28,
};

struct drm_panthor_vm_bind_op {
	uint32_t flags;
	uint32_t bo_handle;
	uint64_t bo_offset;
	uint64_t va;
	uint64_t size;
	struct drm_panthor_obj_array syncs;
};

enum drm_panthor_vm_bind_flags {
	DRM_PANTHOR_VM_BIND_ASYNC = 1 << 0,
};

struct drm_panthor_vm_bind {
	uint32_t vm_id;
	uint32_t flags;
	struct drm_panthor_obj_array ops;
};

enum drm_panthor_vm_state {
	DRM_PANTHOR_VM_STATE_USABLE   = 0,
	DRM_PANTHOR_VM_STATE_UNUSABLE = 1,
};

struct drm_panthor_vm_get_state {
	uint32_t vm_id;
	uint32_t state;
};

enum drm_panthor_bo_flags {
	DRM_PANTHOR_BO_NO_MMAP = (1 << 0),
	DRM_PANTHOR_BO_WB_MMAP = (1 << 1),
};

struct drm_panthor_bo_create {
	uint64_t size;
	uint32_t flags;
	uint32_t exclusive_vm_id;
	uint32_t handle;
	uint32_t pad;
};

struct drm_panthor_bo_mmap_offset {
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;
};

struct drm_panthor_queue_create {
	uint8_t  priority;
	uint8_t  pad[3];
	uint32_t ringbuf_size;
};

enum drm_panthor_group_priority {
	PANTHOR_GROUP_PRIORITY_LOW      = 0,
	PANTHOR_GROUP_PRIORITY_MEDIUM   = 1,
	PANTHOR_GROUP_PRIORITY_HIGH     = 2,
	PANTHOR_GROUP_PRIORITY_REALTIME = 3,
};

struct drm_panthor_group_create {
	struct drm_panthor_obj_array queues;
	uint8_t  max_compute_cores;
	uint8_t  max_fragment_cores;
	uint8_t  max_tiler_cores;
	uint8_t  priority;
	uint32_t pad;
	uint64_t compute_core_mask;
	uint64_t fragment_core_mask;
	uint64_t tiler_core_mask;
	uint32_t vm_id;
	uint32_t group_handle;
};

struct drm_panthor_group_destroy {
	uint32_t group_handle;
	uint32_t pad;
};

struct drm_panthor_queue_submit {
	uint32_t queue_index;
	uint32_t stream_size;
	uint64_t stream_addr;
	uint32_t latest_flush;
	uint32_t pad;
	struct drm_panthor_obj_array syncs;
};

struct drm_panthor_group_submit {
	uint32_t group_handle;
	uint32_t pad;
	struct drm_panthor_obj_array queue_submits;
};

enum drm_panthor_group_state_flags {
	DRM_PANTHOR_GROUP_STATE_TIMEDOUT    = 1 << 0,
	DRM_PANTHOR_GROUP_STATE_FATAL_FAULT = 1 << 1,
	DRM_PANTHOR_GROUP_STATE_INNOCENT    = 1 << 2,
};

struct drm_panthor_group_get_state {
	uint32_t group_handle;
	uint32_t state;
	uint32_t fatal_queues;
	uint32_t pad;
};

struct drm_panthor_tiler_heap_create {
	uint32_t vm_id;
	uint32_t initial_chunk_count;
	uint32_t chunk_size;
	uint32_t max_chunks;
	uint32_t target_in_flight;
	uint32_t handle;
	uint64_t tiler_heap_ctx_gpu_va;
	uint64_t first_heap_chunk_gpu_va;
};

struct drm_panthor_tiler_heap_destroy {
	uint32_t handle;
	uint32_t pad;
};

struct drm_panthor_bo_set_label {
	uint32_t handle;
	uint32_t pad;
	uint64_t label;
};

struct drm_panthor_set_user_mmio_offset {
	uint64_t offset;
};

enum drm_panthor_bo_sync_op_type {
	DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH                = 0,
	DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE = 1,
};

struct drm_panthor_bo_sync_op {
	uint32_t handle;
	uint32_t type;
	uint64_t offset;
	uint64_t size;
};

struct drm_panthor_bo_sync {
	struct drm_panthor_obj_array ops;
};

enum drm_panthor_bo_extra_flags {
	DRM_PANTHOR_BO_IS_IMPORTED = (1 << 0),
};

struct drm_panthor_bo_query_info {
	uint32_t handle;
	uint32_t extra_flags;
	uint32_t create_flags;
	uint32_t pad;
};

/* =========================================================================
 * HakiOS Surface / Sequence / Wait Structures (exact match to xf86drm.h & hakios_drm.c)
 * ========================================================================= */
struct hakios_drm_surface {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset;
	uint32_t row_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t pixel_format;
	uint32_t planes;
};

struct hakios_surface_seq {
	uint32_t surface;
	uint32_t pad;
	uint64_t seq;
};

struct hakios_wait {
	uint64_t seq;
	int64_t  timeout_ns;
};

struct hakios_show {
	uint64_t pixels;
	uint32_t width;
	uint32_t height;
	uint32_t row_bytes;
	uint32_t pad;
};

/* =========================================================================
 * Compile-Time ABI Lock Assertions (Size + Critical Field Offsets)
 * ========================================================================= */
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_gem_close) == 8, "drm_gem_close size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_gem_close, handle) == 0, "drm_gem_close.handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_gem_close, pad) == 4, "drm_gem_close.pad");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_obj_array) == 16, "drm_panthor_obj_array size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_obj_array, stride) == 0, "obj_array.stride");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_obj_array, count) == 4, "obj_array.count");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_obj_array, array) == 8, "obj_array.array");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_sync_op) == 16, "drm_panthor_sync_op size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_sync_op, flags) == 0, "sync_op.flags");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_sync_op, handle) == 4, "sync_op.handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_sync_op, timeline_value) == 8, "sync_op.timeline_value");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_gpu_info) == 112, "drm_panthor_gpu_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, gpu_id) == 0, "gpu_info.gpu_id");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, mmu_features) == 24, "gpu_info.mmu_features");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, texture_features) == 48, "gpu_info.texture_features");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, as_present) == 64, "gpu_info.as_present");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, selected_coherency) == 68, "gpu_info.selected_coherency");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, shader_present) == 72, "gpu_info.shader_present");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, l2_present) == 80, "gpu_info.l2_present");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, tiler_present) == 88, "gpu_info.tiler_present");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, core_features) == 96, "gpu_info.core_features");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_gpu_info, gpu_features) == 104, "gpu_info.gpu_features");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_csif_info) == 24, "drm_panthor_csif_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_csif_info, unpreserved_cs_reg_count) == 16, "csif_info.unpreserved");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_timestamp_info) == 56, "drm_panthor_timestamp_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_timestamp_info, flags) == 24, "timestamp_info.flags");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_timestamp_info, cycle_count) == 32, "timestamp_info.cycle_count");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_timestamp_info, cpu_timestamp_nsec) == 48, "timestamp_info.cpu_nsec");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_mmu_info) == 8, "drm_panthor_mmu_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_mmu_info, page_size_bitmap) == 0, "mmu_info.page_size_bitmap");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_group_priorities_info) == 4, "group_priorities_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_priorities_info, allowed_mask) == 0, "group_prio.allowed_mask");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_dev_query) == 16, "drm_panthor_dev_query size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_dev_query, type) == 0, "dev_query.type");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_dev_query, size) == 4, "dev_query.size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_dev_query, pointer) == 8, "dev_query.pointer");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_vm_create) == 16, "drm_panthor_vm_create size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_create, id) == 4, "vm_create.id");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_create, user_va_range) == 8, "vm_create.user_va_range");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_vm_destroy) == 8, "drm_panthor_vm_destroy size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_destroy, id) == 0, "vm_destroy.id");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_vm_bind_op) == 48, "drm_panthor_vm_bind_op size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind_op, bo_handle) == 4, "vm_bind_op.bo_handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind_op, bo_offset) == 8, "vm_bind_op.bo_offset");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind_op, va) == 16, "vm_bind_op.va");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind_op, size) == 24, "vm_bind_op.size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind_op, syncs) == 32, "vm_bind_op.syncs");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_vm_bind) == 24, "drm_panthor_vm_bind size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind, vm_id) == 0, "vm_bind.vm_id");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind, flags) == 4, "vm_bind.flags");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_bind, ops) == 8, "vm_bind.ops");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_vm_get_state) == 8, "drm_panthor_vm_get_state size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_vm_get_state, state) == 4, "vm_get_state.state");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_create) == 24, "drm_panthor_bo_create size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_create, size) == 0, "bo_create.size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_create, flags) == 8, "bo_create.flags");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_create, exclusive_vm_id) == 12, "bo_create.exclusive_vm_id");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_create, handle) == 16, "bo_create.handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_create, pad) == 20, "bo_create.pad");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_mmap_offset) == 16, "drm_panthor_bo_mmap_offset size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_mmap_offset, offset) == 8, "bo_mmap_offset.offset");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_queue_create) == 8, "drm_panthor_queue_create size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_queue_create, ringbuf_size) == 4, "queue_create.ringbuf_size");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_group_create) == 56, "drm_panthor_group_create size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, queues) == 0, "group_create.queues");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, max_compute_cores) == 16, "group_create.max_compute");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, priority) == 19, "group_create.priority");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, compute_core_mask) == 24, "group_create.compute_mask");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, fragment_core_mask) == 32, "group_create.fragment_mask");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, tiler_core_mask) == 40, "group_create.tiler_mask");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, vm_id) == 48, "group_create.vm_id");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_create, group_handle) == 52, "group_create.group_handle");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_group_destroy) == 8, "drm_panthor_group_destroy size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_destroy, group_handle) == 0, "group_destroy.handle");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_queue_submit) == 40, "drm_panthor_queue_submit size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_queue_submit, stream_size) == 4, "queue_submit.stream_size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_queue_submit, stream_addr) == 8, "queue_submit.stream_addr");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_queue_submit, latest_flush) == 16, "queue_submit.latest_flush");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_queue_submit, syncs) == 24, "queue_submit.syncs");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_group_submit) == 24, "drm_panthor_group_submit size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_submit, group_handle) == 0, "group_submit.group_handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_submit, pad) == 4, "group_submit.pad");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_submit, queue_submits) == 8, "group_submit.queue_submits");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_group_get_state) == 16, "drm_panthor_group_get_state size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_get_state, state) == 4, "group_get_state.state");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_group_get_state, fatal_queues) == 8, "group_get_state.fatal_queues");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_tiler_heap_create) == 40, "drm_panthor_tiler_heap_create size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_tiler_heap_create, chunk_size) == 8, "tiler_heap.chunk_size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_tiler_heap_create, handle) == 20, "tiler_heap.handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_tiler_heap_create, tiler_heap_ctx_gpu_va) == 24, "tiler_heap.ctx_va");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_tiler_heap_create, first_heap_chunk_gpu_va) == 32, "tiler_heap.first_va");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_tiler_heap_destroy) == 8, "drm_panthor_tiler_heap_destroy size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_set_label) == 16, "drm_panthor_bo_set_label size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_set_label, label) == 8, "bo_set_label.label");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_set_user_mmio_offset) == 8, "set_user_mmio_offset size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_sync_op) == 24, "drm_panthor_bo_sync_op size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_sync_op, offset) == 8, "bo_sync_op.offset");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_sync_op, size) == 16, "bo_sync_op.size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_sync) == 16, "drm_panthor_bo_sync size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_panthor_bo_query_info) == 16, "drm_panthor_bo_query_info size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_query_info, extra_flags) == 4, "bo_query_info.extra_flags");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_panthor_bo_query_info, create_flags) == 8, "bo_query_info.create_flags");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_create) == 8, "drm_syncobj_create size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_destroy) == 8, "drm_syncobj_destroy size");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_array) == 16, "drm_syncobj_array size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_array, count_handles) == 8, "syncobj_array.count");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_wait) == 40, "drm_syncobj_wait size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_wait, timeout_nsec) == 8, "syncobj_wait.timeout");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_wait, count_handles) == 16, "syncobj_wait.count");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_wait, first_signaled) == 24, "syncobj_wait.first_signaled");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_wait, deadline_nsec) == 32, "syncobj_wait.deadline");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_timeline_wait) == 48, "drm_syncobj_timeline_wait size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_wait, points) == 8, "timeline_wait.points");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_wait, timeout_nsec) == 16, "timeline_wait.timeout");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_wait, first_signaled) == 32, "timeline_wait.first_signaled");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_wait, deadline_nsec) == 40, "timeline_wait.deadline");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_timeline_array) == 24, "drm_syncobj_timeline_array size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_array, points) == 8, "timeline_array.points");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_timeline_array, count_handles) == 16, "timeline_array.count");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct drm_syncobj_transfer) == 32, "drm_syncobj_transfer size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct drm_syncobj_transfer, dst_point) == 16, "syncobj_transfer.dst_point");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct hakios_drm_surface) == 40, "hakios_drm_surface size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, surface) == 0, "hakios_surface.surface");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, handle) == 4, "hakios_surface.handle");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, size) == 8, "hakios_surface.size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, offset) == 16, "hakios_surface.offset");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, row_bytes) == 20, "hakios_surface.row_bytes");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, width) == 24, "hakios_surface.width");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, height) == 28, "hakios_surface.height");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, pixel_format) == 32, "hakios_surface.pixel_format");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_drm_surface, planes) == 36, "hakios_surface.planes");

MTK_PANTHOR_STATIC_ASSERT(sizeof(struct hakios_surface_seq) == 16, "hakios_surface_seq size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_surface_seq, seq) == 8, "hakios_surface_seq.seq");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct hakios_wait) == 16, "hakios_wait size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_wait, timeout_ns) == 8, "hakios_wait.timeout_ns");
MTK_PANTHOR_STATIC_ASSERT(sizeof(struct hakios_show) == 24, "hakios_show size");
MTK_PANTHOR_STATIC_ASSERT(offsetof(struct hakios_show, row_bytes) == 16, "hakios_show.row_bytes");

/* Selector numbering invariants */
MTK_PANTHOR_STATIC_ASSERT((DRM_PANTHOR_COMMAND_BASE + DRM_PANTHOR_DEV_QUERY) == kPanthorSelDevQuery, "sel DEV_QUERY");
MTK_PANTHOR_STATIC_ASSERT((DRM_PANTHOR_COMMAND_BASE + DRM_PANTHOR_BO_QUERY_INFO) == kPanthorSelBoQueryInfo, "sel BO_QUERY_INFO");

#if defined(__cplusplus)
}
#endif

#endif /* _HAKIOS_MTK_PANTHOR_UAPI_H_ */
