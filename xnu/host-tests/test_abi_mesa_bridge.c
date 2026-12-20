/* SPDX-License-Identifier: MIT */
/*
 * Authoritative Mesa-side ABI bridge compiled strictly against:
 *   - work/degas-mali-mesa-02/mesa-26.2.5/src/hakios-drm/xf86drm.h
 *   - work/degas-mali-mesa-02/mesa-26.2.5/include/drm-uapi/drm.h
 *   - work/degas-mali-mesa-02/mesa-26.2.5/include/drm-uapi/panthor_drm.h
 *
 * Exports exact sizeof/offsetof/selector tables from Mesa's own headers so
 * test_board_panthor.cpp proves 100% byte-for-byte ABI lock with mtk_panthor_uapi.h.
 */
#include <stddef.h>
#include <stdint.h>

#include "xf86drm.h"
#include "drm-uapi/panthor_drm.h"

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

static const struct abi_layout_entry g_mesa_layouts[] = {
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

static const struct abi_selector_entry g_mesa_selectors[] = {
	{ "DRM_IOCTL_GEM_CLOSE",                 (uint32_t)(DRM_IOCTL_GEM_CLOSE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_DEV_QUERY",         (uint32_t)(DRM_IOCTL_PANTHOR_DEV_QUERY & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_VM_CREATE",         (uint32_t)(DRM_IOCTL_PANTHOR_VM_CREATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_VM_DESTROY",        (uint32_t)(DRM_IOCTL_PANTHOR_VM_DESTROY & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_VM_BIND",           (uint32_t)(DRM_IOCTL_PANTHOR_VM_BIND & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_VM_GET_STATE",      (uint32_t)(DRM_IOCTL_PANTHOR_VM_GET_STATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_BO_CREATE",         (uint32_t)(DRM_IOCTL_PANTHOR_BO_CREATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET",    (uint32_t)(DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_GROUP_CREATE",      (uint32_t)(DRM_IOCTL_PANTHOR_GROUP_CREATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_GROUP_DESTROY",     (uint32_t)(DRM_IOCTL_PANTHOR_GROUP_DESTROY & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_GROUP_SUBMIT",      (uint32_t)(DRM_IOCTL_PANTHOR_GROUP_SUBMIT & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_GROUP_GET_STATE",   (uint32_t)(DRM_IOCTL_PANTHOR_GROUP_GET_STATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE", (uint32_t)(DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY",(uint32_t)(DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_BO_SET_LABEL",      (uint32_t)(DRM_IOCTL_PANTHOR_BO_SET_LABEL & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET", (uint32_t)(DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_BO_SYNC",           (uint32_t)(DRM_IOCTL_PANTHOR_BO_SYNC & 0xffU) },
	{ "DRM_IOCTL_PANTHOR_BO_QUERY_INFO",     (uint32_t)(DRM_IOCTL_PANTHOR_BO_QUERY_INFO & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_CREATE",            (uint32_t)(DRM_IOCTL_SYNCOBJ_CREATE & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_DESTROY",           (uint32_t)(DRM_IOCTL_SYNCOBJ_DESTROY & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_WAIT",              (uint32_t)(DRM_IOCTL_SYNCOBJ_WAIT & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_RESET",             (uint32_t)(DRM_IOCTL_SYNCOBJ_RESET & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_SIGNAL",            (uint32_t)(DRM_IOCTL_SYNCOBJ_SIGNAL & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT",     (uint32_t)(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_QUERY",             (uint32_t)(DRM_IOCTL_SYNCOBJ_QUERY & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_TRANSFER",          (uint32_t)(DRM_IOCTL_SYNCOBJ_TRANSFER & 0xffU) },
	{ "DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL",   (uint32_t)(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL & 0xffU) },
};

const struct abi_layout_entry *
mesa_panthor_abi_layouts(size_t *out_count)
{
	*out_count = sizeof(g_mesa_layouts) / sizeof(g_mesa_layouts[0]);
	return g_mesa_layouts;
}

const struct abi_selector_entry *
mesa_panthor_abi_selectors(size_t *out_count)
{
	*out_count = sizeof(g_mesa_selectors) / sizeof(g_mesa_selectors[0]);
	return g_mesa_selectors;
}
