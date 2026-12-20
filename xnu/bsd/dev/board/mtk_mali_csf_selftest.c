/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 2 Hardware Fence Self-Test
 */

#include "mtk_mali_csf_selftest.h"

#ifdef MTK_MALI_P2_HOST_TEST
#include <string.h>
#endif

static uint32_t
selftest_popcount64(uint64_t v)
{
	return (uint32_t)__builtin_popcountll((unsigned long long)v);
}

static int
selftest_l2_power_off(const struct mtk_mali_p2_ops *ops, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t max_us = (timeout_us == 0u) ? 20000u : timeout_us;

	start_us = mtk_mali_p2_now_us(ops);
	for (;;) {
		if ((mtk_mali_p2_rd64(ops, MALI_GPU_L2_PWRTRANS_LO) & 1ULL) == 0ULL) {
			break;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)max_us) {
				return -1;
			}
		} else if (elapsed_polls * 10u >= max_us) {
			return -1;
		}
		mtk_mali_p2_delay_us(ops, 10u);
		elapsed_polls++;
	}

	mtk_mali_p2_wr64(ops, MALI_GPU_L2_PWROFF_LO, 1ULL);
	mtk_mali_dsb_sy();

	elapsed_polls = 0u;
	start_us = mtk_mali_p2_now_us(ops);
	for (;;) {
		if (mtk_mali_p2_rd64(ops, MALI_GPU_L2_READY_LO) == 0ULL &&
		    mtk_mali_p2_rd64(ops, MALI_GPU_L2_PWRTRANS_LO) == 0ULL) {
			return 0;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)max_us) {
				return -1;
			}
		} else if (elapsed_polls * 10u >= max_us) {
			return -1;
		}
		mtk_mali_p2_delay_us(ops, 10u);
		elapsed_polls++;
	}
}

int
mtk_mali_csf_build_sync_stream(uint64_t out_insns[MTK_MALI_SELFTEST_STREAM_INSN_COUNT],
    uint32_t cs_reg_count, uint32_t latest_flush_id, uint64_t fence_va)
{
	uint8_t addr_reg;
	uint8_t val_reg;
	uint32_t i;

	if (out_insns == NULL || cs_reg_count < 4u || cs_reg_count > 256u) {
		return MTK_MALI_ST_ERR_INVAL;
	}
	if ((fence_va >> 48) != 0ULL || (fence_va & 7ULL) != 0ULL) {
		return MTK_MALI_ST_ERR_INVAL;
	}

	/* Use top unpreserved work register pairs matching panthor_sched.c:3191-3193 */
	addr_reg = (uint8_t)((cs_reg_count - MALI_CSF_UNPRESERVED_REG_COUNT) & ~1u);
	val_reg = (uint8_t)(addr_reg + 2u);

	/* [0] MOVE32 rVal, latest_flush_id */
	out_insns[0] = mali_csf_insn_move32(val_reg, latest_flush_id);
	/* [1] FLUSH_CACHE2.clean_inv_all.no_wait.signal(0) rVal (0x233) */
	out_insns[1] = mali_csf_insn_flush_cache2(val_reg, 0u, 0u,
	    MALI_CSF_FLUSH_CLEAN_INV, MALI_CSF_FLUSH_CLEAN_INV, MALI_CSF_OTHER_FLUSH_INV);
	/* [2] WAIT(slot 0) => waits for FLUSH_CACHE2 completion */
	out_insns[2] = mali_csf_insn_wait((uint16_t)(1u << 0));
	/* [3] MOVE48 rAddr:rAddr+1, fence_va */
	out_insns[3] = mali_csf_insn_move48(addr_reg, fence_va);
	/* [4] MOVE32 rVal, #1 */
	out_insns[4] = mali_csf_insn_move32(val_reg, 1u);
	/* [5] MOVE32 rVal+1, #0 (explicitly clear high 32 bits of 64-bit pair) */
	out_insns[5] = mali_csf_insn_move32((uint8_t)(val_reg + 1u), 0u);
	/* [6] SYNC_ADD64.system_scope.propagate_err.nowait rAddr, rVal */
	out_insns[6] = mali_csf_insn_sync_add64(addr_reg, val_reg, 0u, 0u,
	    MALI_CSF_SYNC_SCOPE_SYSTEM, true);
	/* [7] ERROR_BARRIER */
	out_insns[7] = mali_csf_insn_error_barrier();
	/* [8..15] NOP (pads stream to 128 B = 2 x 64 B cachelines) */
	for (i = 8u; i < MTK_MALI_SELFTEST_STREAM_INSN_COUNT; i++) {
		out_insns[i] = mali_csf_insn_nop();
	}

	return MTK_MALI_ST_OK;
}

int
mtk_mali_csf_selftest_run(const struct mtk_mali_csf_selftest_cfg *cfg,
    struct mtk_mali_csf_selftest_result *out_res)
{
	struct mtk_mali_csf_selftest_result res;
	struct mtk_mali_fw_ctx *fw = NULL;
	struct mtk_mali_mmu_vm *user_vm = NULL;
	void *ring_kva = NULL;
	void *fence_kva = NULL;
	void *qiface_kva = NULL;
	void *suspend_kva = NULL;
	size_t suspend_alloc_size = 0u;
	uint64_t suspend_va = 0ULL;
	uint32_t suspend_map_size = 0u;
	struct mtk_mali_fw_ringbuf_input *rb_in = NULL;
	const struct mtk_mali_fw_ringbuf_output *rb_out = NULL;
	struct mtk_mali_fw_csg_iface *csg0 = NULL;
	struct mtk_mali_fw_cs_iface *cs0 = NULL;
	uint32_t mmu_feat;
	uint32_t as_present;
	uint32_t timeout_us;
	uint32_t cntfrq_hz;
	uint32_t latest_flush;
	uint64_t insns[MTK_MALI_SELFTEST_STREAM_INSN_COUNT];
	uint32_t core_count;
	uint32_t tiler_count;
	uint64_t ep_req;
	uint32_t acked = 0u;
	bool fw_loaded = false;
	bool qiface_mapped = false;
	bool suspend_mapped = false;
	bool as1_enabled = false;
	bool csg_started = false;
	bool teardown_failed = false;
	int rc;

	memset(&res, 0, sizeof(res));

	if (cfg == NULL || cfg->ops == NULL || cfg->fw_data == NULL ||
	    cfg->fw_size == 0u || cfg->shader_present == 0ULL) {
		res.err = MTK_MALI_ST_ERR_INVAL;
		if (out_res != NULL) {
			*out_res = res;
		}
		return res.err;
	}

	fw = (struct mtk_mali_fw_ctx *)mtk_mali_p2_zalloc_meta(cfg->ops, sizeof(*fw));
	if (fw == NULL) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: FAIL: unable to allocate mtk_mali_fw_ctx (%zu B)",
		    sizeof(*fw));
		res.err = MTK_MALI_ST_ERR_FW_LOAD;
		res.sub_err = MTK_MALI_FW_ERR_NOMEM;
		if (out_res != NULL) {
			*out_res = res;
		}
		return res.err;
	}
	fw->shared_loaded_idx = -1;

	timeout_us = (cfg->timeout_us == 0u) ? 1000000u : cfg->timeout_us;
	cntfrq_hz = (cfg->cntfrq_hz == 0u) ? MALI_CSF_DEFAULT_CNTFRQ_HZ : cfg->cntfrq_hz;
	res.ring_va = MTK_MALI_SELFTEST_RING_VA;
	res.fence_va = MTK_MALI_SELFTEST_FENCE_VA;

	/* Stage 1: Query GPU_MMU_FEATURES and GPU_AS_PRESENT dynamically */
	res.reached_stage = MTK_MALI_ST_STAGE_HW_FEATURES;
	mmu_feat = mtk_mali_p2_rd32(cfg->ops, MALI_GPU_MMU_FEATURES);
	as_present = mtk_mali_p2_rd32(cfg->ops, MALI_GPU_AS_PRESENT);
	if (mmu_feat == 0u && cfg->mmu_features != 0u) {
		mmu_feat = cfg->mmu_features;
	}
	if (as_present == 0u && cfg->as_present != 0u) {
		as_present = cfg->as_present;
	}
	res.va_bits = MALI_GPU_MMU_VA_BITS(mmu_feat);
	res.pa_bits = MALI_GPU_MMU_PA_BITS(mmu_feat);
	res.as_present = as_present;

	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 1] gpu_id=0x%08x MMU_FEAT=0x%08x (VA=%u PA=%u) AS_PRESENT=0x%08x shader=0x%016llx fw=%zu B",
	    (unsigned int)cfg->gpu_id, (unsigned int)mmu_feat,
	    (unsigned int)res.va_bits, (unsigned int)res.pa_bits,
	    (unsigned int)as_present, (unsigned long long)cfg->shader_present, cfg->fw_size);

	if (res.va_bits < 40u || res.va_bits > 48u ||
	    res.pa_bits < 32u || res.pa_bits > 48u ||
	    (as_present & 0x3u) != 0x3u) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 1] FAIL: unsupported MMU/AS features");
		res.err = MTK_MALI_ST_ERR_MMU_FEATURES;
		goto teardown;
	}

	/* Ensure non-coherent protocol (MT6897 GPU_COHERENCY_NONE = 31) */
	mtk_mali_p2_wr32(cfg->ops, MALI_GPU_COHERENCY_PROTOCOL, MALI_GPU_COHERENCY_NONE);

	/* Stage 2: Parse mali_csffw.bin, map MCU AS0, enable AS0 */
	res.reached_stage = MTK_MALI_ST_STAGE_FW_LOAD;
	mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 2] loading mali_csffw.bin (%zu B) into MCU AS0",
	    cfg->fw_size);
	rc = mtk_mali_fw_load_to_mcu(fw, cfg->ops, cfg->fw_data, cfg->fw_size,
	    res.va_bits, res.pa_bits);
	if (rc != MTK_MALI_FW_OK) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 2] FAIL: mtk_mali_fw_load_to_mcu rc=%d", rc);
		res.err = MTK_MALI_ST_ERR_FW_LOAD;
		res.sub_err = rc;
		goto teardown;
	}
	fw_loaded = true;

	/* Stage 3: Boot MCU + Global (GLB) interface configuration + GLB_PING */
	res.reached_stage = MTK_MALI_ST_STAGE_MCU_BOOT;
	mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 3] booting CSF MCU & handshaking GLB interface");
	rc = mtk_mali_fw_boot(fw, cfg->shader_present, cntfrq_hz, timeout_us);
	res.mcu_status = mtk_mali_p2_rd32(cfg->ops, MALI_MCU_STATUS);
	if (rc != MTK_MALI_FW_OK) {
		res.err = MTK_MALI_ST_ERR_MCU_BOOT;
		res.sub_err = rc;
		goto teardown;
	}

	res.iface_version = fw->iface_version;
	res.group_num = fw->group_num;
	res.stream_num = fw->stream_num;
	res.cs_reg_count = fw->cs_reg_count;

	csg0 = &fw->groups[0];
	cs0 = &csg0->streams[0];

	/* Stage 4: Allocate 48-bit User VM in AS1 + ringbuffer + fence page */
	res.reached_stage = MTK_MALI_ST_STAGE_USER_VM;
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 4] mapping 48-bit LPAE user VM in AS1 (ring_va=0x%llx fence_va=0x%llx)",
	    (unsigned long long)MTK_MALI_SELFTEST_RING_VA,
	    (unsigned long long)MTK_MALI_SELFTEST_FENCE_VA);
	user_vm = mtk_mali_mmu_vm_create(cfg->ops, false, res.va_bits, res.pa_bits);
	if (user_vm == NULL) {
		res.err = MTK_MALI_ST_ERR_USER_VM;
		res.sub_err = MTK_MALI_MMU_ERR_NOMEM;
		goto teardown;
	}

	ring_kva = mtk_mali_p2_alloc_wired(cfg->ops, MTK_MALI_HOST_PAGE_SIZE);
	fence_kva = mtk_mali_p2_alloc_wired(cfg->ops, MTK_MALI_HOST_PAGE_SIZE);
	if (ring_kva == NULL || fence_kva == NULL) {
		res.err = MTK_MALI_ST_ERR_USER_VM;
		res.sub_err = MTK_MALI_MMU_ERR_NOMEM;
		goto teardown;
	}

	memset(ring_kva, 0, MTK_MALI_HOST_PAGE_SIZE);
	memset(fence_kva, 0, MTK_MALI_HOST_PAGE_SIZE);
	mtk_mali_plain_wr64((volatile uint64_t *)fence_kva, 0ULL);
	res.fence_before = 0ULL;
	mtk_mali_p2_cache_flush_poc(cfg->ops, ring_kva, MTK_MALI_GPU_PAGE_SIZE);
	mtk_mali_p2_cache_flush_poc(cfg->ops, fence_kva, MTK_MALI_GPU_PAGE_SIZE);

	rc = mtk_mali_mmu_vm_map_kva(user_vm, MTK_MALI_SELFTEST_RING_VA, ring_kva,
	    MTK_MALI_SELFTEST_RING_SIZE,
	    MTK_MALI_MAP_READ | MTK_MALI_MAP_NOEXEC | MTK_MALI_MAP_UNCACHED);
	if (rc != MTK_MALI_MMU_OK) {
		res.err = MTK_MALI_ST_ERR_USER_VM;
		res.sub_err = rc;
		goto teardown;
	}

	rc = mtk_mali_mmu_vm_map_kva(user_vm, MTK_MALI_SELFTEST_FENCE_VA, fence_kva,
	    MTK_MALI_GPU_PAGE_SIZE,
	    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC | MTK_MALI_MAP_UNCACHED);
	if (rc != MTK_MALI_MMU_OK) {
		res.err = MTK_MALI_ST_ERR_USER_VM;
		res.sub_err = rc;
		goto teardown;
	}

	rc = mtk_mali_mmu_as_enable(cfg->ops, 1u, user_vm, timeout_us);
	if (rc != MTK_MALI_MMU_OK) {
		res.err = MTK_MALI_ST_ERR_USER_VM;
		res.sub_err = rc;
		goto teardown;
	}
	as1_enabled = true;
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 4] OK (AS1 active transtab=0x%016llx ring_pa=0x%llx fence_pa=0x%llx)",
	    (unsigned long long)user_vm->transtab,
	    (unsigned long long)mtk_mali_p2_virt_to_phys(cfg->ops, ring_kva),
	    (unsigned long long)mtk_mali_p2_virt_to_phys(cfg->ops, fence_kva));

	/* Stage 5: Map queue input/output interface pages & optional suspend buffer in MCU AS0 */
	res.reached_stage = MTK_MALI_ST_STAGE_MCU_QIFACE;
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 5] mapping CS0 qiface (0x%llx..0x%llx) & suspend buf (sz=%u) into AS0",
	    (unsigned long long)MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA,
	    (unsigned long long)(MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA + 2u * MTK_MALI_GPU_PAGE_SIZE),
	    (unsigned int)csg0->control->suspend_size);
	qiface_kva = mtk_mali_p2_alloc_wired(cfg->ops, MTK_MALI_HOST_PAGE_SIZE);
	if (qiface_kva == NULL) {
		res.err = MTK_MALI_ST_ERR_QIFACE;
		res.sub_err = MTK_MALI_MMU_ERR_NOMEM;
		goto teardown;
	}
	memset(qiface_kva, 0, MTK_MALI_HOST_PAGE_SIZE);
	mtk_mali_p2_cache_flush_poc(cfg->ops, qiface_kva, 2u * MTK_MALI_GPU_PAGE_SIZE);

	/* Two 4 KiB sub-pages inside 16 KiB host page: +0 = input, +4096 = output */
	rc = mtk_mali_mmu_vm_map_kva(fw->mcu_vm, MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA,
	    qiface_kva, 2u * MTK_MALI_GPU_PAGE_SIZE,
	    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC | MTK_MALI_MAP_UNCACHED);
	if (rc != MTK_MALI_MMU_OK) {
		res.err = MTK_MALI_ST_ERR_QIFACE;
		res.sub_err = rc;
		goto teardown;
	}
	qiface_mapped = true;

	rc = mtk_mali_mmu_flush_region(cfg->ops, 0u, MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA,
	    2u * MTK_MALI_GPU_PAGE_SIZE, MALI_AS_CMD_FLUSH_PT, timeout_us);
	if (rc != MTK_MALI_MMU_OK) {
		res.err = MTK_MALI_ST_ERR_QIFACE;
		res.sub_err = rc;
		goto teardown;
	}

	rb_in = (struct mtk_mali_fw_ringbuf_input *)qiface_kva;
	rb_out = (const struct mtk_mali_fw_ringbuf_output *)((const uint8_t *)qiface_kva + MTK_MALI_GPU_PAGE_SIZE);

	if (csg0->control->suspend_size > 0u) {
		suspend_map_size = (uint32_t)mtk_mali_round_up_size(
		    (size_t)csg0->control->suspend_size, MTK_MALI_GPU_PAGE_SIZE);
		suspend_alloc_size = mtk_mali_round_up_size(
		    (size_t)suspend_map_size, MTK_MALI_HOST_PAGE_SIZE);
		if (suspend_map_size == 0u || suspend_alloc_size == 0u) {
			res.err = MTK_MALI_ST_ERR_QIFACE;
			res.sub_err = MTK_MALI_MMU_ERR_NOMEM;
			goto teardown;
		}
		suspend_kva = mtk_mali_p2_alloc_wired(cfg->ops, suspend_alloc_size);
		if (suspend_kva == NULL) {
			res.err = MTK_MALI_ST_ERR_QIFACE;
			res.sub_err = MTK_MALI_MMU_ERR_NOMEM;
			goto teardown;
		}
		memset(suspend_kva, 0, suspend_alloc_size);
		mtk_mali_p2_cache_flush_poc(cfg->ops, suspend_kva, suspend_map_size);
		rc = mtk_mali_mmu_vm_map_kva(fw->mcu_vm, MTK_MALI_SELFTEST_MCU_SUSPEND_VA,
		    suspend_kva, suspend_map_size,
		    MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE | MTK_MALI_MAP_NOEXEC);
		if (rc != MTK_MALI_MMU_OK) {
			res.err = MTK_MALI_ST_ERR_QIFACE;
			res.sub_err = rc;
			goto teardown;
		}
		suspend_mapped = true;
		suspend_va = MTK_MALI_SELFTEST_MCU_SUSPEND_VA;
		rc = mtk_mali_mmu_flush_region(cfg->ops, 0u, suspend_va,
		    suspend_map_size, MALI_AS_CMD_FLUSH_PT, timeout_us);
		if (rc != MTK_MALI_MMU_OK) {
			res.err = MTK_MALI_ST_ERR_QIFACE;
			res.sub_err = rc;
			goto teardown;
		}
	}

	/* Stage 6: Program CS 0 & CSG 0, ring CSG doorbell, wait for START + ENDPOINT_CONFIG ack */
	res.reached_stage = MTK_MALI_ST_STAGE_CSG_START;
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 6] starting CSG 0 + CS 0 (AS1, db=%u, cores=%u)",
	    (unsigned int)MTK_MALI_SELFTEST_CS_DOORBELL_ID,
	    (unsigned int)selftest_popcount64(cfg->shader_present));
	mtk_mali_plain_wr64(&rb_in->insert, 0ULL);
	mtk_mali_plain_wr64(&rb_in->extract, 0ULL);
	mtk_mali_p2_cache_flush_poc(cfg->ops, rb_in, sizeof(*rb_in));

	mtk_mali_plain_wr64(&cs0->input->ringbuf_base, MTK_MALI_SELFTEST_RING_VA);
	mtk_mali_plain_wr32(&cs0->input->ringbuf_size, MTK_MALI_SELFTEST_RING_SIZE);
	mtk_mali_plain_wr64(&cs0->input->ringbuf_input, MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA);
	mtk_mali_plain_wr64(&cs0->input->ringbuf_output, MTK_MALI_SELFTEST_MCU_QIFACE_OUT_VA);
	mtk_mali_plain_wr32(&cs0->input->config,
	    MALI_CS_CONFIG_PRIORITY(0u) | MALI_CS_CONFIG_DOORBELL(MTK_MALI_SELFTEST_CS_DOORBELL_ID));
	mtk_mali_plain_wr32(&cs0->input->ack_irq_mask, 0xFFFFFFFFu);
	mtk_mali_p2_cache_flush_poc(cfg->ops, cs0->input, sizeof(*cs0->input));
	mtk_mali_fw_update_reqs32(cfg->ops, &cs0->input->req,
	    MALI_CS_IDLE_SYNC_WAIT | MALI_CS_IDLE_EMPTY | MALI_CS_STATE_START,
	    MALI_CS_IDLE_SYNC_WAIT | MALI_CS_IDLE_EMPTY | MALI_CS_STATE_MASK);

	core_count = selftest_popcount64(cfg->shader_present);
	tiler_count = (cfg->tiler_present != 0ULL) ? selftest_popcount64(cfg->tiler_present) : 1u;
	ep_req = (uint64_t)(MALI_CSG_EP_REQ_COMPUTE(core_count) |
	    MALI_CSG_EP_REQ_FRAGMENT(core_count) |
	    MALI_CSG_EP_REQ_TILER(tiler_count) |
	    MALI_CSG_EP_REQ_PRIORITY(0u));

	mtk_mali_plain_wr64(&csg0->input->allow_compute, cfg->shader_present);
	mtk_mali_plain_wr64(&csg0->input->allow_fragment, cfg->shader_present);
	mtk_mali_plain_wr32(&csg0->input->allow_other,
	    (cfg->tiler_present != 0ULL) ? (uint32_t)cfg->tiler_present : 1u);
	mtk_mali_fw_csg_set_endpoint_req(fw, csg0, ep_req);
	mtk_mali_plain_wr64(&csg0->input->suspend_buf, suspend_va);
	mtk_mali_plain_wr64(&csg0->input->protm_suspend_buf, 0ULL);
	mtk_mali_plain_wr32(&csg0->input->config, 1u); /* AS1 */
	mtk_mali_plain_wr32(&csg0->input->ack_irq_mask, 0xFFFFFFFFu);
	mtk_mali_p2_cache_flush_poc(cfg->ops, csg0->input, sizeof(*csg0->input));

	mtk_mali_fw_toggle_reqs32(cfg->ops, &csg0->input->doorbell_req,
	    &csg0->output->doorbell_ack, (1u << 0));
	mtk_mali_fw_update_reqs32(cfg->ops, &csg0->input->req,
	    MALI_CSG_STATE_START, MALI_CSG_STATE_MASK);
	mtk_mali_fw_toggle_reqs32(cfg->ops, &csg0->input->req,
	    &csg0->output->ack, MALI_CSG_ENDPOINT_CONFIG);

	mtk_mali_fw_ring_csg_doorbells(fw, (1u << 0));

	rc = mtk_mali_fw_wait_acks32(cfg->ops, &csg0->input->req, &csg0->output->ack,
	    MALI_CSG_STATE_MASK | MALI_CSG_ENDPOINT_CONFIG, &acked, timeout_us);
	if (rc != MTK_MALI_FW_OK) {
		res.err = MTK_MALI_ST_ERR_CSG_START;
		res.sub_err = rc;
		goto teardown;
	}
	rc = mtk_mali_fw_wait_acks32(cfg->ops, &cs0->input->req, &cs0->output->ack,
	    MALI_CS_STATE_MASK, &acked, timeout_us);
	if (rc != MTK_MALI_FW_OK) {
		res.err = MTK_MALI_ST_ERR_CSG_START;
		res.sub_err = rc;
		goto teardown;
	}
	csg_started = true;
	mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 6] OK (CSG 0 + CS 0 START ACK received)");

	/* Stage 7: Emit Valhall CSF stream, update cs_insert, ring CS doorbell (1), poll extract */
	res.reached_stage = MTK_MALI_ST_STAGE_EXEC_SYNC;
	latest_flush = mtk_mali_p2_rd32(cfg->ops, MALI_CSF_GPU_LATEST_FLUSH_ID);
	rc = mtk_mali_csf_build_sync_stream(insns, fw->cs_reg_count, latest_flush,
	    MTK_MALI_SELFTEST_FENCE_VA);
	if (rc != MTK_MALI_ST_OK) {
		res.err = MTK_MALI_ST_ERR_INVAL;
		res.sub_err = rc;
		goto teardown;
	}

	memcpy(ring_kva, insns, sizeof(insns));
	mtk_mali_p2_cache_flush_poc(cfg->ops, ring_kva, sizeof(insns));

	res.cs_insert = (uint64_t)MTK_MALI_SELFTEST_STREAM_BYTES;
	mtk_mali_plain_wr64(&rb_in->insert, res.cs_insert);
	mtk_mali_dsb_sy();
	mtk_mali_p2_cache_flush_poc(cfg->ops, rb_in, sizeof(*rb_in));

	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 7] submitting MOVE32+FLUSH_CACHE2+MOVE48+SYNC_ADD64 (insert=%llu, flush_id=0x%08x, db=%u)",
	    (unsigned long long)res.cs_insert, (unsigned int)latest_flush,
	    (unsigned int)MTK_MALI_SELFTEST_CS_DOORBELL_ID);
	mtk_mali_fw_ring_doorbell(cfg->ops, MTK_MALI_SELFTEST_CS_DOORBELL_ID);

	{
		uint64_t start_us = mtk_mali_p2_now_us(cfg->ops);
		uint32_t elapsed_polls = 0u;
		bool done = false;

		for (;;) {
			uint32_t cs_fatal;
			uint32_t cs_fault;
			uint64_t cur_extract;

			mtk_mali_p2_cache_inv_poc(cfg->ops, cs0->output, sizeof(*cs0->output));
			cs_fatal = mtk_mali_plain_rd32(&cs0->output->fatal);
			cs_fault = mtk_mali_plain_rd32(&cs0->output->fault);
			if (cs_fatal != 0u) {
				res.cs_fatal = cs_fatal;
				res.err = MTK_MALI_ST_ERR_CS_FATAL;
				goto teardown;
			}
			if (cs_fault != 0u) {
				res.cs_fault = cs_fault;
				res.err = MTK_MALI_ST_ERR_CS_FAULT;
				goto teardown;
			}

			mtk_mali_p2_cache_inv_poc(cfg->ops, rb_out, sizeof(*rb_out));
			cur_extract = mtk_mali_plain_rd64(&rb_out->extract);
			res.cs_extract = cur_extract;
			if (cur_extract == res.cs_insert) {
				done = true;
				break;
			}

			if (cfg->ops->now_us != NULL) {
				if ((mtk_mali_p2_now_us(cfg->ops) - start_us) >= (uint64_t)timeout_us) {
					break;
				}
			} else if (elapsed_polls * 10u >= timeout_us) {
				break;
			}
			mtk_mali_p2_delay_us(cfg->ops, 10u);
			elapsed_polls++;
		}

		if (!done) {
			res.err = MTK_MALI_ST_ERR_EXEC_TIMEOUT;
			goto teardown;
		}
	}

	/* Stage 8: Invalidate PoC D-cache and verify *fence == 1 + capture JOB_INT */
	res.reached_stage = MTK_MALI_ST_STAGE_VERIFY_FENCE;
	res.job_int_raw = mtk_mali_p2_rd32(cfg->ops, MALI_JOB_INT_RAWSTAT);
	if ((res.job_int_raw & MALI_JOB_INT_CSG_IF(0u)) != 0u) {
		mtk_mali_p2_wr32(cfg->ops, MALI_JOB_INT_CLEAR, MALI_JOB_INT_CSG_IF(0u));
	}

	mtk_mali_p2_cache_inv_poc(cfg->ops, fence_kva, 64u);
	res.fence_after = mtk_mali_plain_rd64((const volatile uint64_t *)fence_kva);
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Stage 8] cs_extract=%llu/%llu fence=%llu->%llu JOB_INT_RAW=0x%08x",
	    (unsigned long long)res.cs_extract, (unsigned long long)res.cs_insert,
	    (unsigned long long)res.fence_before, (unsigned long long)res.fence_after,
	    (unsigned int)res.job_int_raw);
	if (res.fence_after != 1ULL) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Stage 8] FAIL: fence mismatch (expected 1, got %llu)",
		    (unsigned long long)res.fence_after);
		res.err = MTK_MALI_ST_ERR_FENCE_MISMATCH;
		goto teardown;
	}

	res.reached_stage = MTK_MALI_ST_STAGE_TEARDOWN;

teardown:
	/* Reverse-order teardown: CS -> CSG -> AS0 qiface/suspend -> AS1 -> MCU -> AS0 -> L2 -> GPUEB */
	mtk_mali_p2_logf(cfg->ops,
	    "mtk-mali-p2: [Teardown] starting clean unwind (stage=%d err=%d sub_err=%d fault=0x%x fatal=0x%x)",
	    (int)res.reached_stage, (int)res.err, res.sub_err,
	    (unsigned int)res.cs_fault, (unsigned int)res.cs_fatal);
	if (csg_started && cs0 != NULL && csg0 != NULL) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] stopping CS 0 and terminating CSG 0");
		mtk_mali_fw_update_reqs32(cfg->ops, &cs0->input->req,
		    MALI_CS_STATE_STOP, MALI_CS_STATE_MASK);
		mtk_mali_fw_update_reqs32(cfg->ops, &csg0->input->req,
		    MALI_CSG_STATE_TERMINATE, MALI_CSG_STATE_MASK);
		mtk_mali_fw_ring_csg_doorbells(fw, (1u << 0));

		if (mtk_mali_fw_wait_acks32(cfg->ops, &csg0->input->req, &csg0->output->ack,
		    MALI_CSG_STATE_MASK, &acked, timeout_us) == MTK_MALI_FW_OK) {
			res.csg_terminated = true;
		} else {
			teardown_failed = true;
		}
	}

	if (suspend_mapped && fw->mcu_vm != NULL) {
		(void)mtk_mali_mmu_vm_unmap_pages(fw->mcu_vm, suspend_va, suspend_map_size, NULL);
		(void)mtk_mali_mmu_flush_region(cfg->ops, 0u, suspend_va, suspend_map_size,
		    MALI_AS_CMD_FLUSH_MEM, timeout_us);
	}
	if (suspend_kva != NULL) {
		mtk_mali_p2_free_wired(cfg->ops, suspend_kva, suspend_alloc_size);
	}

	if (qiface_mapped && fw->mcu_vm != NULL) {
		(void)mtk_mali_mmu_vm_unmap_pages(fw->mcu_vm, MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA,
		    2u * MTK_MALI_GPU_PAGE_SIZE, NULL);
		(void)mtk_mali_mmu_flush_region(cfg->ops, 0u, MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA,
		    2u * MTK_MALI_GPU_PAGE_SIZE, MALI_AS_CMD_FLUSH_MEM, timeout_us);
	}
	if (qiface_kva != NULL) {
		mtk_mali_p2_free_wired(cfg->ops, qiface_kva, MTK_MALI_HOST_PAGE_SIZE);
	}

	if (as1_enabled) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] flushing GPU caches & disabling AS1");
		if (mtk_mali_mmu_as_disable(cfg->ops, 1u, user_vm, true, timeout_us) == MTK_MALI_MMU_OK) {
			res.as1_disabled = true;
		} else {
			teardown_failed = true;
		}
	}
	if (user_vm != NULL) {
		mtk_mali_mmu_vm_destroy(user_vm);
	}
	if (fence_kva != NULL) {
		mtk_mali_p2_free_wired(cfg->ops, fence_kva, MTK_MALI_HOST_PAGE_SIZE);
	}
	if (ring_kva != NULL) {
		mtk_mali_p2_free_wired(cfg->ops, ring_kva, MTK_MALI_HOST_PAGE_SIZE);
	}

	if (fw_loaded) {
		res.mcu_status = mtk_mali_p2_rd32(cfg->ops, MALI_MCU_STATUS);
		if (mtk_mali_fw_halt(fw, timeout_us) == MTK_MALI_FW_OK) {
			res.mcu_halted = true;
		} else {
			teardown_failed = true;
		}
		mtk_mali_fw_unload(fw, true);
	}
	if (fw != NULL) {
		mtk_mali_p2_free_meta(cfg->ops, fw, sizeof(*fw));
		fw = NULL;
	}

	if (cfg->teardown_l2_and_gpueb) {
		mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] powering OFF L2 (L2_PWROFF=1)");
		if (selftest_l2_power_off(cfg->ops, 20000u) == 0) {
			res.l2_powered_off = true;
			mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] L2 OFF OK");
		} else {
			mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] FAIL: L2_PWROFF timeout");
			teardown_failed = true;
		}
		if (cfg->ops->gpueb_power_off != NULL) {
			mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] invoking GPUEB CMD_POWER_CONTROL(0)");
			if (cfg->ops->gpueb_power_off(cfg->ops->ctx) == 0) {
				res.gpueb_powered_off = true;
			} else {
				mtk_mali_p2_logf(cfg->ops, "mtk-mali-p2: [Teardown] FAIL: GPUEB power-off failed");
				teardown_failed = true;
			}
		}
	}

	if (res.err == MTK_MALI_ST_OK) {
		if (teardown_failed) {
			res.err = MTK_MALI_ST_ERR_TEARDOWN;
		} else {
			res.reached_stage = MTK_MALI_ST_STAGE_PASS;
		}
	}

	if (out_res != NULL) {
		*out_res = res;
	}
	return res.err;
}

int
mtk_mali_csf_run_selftest(const struct mtk_mali_csf_selftest_cfg *cfg,
    struct mtk_mali_csf_selftest_result *out_res)
{
	return mtk_mali_csf_selftest_run(cfg, out_res);
}
