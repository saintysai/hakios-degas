/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Firmware Parser,
 * MCU AS0 Loader, and Global (GLB) / CSG / CS Interface Manager.
 */

#include "mtk_mali_fw.h"

#ifdef MTK_MALI_P2_HOST_TEST
#include <string.h>
#endif

#if defined(KERNEL) && !defined(MTK_MALI_P2_HOST_TEST)
static LCK_GRP_DECLARE(mtk_mali_fw_lck_grp, "mtk-mali-fw");
static LCK_SPIN_DECLARE(mtk_mali_fw_iface_lock, &mtk_mali_fw_lck_grp);

static inline void
fw_iface_lock(void)
{
	lck_spin_lock(&mtk_mali_fw_iface_lock);
}

static inline void
fw_iface_unlock(void)
{
	lck_spin_unlock(&mtk_mali_fw_iface_lock);
}
#else
static inline void
fw_iface_lock(void)
{
}

static inline void
fw_iface_unlock(void)
{
}
#endif

static uint32_t
fw_rd_u32_le(const uint8_t *p)
{
	return ((uint32_t)p[0]) |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint16_t
fw_rd_u16_le(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static bool
fw_has_glb_state(const struct mtk_mali_fw_ctx *fw)
{
	return fw->iface_version >= MALI_CSF_IFACE_VERSION(4u, 1u, 0u);
}

static bool
fw_has_64bit_ep_req(const struct mtk_mali_fw_ctx *fw)
{
	return fw->iface_version >= MALI_CSF_IFACE_VERSION(4u, 0u, 0u);
}

uint32_t
mtk_mali_fw_conv_timeout(uint32_t cntfrq_hz, uint32_t timeout_us)
{
	uint64_t denom = 1000000ULL << 10;
	uint64_t numer;
	uint64_t mod_cycles;

	if (cntfrq_hz == 0u) {
		return MALI_GLB_TIMER_VAL(0x7FFFFFFFu) | MALI_GLB_TIMER_SOURCE_GPU_COUNTER;
	}

	numer = (uint64_t)timeout_us * (uint64_t)cntfrq_hz;
	mod_cycles = (numer + (denom - 1ULL)) / denom;
	if (mod_cycles > 0x7FFFFFFFULL) {
		mod_cycles = 0x7FFFFFFFULL;
	}
	return MALI_GLB_TIMER_VAL((uint32_t)mod_cycles);
}

void
mtk_mali_fw_toggle_reqs32(const struct mtk_mali_p2_ops *ops,
    volatile uint32_t *in_reg, const volatile uint32_t *out_reg, uint32_t mask)
{
	uint32_t cur_val;
	uint32_t out_val;
	uint32_t new_val;

	fw_iface_lock();
	mtk_mali_p2_cache_inv_poc(ops, (const void *)(uintptr_t)out_reg, sizeof(uint32_t));
	cur_val = mtk_mali_plain_rd32(in_reg);
	out_val = mtk_mali_plain_rd32(out_reg);
	new_val = ((out_val ^ mask) & mask) | (cur_val & ~mask);
	mtk_mali_plain_wr32(in_reg, new_val);
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(ops, (const void *)(uintptr_t)in_reg, sizeof(uint32_t));
	fw_iface_unlock();
}

void
mtk_mali_fw_update_reqs32(const struct mtk_mali_p2_ops *ops,
    volatile uint32_t *in_reg, uint32_t val, uint32_t mask)
{
	uint32_t cur_val;
	uint32_t new_val;

	fw_iface_lock();
	cur_val = mtk_mali_plain_rd32(in_reg);
	new_val = (cur_val & ~mask) | (val & mask);
	mtk_mali_plain_wr32(in_reg, new_val);
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(ops, (const void *)(uintptr_t)in_reg, sizeof(uint32_t));
	fw_iface_unlock();
}

int
mtk_mali_fw_wait_acks32(const struct mtk_mali_p2_ops *ops,
    const volatile uint32_t *in_reg, const volatile uint32_t *out_reg,
    uint32_t req_mask, uint32_t *acked_out, uint32_t timeout_us)
{
	uint32_t req;
	uint32_t ack;
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t max_us = (timeout_us == 0u) ? 1000000u : timeout_us;

	if (ops == NULL || in_reg == NULL || out_reg == NULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	req = mtk_mali_plain_rd32(in_reg) & req_mask;
	start_us = mtk_mali_p2_now_us(ops);

	for (;;) {
		mtk_mali_p2_cache_inv_poc(ops, (const void *)(uintptr_t)out_reg, sizeof(uint32_t));
		ack = mtk_mali_plain_rd32(out_reg);
		if ((ack & req_mask) == req) {
			if (acked_out != NULL) {
				*acked_out = req_mask;
			}
			return MTK_MALI_FW_OK;
		}

		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)max_us) {
				break;
			}
		} else if (elapsed_polls * 10u >= max_us) {
			break;
		}
		mtk_mali_p2_delay_us(ops, 10u);
		elapsed_polls++;
	}

	if (acked_out != NULL) {
		*acked_out = ~(req ^ ack) & req_mask;
	}
	return MTK_MALI_FW_ERR_ACK_TIMEOUT;
}

void
mtk_mali_fw_ring_doorbell(const struct mtk_mali_p2_ops *ops, uint32_t doorbell_id)
{
	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(ops, MALI_CSF_DOORBELL(doorbell_id), 1u);
	mtk_mali_dsb_sy();
}

void
mtk_mali_fw_ring_csg_doorbells(struct mtk_mali_fw_ctx *fw, uint32_t csg_mask)
{
	if (fw == NULL || fw->glb.input == NULL || fw->glb.output == NULL) {
		return;
	}
	mtk_mali_fw_toggle_reqs32(fw->ops,
	    &fw->glb.input->doorbell_req, &fw->glb.output->doorbell_ack, csg_mask);
	mtk_mali_fw_ring_doorbell(fw->ops, MALI_CSF_GLB_DOORBELL_ID);
}

void
mtk_mali_fw_csg_set_endpoint_req(struct mtk_mali_fw_ctx *fw,
    struct mtk_mali_fw_csg_iface *csg, uint64_t val)
{
	if (fw == NULL || csg == NULL || csg->input == NULL) {
		return;
	}
	if (fw_has_64bit_ep_req(fw)) {
		mtk_mali_plain_wr64(&csg->input->endpoint_req2, val);
	} else {
		mtk_mali_plain_wr32(&csg->input->endpoint_req, (uint32_t)(val & 0xFFFFFFFFULL));
	}
}

int
mtk_mali_fw_parse(const uint8_t *fw_data, size_t fw_size,
    struct mtk_mali_fw_image_info *out_info)
{
	struct mtk_mali_fw_image_info info;
	struct mtk_mali_fw_binary_hdr hdr;
	size_t off;

	if (fw_data == NULL || out_info == NULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}
	if (fw_size < sizeof(struct mtk_mali_fw_binary_hdr)) {
		return MTK_MALI_FW_ERR_TRUNCATED;
	}

	memset(&info, 0, sizeof(info));
	info.shared_section_idx = -1;

	hdr.magic = fw_rd_u32_le(fw_data + 0u);
	hdr.minor = fw_data[4u];
	hdr.major = fw_data[5u];
	hdr.padding1 = fw_rd_u16_le(fw_data + 6u);
	hdr.version_hash = fw_rd_u32_le(fw_data + 8u);
	hdr.padding2 = fw_rd_u32_le(fw_data + 12u);
	hdr.size = fw_rd_u32_le(fw_data + 16u);

	if (hdr.magic != MALI_CSF_FW_BINARY_MAGIC) {
		return MTK_MALI_FW_ERR_BAD_MAGIC;
	}
	if (hdr.major > MALI_CSF_FW_BINARY_MAJOR_MAX) {
		return MTK_MALI_FW_ERR_BAD_VERSION;
	}
	if (hdr.size < sizeof(struct mtk_mali_fw_binary_hdr) ||
	    (size_t)hdr.size > fw_size ||
	    (hdr.size % 4u) != 0u) {
		return MTK_MALI_FW_ERR_TRUNCATED;
	}

	info.magic = hdr.magic;
	info.format_major = hdr.major;
	info.format_minor = hdr.minor;
	info.interface_version = hdr.version_hash;
	info.tlv_end = hdr.size;

	off = sizeof(struct mtk_mali_fw_binary_hdr);
	while (off < (size_t)hdr.size) {
		uint32_t ehdr;
		uint32_t etype;
		uint32_t esize;
		const uint8_t *payload;
		size_t payload_sz;

		if ((size_t)hdr.size - off < 4u) {
			return MTK_MALI_FW_ERR_BAD_TLV;
		}
		ehdr = fw_rd_u32_le(fw_data + off);
		etype = MALI_CSF_FW_ENTRY_TYPE(ehdr);
		esize = MALI_CSF_FW_ENTRY_SIZE(ehdr);

		if (esize < 4u || (esize % 4u) != 0u || (size_t)esize > (size_t)hdr.size - off) {
			return MTK_MALI_FW_ERR_BAD_TLV;
		}

		payload = fw_data + off + 4u;
		payload_sz = (size_t)esize - 4u;
		info.total_tlvs++;

		switch (etype) {
		case MALI_CSF_FW_ENTRY_IFACE: {
			struct mtk_mali_fw_section_desc sec;
			uint32_t va_size;
			uint32_t data_size;
			uint32_t i;

			if (payload_sz < sizeof(struct mtk_mali_fw_section_entry_hdr)) {
				return MTK_MALI_FW_ERR_BAD_TLV;
			}
			if (info.num_sections >= MTK_MALI_FW_MAX_SECTIONS) {
				return MTK_MALI_FW_ERR_BAD_SECTION;
			}

			memset(&sec, 0, sizeof(sec));
			sec.flags = fw_rd_u32_le(payload + 0u);
			sec.va_start = fw_rd_u32_le(payload + 4u);
			sec.va_end = fw_rd_u32_le(payload + 8u);
			sec.data_start = fw_rd_u32_le(payload + 12u);
			sec.data_end = fw_rd_u32_le(payload + 16u);

			if ((sec.flags & ~MALI_CSF_IFACE_SUPPORTED_FLAGS) != 0u) {
				return MTK_MALI_FW_ERR_BAD_FLAGS;
			}
			if (sec.va_end < sec.va_start || sec.data_end < sec.data_start) {
				return MTK_MALI_FW_ERR_BAD_SECTION;
			}
			if ((size_t)sec.data_end > fw_size) {
				return MTK_MALI_FW_ERR_TRUNCATED;
			}
			if ((sec.va_start & (MTK_MALI_GPU_PAGE_SIZE - 1u)) != 0u ||
			    (sec.va_end & (MTK_MALI_GPU_PAGE_SIZE - 1u)) != 0u) {
				return MTK_MALI_FW_ERR_BAD_SECTION;
			}

			va_size = sec.va_end - sec.va_start;
			data_size = sec.data_end - sec.data_start;
			if (data_size > va_size) {
				return MTK_MALI_FW_ERR_BAD_SECTION;
			}

			sec.is_prot = (sec.flags & MALI_CSF_IFACE_PROT) != 0u;
			sec.is_shared = (sec.flags & MALI_CSF_IFACE_SHARED) != 0u;

			if ((uint64_t)sec.va_start == MALI_CSF_MCU_SHARED_REGION_START && !sec.is_shared) {
				return MTK_MALI_FW_ERR_BAD_SECTION;
			}

			/* Reject VA overlap across mapped (non-PROT) sections */
			if (!sec.is_prot && va_size > 0u) {
				for (i = 0; i < info.num_sections; i++) {
					const struct mtk_mali_fw_section_desc *prev = &info.sections[i];
					if (prev->is_prot || prev->va_end == prev->va_start) {
						continue;
					}
					if (sec.va_start < prev->va_end && prev->va_start < sec.va_end) {
						return MTK_MALI_FW_ERR_OVERLAP;
					}
				}
				info.num_mapped_sections++;
				if ((uint64_t)sec.va_start == MALI_CSF_MCU_SHARED_REGION_START) {
					info.shared_section_idx = (int32_t)info.num_sections;
				}
			}

			info.sections[info.num_sections++] = sec;
			break;
		}

		case MALI_CSF_FW_ENTRY_BUILD_INFO: {
			static const char prefix[] = "git_sha: ";
			const size_t prefix_len = sizeof(prefix) - 1u;
			uint32_t meta_start;
			uint32_t meta_size;

			if (payload_sz < sizeof(struct mtk_mali_fw_meta_entry_hdr)) {
				return MTK_MALI_FW_ERR_BAD_TLV;
			}
			meta_start = fw_rd_u32_le(payload + 0u);
			meta_size = fw_rd_u32_le(payload + 4u);

			if ((size_t)meta_start <= fw_size &&
			    (size_t)meta_size <= fw_size - (size_t)meta_start &&
			    (size_t)meta_size > prefix_len &&
			    memcmp(fw_data + meta_start, prefix, prefix_len) == 0 &&
			    fw_data[meta_start + meta_size - 1u] == '\0') {
				size_t sha_len = (size_t)meta_size - prefix_len - 1u;
				const uint8_t *sha_src = fw_data + meta_start + prefix_len;

				while (sha_len > 0u &&
				       (sha_src[sha_len - 1u] == ' ' ||
				        sha_src[sha_len - 1u] == '\t' ||
				        sha_src[sha_len - 1u] == '\n' ||
				        sha_src[sha_len - 1u] == '\r')) {
					sha_len--;
				}
				if (sha_len >= sizeof(info.git_sha)) {
					sha_len = sizeof(info.git_sha) - 1u;
				}
				memcpy(info.git_sha, sha_src, sha_len);
				info.git_sha[sha_len] = '\0';
				info.has_git_sha = (sha_len > 0u);
			}
			break;
		}

		case MALI_CSF_FW_ENTRY_TIMELINE_METADATA: {
			uint32_t meta_start;
			uint32_t meta_size;

			if (payload_sz < sizeof(struct mtk_mali_fw_meta_entry_hdr)) {
				return MTK_MALI_FW_ERR_BAD_TLV;
			}
			meta_start = fw_rd_u32_le(payload + 0u);
			meta_size = fw_rd_u32_le(payload + 4u);
			if ((size_t)meta_start <= fw_size &&
			    (size_t)meta_size <= fw_size - (size_t)meta_start) {
				info.has_timeline = true;
				info.timeline_offset = meta_start;
				info.timeline_size = meta_size;
			}
			break;
		}

		case MALI_CSF_FW_ENTRY_CONFIG:
			info.num_config_entries++;
			break;

		case MALI_CSF_FW_ENTRY_TRACE_BUFFER:
			info.num_trace_entries++;
			break;

		case MALI_CSF_FW_ENTRY_FUTF_TEST:
			break;

		default:
			if ((ehdr & MALI_CSF_FW_ENTRY_OPTIONAL) == 0u) {
				return MTK_MALI_FW_ERR_UNSUPPORTED_ENTRY;
			}
			break;
		}

		off += (size_t)esize;
	}

	if (info.shared_section_idx < 0 || info.num_mapped_sections == 0u) {
		return MTK_MALI_FW_ERR_NO_SHARED;
	}

	*out_info = info;
	return MTK_MALI_FW_OK;
}

static uint32_t
fw_section_to_mmu_flags(uint32_t sec_flags)
{
	uint32_t mmu_flags = MTK_MALI_MAP_READ;
	uint32_t cache_mode = sec_flags & MALI_CSF_IFACE_CACHE_MASK;

	if ((sec_flags & MALI_CSF_IFACE_WR) != 0u) {
		mmu_flags |= MTK_MALI_MAP_WRITE;
	}
	if ((sec_flags & MALI_CSF_IFACE_EX) == 0u) {
		mmu_flags |= MTK_MALI_MAP_NOEXEC;
	}
	/*
	 * Matches panthor_fw.c:662 verbatim: any non-CACHED mode (NONE, UNCACHED_COHERENT,
	 * CACHED_COHERENT — including the 0x04000000 shared section) maps UNCACHED (MEMATTR idx 1).
	 */
	if (cache_mode != MALI_CSF_IFACE_CACHE_CACHED ||
	    (sec_flags & MALI_CSF_IFACE_SHARED) != 0u) {
		mmu_flags |= MTK_MALI_MAP_UNCACHED;
	}

	return mmu_flags;
}

int
mtk_mali_fw_load_to_mcu(struct mtk_mali_fw_ctx *fw,
    const struct mtk_mali_p2_ops *ops,
    const uint8_t *fw_data, size_t fw_size,
    uint32_t va_bits, uint32_t pa_bits)
{
	int rc;
	uint32_t i;

	if (fw == NULL || ops == NULL || fw_data == NULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	memset(fw, 0, sizeof(*fw));
	fw->ops = ops;
	fw->shared_loaded_idx = -1;

	rc = mtk_mali_fw_parse(fw_data, fw_size, &fw->info);
	if (rc != MTK_MALI_FW_OK) {
		return rc;
	}

	fw->mcu_vm = mtk_mali_mmu_vm_create(ops, true, va_bits, pa_bits);
	if (fw->mcu_vm == NULL) {
		return MTK_MALI_FW_ERR_NOMEM;
	}

	for (i = 0; i < fw->info.num_sections; i++) {
		const struct mtk_mali_fw_section_desc *desc = &fw->info.sections[i];
		struct mtk_mali_fw_loaded_section *slot;
		uint32_t va_size;
		uint32_t data_size;
		size_t alloc_size;
		void *kva;
		uint32_t mmu_flags;

		if (desc->is_prot) {
			continue;
		}
		va_size = desc->va_end - desc->va_start;
		if (va_size == 0u) {
			continue;
		}
		data_size = desc->data_end - desc->data_start;

		alloc_size = mtk_mali_round_up_size((size_t)va_size, MTK_MALI_HOST_PAGE_SIZE);
		if (alloc_size == 0u) {
			rc = MTK_MALI_FW_ERR_NOMEM;
			goto fail;
		}

		kva = mtk_mali_p2_alloc_wired(ops, alloc_size);
		if (kva == NULL) {
			rc = MTK_MALI_FW_ERR_NOMEM;
			goto fail;
		}

		if (data_size > 0u) {
			memcpy(kva, fw_data + desc->data_start, data_size);
		}
		if ((desc->flags & MALI_CSF_IFACE_ZERO) != 0u || alloc_size > (size_t)data_size) {
			memset((uint8_t *)kva + data_size, 0, alloc_size - (size_t)data_size);
		}

		mtk_mali_p2_cache_flush_poc(ops, kva, (size_t)va_size);

		mmu_flags = fw_section_to_mmu_flags(desc->flags);
		rc = mtk_mali_mmu_vm_map_kva(fw->mcu_vm, (uint64_t)desc->va_start,
		    kva, (uint64_t)va_size, mmu_flags);
		if (rc != MTK_MALI_MMU_OK) {
			mtk_mali_p2_free_wired(ops, kva, alloc_size);
			rc = MTK_MALI_FW_ERR_MMU;
			goto fail;
		}

		slot = &fw->loaded[fw->loaded_count];
		slot->desc = *desc;
		slot->kva = kva;
		slot->alloc_size = alloc_size;
		slot->mmu_flags = mmu_flags;
		slot->mapped = true;

		if ((int32_t)i == fw->info.shared_section_idx) {
			fw->shared_loaded_idx = (int32_t)fw->loaded_count;
		}
		fw->loaded_count++;
	}

	if (fw->shared_loaded_idx < 0) {
		rc = MTK_MALI_FW_ERR_NO_SHARED;
		goto fail;
	}

	mtk_mali_p2_logf(ops,
	    "mtk-mali-p2: [AS0] parsed mali_csffw fmt=%u.%u tlvs=%u mapped_secs=%u git_sha=%s; enabling AS0 (transtab=0x%016llx)",
	    (unsigned int)fw->info.format_major, (unsigned int)fw->info.format_minor,
	    (unsigned int)fw->info.total_tlvs, (unsigned int)fw->loaded_count,
	    fw->info.has_git_sha ? fw->info.git_sha : "none",
	    (unsigned long long)fw->mcu_vm->transtab);

	rc = mtk_mali_mmu_as_enable(ops, 0u, fw->mcu_vm, MTK_MALI_MMU_DEFAULT_TIMEOUT_US);
	if (rc != MTK_MALI_MMU_OK) {
		mtk_mali_p2_logf(ops, "mtk-mali-p2: [AS0] FAIL: mtk_mali_mmu_as_enable(0) rc=%d", rc);
		rc = MTK_MALI_FW_ERR_MMU;
		goto fail;
	}
	fw->as0_enabled = true;
	mtk_mali_p2_logf(ops, "mtk-mali-p2: [AS0] OK (MCU VM active, pts=%u mapped_pages=%llu)",
	    (unsigned int)fw->mcu_vm->pt_count, (unsigned long long)fw->mcu_vm->mapped_pages);
	return MTK_MALI_FW_OK;

fail:
	mtk_mali_fw_unload(fw, false);
	return rc;
}

static void *
fw_shared_va_to_kva(const struct mtk_mali_fw_ctx *fw, uint32_t mcu_va, size_t obj_size)
{
	const struct mtk_mali_fw_loaded_section *sh;
	uint32_t sh_start;
	uint32_t sh_size;
	uint32_t off;

	if (fw->shared_loaded_idx < 0) {
		return NULL;
	}
	sh = &fw->loaded[fw->shared_loaded_idx];
	sh_start = sh->desc.va_start;
	sh_size = sh->desc.va_end - sh->desc.va_start;

	if (mcu_va < sh_start) {
		return NULL;
	}
	off = mcu_va - sh_start;
	if ((size_t)off > (size_t)sh_size || obj_size > (size_t)sh_size - (size_t)off) {
		return NULL;
	}
	return (uint8_t *)sh->kva + off;
}

static int
fw_init_ifaces(struct mtk_mali_fw_ctx *fw)
{
	const struct mtk_mali_fw_loaded_section *sh;
	size_t sh_size;
	uint32_t g;
	uint32_t s;

	if (fw->shared_loaded_idx < 0) {
		return MTK_MALI_FW_ERR_NO_SHARED;
	}
	sh = &fw->loaded[fw->shared_loaded_idx];
	sh_size = (size_t)(sh->desc.va_end - sh->desc.va_start);

	mtk_mali_p2_cache_inv_poc(fw->ops, sh->kva, sh_size);

	if (sizeof(struct mtk_mali_fw_glb_control) > sh_size) {
		return MTK_MALI_FW_ERR_BAD_IFACE;
	}

	fw->glb.control = (const struct mtk_mali_fw_glb_control *)sh->kva;
	if (fw->glb.control->version == 0u) {
		return MTK_MALI_FW_ERR_BAD_IFACE;
	}

	fw->iface_version = fw->glb.control->version;
	fw->glb.input = (struct mtk_mali_fw_glb_input *)fw_shared_va_to_kva(
	    fw, fw->glb.control->input_va, sizeof(*fw->glb.input));
	fw->glb.output = (const struct mtk_mali_fw_glb_output *)fw_shared_va_to_kva(
	    fw, fw->glb.control->output_va, sizeof(*fw->glb.output));
	if (fw->glb.input == NULL || fw->glb.output == NULL) {
		return MTK_MALI_FW_ERR_BAD_IFACE;
	}

	if (fw->glb.control->group_num < MALI_CSF_MIN_CSGS ||
	    fw->glb.control->group_num > MALI_CSF_MAX_CSGS ||
	    fw->glb.control->group_stride < sizeof(struct mtk_mali_fw_csg_control)) {
		return MTK_MALI_FW_ERR_BAD_IFACE;
	}

	fw->group_num = fw->glb.control->group_num;
	fw->group_stride = fw->glb.control->group_stride;

	for (g = 0; g < fw->group_num; g++) {
		struct mtk_mali_fw_csg_iface *csg = &fw->groups[g];
		size_t csg_off = (size_t)MALI_CSF_GROUP_CONTROL_OFFSET +
		    ((size_t)g * (size_t)fw->group_stride);

		if (csg_off > sh_size || sizeof(*csg->control) > sh_size - csg_off) {
			return MTK_MALI_FW_ERR_BAD_IFACE;
		}
		csg->control = (const struct mtk_mali_fw_csg_control *)((const uint8_t *)sh->kva + csg_off);
		csg->input = (struct mtk_mali_fw_csg_input *)fw_shared_va_to_kva(
		    fw, csg->control->input_va, sizeof(*csg->input));
		csg->output = (const struct mtk_mali_fw_csg_output *)fw_shared_va_to_kva(
		    fw, csg->control->output_va, sizeof(*csg->output));
		if (csg->input == NULL || csg->output == NULL) {
			return MTK_MALI_FW_ERR_BAD_IFACE;
		}
		if (csg->control->stream_num < MALI_CSF_MIN_CS_PER_CSG ||
		    csg->control->stream_num > MALI_CSF_MAX_CS_PER_CSG ||
		    csg->control->stream_stride < sizeof(struct mtk_mali_fw_cs_control)) {
			return MTK_MALI_FW_ERR_BAD_IFACE;
		}

		if (g == 0u) {
			fw->stream_num = csg->control->stream_num;
		} else if (csg->control->stream_num != fw->stream_num ||
		    csg->control->features != fw->groups[0].control->features ||
		    csg->control->suspend_size != fw->groups[0].control->suspend_size) {
			return MTK_MALI_FW_ERR_BAD_IFACE;
		}

		for (s = 0; s < csg->control->stream_num; s++) {
			struct mtk_mali_fw_cs_iface *cs = &csg->streams[s];
			size_t cs_off = csg_off + (size_t)MALI_CSF_STREAM_CONTROL_OFFSET +
			    ((size_t)s * (size_t)csg->control->stream_stride);

			if (cs_off > sh_size || sizeof(*cs->control) > sh_size - cs_off) {
				return MTK_MALI_FW_ERR_BAD_IFACE;
			}
			cs->control = (const struct mtk_mali_fw_cs_control *)((const uint8_t *)sh->kva + cs_off);
			cs->input = (struct mtk_mali_fw_cs_input *)fw_shared_va_to_kva(
			    fw, cs->control->input_va, sizeof(*cs->input));
			cs->output = (const struct mtk_mali_fw_cs_output *)fw_shared_va_to_kva(
			    fw, cs->control->output_va, sizeof(*cs->output));
			if (cs->input == NULL || cs->output == NULL) {
				return MTK_MALI_FW_ERR_BAD_IFACE;
			}

			if (g == 0u && s == 0u) {
				fw->cs_reg_count = MALI_CS_FEATURES_WORK_REGS(cs->control->features);
				fw->cs_scoreboard_count = MALI_CS_FEATURES_SCOREBOARDS(cs->control->features);
			} else if (cs->control->features != fw->groups[0].streams[0].control->features) {
				return MTK_MALI_FW_ERR_BAD_IFACE;
			}
		}
	}

	return MTK_MALI_FW_OK;
}

int
mtk_mali_fw_ping(struct mtk_mali_fw_ctx *fw, uint32_t timeout_us)
{
	uint32_t acked = 0u;
	int rc;

	if (fw == NULL || !fw->mcu_booted || fw->glb.input == NULL || fw->glb.output == NULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	mtk_mali_fw_toggle_reqs32(fw->ops, &fw->glb.input->req, &fw->glb.output->ack, MALI_GLB_PING);
	mtk_mali_fw_ring_doorbell(fw->ops, MALI_CSF_GLB_DOORBELL_ID);

	rc = mtk_mali_fw_wait_acks32(fw->ops, &fw->glb.input->req, &fw->glb.output->ack,
	    MALI_GLB_PING, &acked, timeout_us);
	if (rc == MTK_MALI_FW_OK) {
		mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_CLEAR, MALI_JOB_INT_GLOBAL_IF);
	}
	return rc;
}

int
mtk_mali_fw_reload_sections(struct mtk_mali_fw_ctx *fw,
    const uint8_t *fw_data, size_t fw_size)
{
	uint32_t i;
	int rc;

	if (fw == NULL || fw->ops == NULL || fw->mcu_vm == NULL ||
	    fw_data == NULL || fw_size == 0u || fw->loaded_count == 0u) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	fw->mcu_booted = false;
	fw->as0_enabled = false;

	for (i = 0u; i < fw->loaded_count; i++) {
		struct mtk_mali_fw_loaded_section *slot = &fw->loaded[i];
		uint32_t va_size;
		uint32_t data_size;

		if (slot->kva == NULL || (slot->desc.flags & (MALI_CSF_IFACE_WR | MALI_CSF_IFACE_SHARED | MALI_CSF_IFACE_ZERO)) == 0u) {
			continue;
		}
		va_size = slot->desc.va_end - slot->desc.va_start;
		data_size = slot->desc.data_end - slot->desc.data_start;
		if (slot->desc.data_end > fw_size || (size_t)data_size > slot->alloc_size) {
			return MTK_MALI_FW_ERR_INVAL;
		}
		if (data_size > 0u) {
			memcpy(slot->kva, fw_data + slot->desc.data_start, data_size);
		}
		if ((slot->desc.flags & MALI_CSF_IFACE_ZERO) != 0u || slot->alloc_size > (size_t)data_size) {
			memset((uint8_t *)slot->kva + data_size, 0, slot->alloc_size - (size_t)data_size);
		}
		mtk_mali_dsb_sy();
		mtk_mali_p2_cache_flush_poc(fw->ops, slot->kva, (size_t)va_size);
	}

	rc = mtk_mali_mmu_as_enable(fw->ops, 0u, fw->mcu_vm, MTK_MALI_MMU_DEFAULT_TIMEOUT_US);
	if (rc != MTK_MALI_MMU_OK) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [AS0] reload FAIL: as_enable(0) rc=%d", rc);
		return MTK_MALI_FW_ERR_MMU;
	}
	fw->as0_enabled = true;
	return MTK_MALI_FW_OK;
}

int
mtk_mali_fw_boot(struct mtk_mali_fw_ctx *fw,
    uint64_t shader_present, uint32_t cntfrq_hz, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t max_us = (timeout_us == 0u) ? 1000000u : timeout_us;
	uint32_t ack_mask;
	uint32_t cfg_toggle_mask;
	uint32_t acked = 0u;
	bool booted = false;
	int rc;

	if (fw == NULL || fw->ops == NULL || !fw->as0_enabled || shader_present == 0ULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	/* Clear JOB interrupts, keep JOB_INT_MASK=0 (polled Phase 2 has no GICv3 ISR; polls RAWSTAT),
	 * then start MCU in AUTO mode (panthor_fw.c:1138). */
	mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [MCU] starting Cortex-M7 CSF MCU (MCU_CONTROL=AUTO, polled RAWSTAT)");
	mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(fw->ops, MALI_MCU_CONTROL, MALI_MCU_CONTROL_AUTO);
	mtk_mali_dsb_sy();

	start_us = mtk_mali_p2_now_us(fw->ops);
	for (;;) {
		uint32_t mcu_st = mtk_mali_p2_rd32(fw->ops, MALI_MCU_STATUS);
		uint32_t job_raw = mtk_mali_p2_rd32(fw->ops, MALI_JOB_INT_RAWSTAT);

		if (mcu_st == MALI_MCU_STATUS_FATAL) {
			mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [MCU] FAIL: MCU_STATUS=FATAL (JOB_INT=0x%08x)",
			    (unsigned int)job_raw);
			return MTK_MALI_FW_ERR_MCU_FATAL;
		}
		if ((job_raw & MALI_JOB_INT_GLOBAL_IF) != 0u &&
		    mcu_st == MALI_MCU_STATUS_ENABLED) {
			mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_CLEAR, MALI_JOB_INT_GLOBAL_IF);
			booted = true;
			break;
		}

		if (fw->ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(fw->ops) - start_us) >= (uint64_t)max_us) {
				break;
			}
		} else if (elapsed_polls * 10u >= max_us) {
			break;
		}
		mtk_mali_p2_delay_us(fw->ops, 10u);
		elapsed_polls++;
	}

	if (!booted) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [MCU] FAIL: boot timeout (MCU_STATUS=%u JOB_INT=0x%08x)",
		    (unsigned int)mtk_mali_p2_rd32(fw->ops, MALI_MCU_STATUS),
		    (unsigned int)mtk_mali_p2_rd32(fw->ops, MALI_JOB_INT_RAWSTAT));
		return MTK_MALI_FW_ERR_BOOT_TIMEOUT;
	}

	mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [MCU] MCU_STATUS=ENABLED; parsing GLB/CSG/CS shared iface");
	rc = fw_init_ifaces(fw);
	if (rc != MTK_MALI_FW_OK) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [GLB] FAIL: fw_init_ifaces rc=%d", rc);
		return rc;
	}
	fw->mcu_booted = true;

	mtk_mali_p2_logf(fw->ops,
	    "mtk-mali-p2: [GLB] glb_iface version=%u.%u.%u (0x%08x) groups=%u streams=%u cs_regs=%u scoreboards=%u",
	    (unsigned int)MALI_CSF_IFACE_VER_MAJOR(fw->iface_version),
	    (unsigned int)MALI_CSF_IFACE_VER_MINOR(fw->iface_version),
	    (unsigned int)MALI_CSF_IFACE_VER_PATCH(fw->iface_version),
	    (unsigned int)fw->iface_version,
	    (unsigned int)fw->group_num,
	    (unsigned int)fw->stream_num,
	    (unsigned int)fw->cs_reg_count,
	    (unsigned int)fw->cs_scoreboard_count);

	/* Configure Global Input interface with GPUEB shader_present override (0x00130013) */
	mtk_mali_plain_wr64(&fw->glb.input->core_en_mask, shader_present);
	mtk_mali_plain_wr32(&fw->glb.input->poweroff_timer,
	    mtk_mali_fw_conv_timeout(cntfrq_hz, MALI_CSF_PWROFF_HYSTERESIS_US));
	mtk_mali_plain_wr32(&fw->glb.input->progress_timer,
	    (uint32_t)(MALI_CSF_PROGRESS_TIMEOUT_CYCLES >> MALI_CSF_PROGRESS_TIMEOUT_SCALE_SHIFT));
	mtk_mali_plain_wr32(&fw->glb.input->idle_timer,
	    mtk_mali_fw_conv_timeout(cntfrq_hz, MALI_CSF_IDLE_HYSTERESIS_US));

	ack_mask = MALI_GLB_CFG_ALLOC_EN |
	    MALI_GLB_PING |
	    MALI_GLB_CFG_PROGRESS_TIMER |
	    MALI_GLB_CFG_POWEROFF_TIMER |
	    MALI_GLB_IDLE_EN |
	    MALI_GLB_IDLE;
	if (fw_has_glb_state(fw)) {
		ack_mask |= MALI_GLB_STATE_MASK;
	}
	mtk_mali_plain_wr32(&fw->glb.input->ack_irq_mask, ack_mask);
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(fw->ops, fw->glb.input, sizeof(*fw->glb.input));

	mtk_mali_fw_update_reqs32(fw->ops, &fw->glb.input->req,
	    MALI_GLB_IDLE_EN | MALI_GLB_COUNTER_EN,
	    MALI_GLB_IDLE_EN | MALI_GLB_COUNTER_EN);

	cfg_toggle_mask = MALI_GLB_CFG_ALLOC_EN |
	    MALI_GLB_CFG_POWEROFF_TIMER |
	    MALI_GLB_CFG_PROGRESS_TIMER;
	mtk_mali_p2_logf(fw->ops,
	    "mtk-mali-p2: [GLB] handshaking GLB_CFG_ALLOC_EN (core_en_mask=0x%016llx cntfrq=%u Hz)",
	    (unsigned long long)shader_present, (unsigned int)cntfrq_hz);
	mtk_mali_fw_toggle_reqs32(fw->ops, &fw->glb.input->req, &fw->glb.output->ack,
	    cfg_toggle_mask);
	mtk_mali_fw_ring_doorbell(fw->ops, MALI_CSF_GLB_DOORBELL_ID);

	rc = mtk_mali_fw_wait_acks32(fw->ops, &fw->glb.input->req, &fw->glb.output->ack,
	    cfg_toggle_mask, &acked, max_us);
	if (rc != MTK_MALI_FW_OK) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [GLB] FAIL: GLB_CFG_ALLOC_EN ack timeout (acked=0x%08x)",
		    (unsigned int)acked);
		return rc;
	}
	mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_CLEAR, MALI_JOB_INT_GLOBAL_IF);

	mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [GLB] GLB_CFG_ALLOC_EN ACK OK; sending GLB_PING");
	rc = mtk_mali_fw_ping(fw, max_us);
	if (rc == MTK_MALI_FW_OK) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [GLB] GLB_PING ACK OK");
	} else {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [GLB] FAIL: GLB_PING rc=%d", rc);
	}
	return rc;
}

int
mtk_mali_fw_boot_and_handshake(struct mtk_mali_fw_ctx *fw,
    uint64_t shader_present, uint32_t cntfrq_hz, uint32_t timeout_us)
{
	return mtk_mali_fw_boot(fw, shader_present, cntfrq_hz, timeout_us);
}

int
mtk_mali_fw_halt(struct mtk_mali_fw_ctx *fw, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t max_us = (timeout_us == 0u) ? 1000000u : timeout_us;
	bool halted = false;
	bool disabled = false;

	if (fw == NULL || fw->ops == NULL) {
		return MTK_MALI_FW_ERR_INVAL;
	}

	if (fw->mcu_booted && fw->glb.input != NULL && fw->glb.output != NULL) {
		mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [Teardown] sending GLB_HALT to CSF MCU");
		if (fw_has_glb_state(fw)) {
			mtk_mali_fw_update_reqs32(fw->ops, &fw->glb.input->req,
			    MALI_GLB_STATE(MALI_GLB_STATE_HALT), MALI_GLB_STATE_MASK);
		} else {
			mtk_mali_fw_update_reqs32(fw->ops, &fw->glb.input->req,
			    MALI_GLB_HALT, MALI_GLB_HALT);
		}
		mtk_mali_fw_ring_doorbell(fw->ops, MALI_CSF_GLB_DOORBELL_ID);

		start_us = mtk_mali_p2_now_us(fw->ops);
		for (;;) {
			uint32_t mcu_st = mtk_mali_p2_rd32(fw->ops, MALI_MCU_STATUS);
			bool ok = (mcu_st == MALI_MCU_STATUS_HALT);

			if (ok && fw_has_glb_state(fw)) {
				mtk_mali_p2_cache_inv_poc(fw->ops, &fw->glb.output->ack, sizeof(uint32_t));
				ok = (MALI_GLB_STATE_GET(mtk_mali_plain_rd32(&fw->glb.output->ack)) ==
				    MALI_GLB_STATE_HALT);
			}
			if (ok) {
				halted = true;
				break;
			}
			if (fw->ops->now_us != NULL) {
				if ((mtk_mali_p2_now_us(fw->ops) - start_us) >= (uint64_t)max_us) {
					break;
				}
			} else if (elapsed_polls * 10u >= max_us) {
				break;
			}
			mtk_mali_p2_delay_us(fw->ops, 10u);
			elapsed_polls++;
		}
	} else {
		halted = true;
	}

	mtk_mali_p2_logf(fw->ops, "mtk-mali-p2: [Teardown] writing MCU_CONTROL=DISABLE (halted=%u)",
	    (unsigned int)halted);
	mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_MASK, 0u);
	mtk_mali_p2_wr32(fw->ops, MALI_JOB_INT_CLEAR, 0xFFFFFFFFu);
	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(fw->ops, MALI_MCU_CONTROL, MALI_MCU_CONTROL_DISABLE);
	mtk_mali_dsb_sy();

	elapsed_polls = 0u;
	start_us = mtk_mali_p2_now_us(fw->ops);
	for (;;) {
		if (mtk_mali_p2_rd32(fw->ops, MALI_MCU_STATUS) == MALI_MCU_STATUS_DISABLED) {
			disabled = true;
			break;
		}
		if (fw->ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(fw->ops) - start_us) >= 100000ULL) {
				break;
			}
		} else if (elapsed_polls * 10u >= 100000u) {
			break;
		}
		mtk_mali_p2_delay_us(fw->ops, 10u);
		elapsed_polls++;
	}

	fw->mcu_booted = false;
	return (halted && disabled) ? MTK_MALI_FW_OK : MTK_MALI_FW_ERR_HALT_TIMEOUT;
}

void
mtk_mali_fw_unload(struct mtk_mali_fw_ctx *fw, bool disable_as0)
{
	uint32_t i;

	if (fw == NULL) {
		return;
	}

	if (disable_as0 && fw->as0_enabled && fw->ops != NULL) {
		(void)mtk_mali_mmu_as_disable(fw->ops, 0u, fw->mcu_vm, true,
		    MTK_MALI_MMU_DEFAULT_TIMEOUT_US);
		fw->as0_enabled = false;
	}

	for (i = 0; i < fw->loaded_count; i++) {
		if (fw->loaded[i].kva != NULL && fw->ops != NULL) {
			mtk_mali_p2_free_wired(fw->ops, fw->loaded[i].kva, fw->loaded[i].alloc_size);
			fw->loaded[i].kva = NULL;
		}
	}
	fw->loaded_count = 0u;
	fw->shared_loaded_idx = -1;

	if (fw->mcu_vm != NULL) {
		mtk_mali_mmu_vm_destroy(fw->mcu_vm);
		fw->mcu_vm = NULL;
	}
}
