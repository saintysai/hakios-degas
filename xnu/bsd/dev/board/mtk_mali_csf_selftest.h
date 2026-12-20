/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Phase 2 Hardware Fence Self-Test
 *
 * Exercises end-to-end:
 *   AS0 MCU VM + mali_csffw.bin -> MCU boot + GLB handshake -> AS1 48-bit User VM ->
 *   CSG 0 + CS 0 start -> Valhall CSF 64-bit instruction stream (MOVE32/FLUSH_CACHE2/
 *   WAIT/MOVE48/SYNC_ADD64/ERROR_BARRIER/NOP) -> *fence 0 -> 1 -> clean teardown
 *   (CS -> CSG -> AS1 -> MCU -> AS0 -> L2 -> GPUEB CMD_POWER_CONTROL(0)).
 *
 * CSF 64-bit instruction encodings verified verbatim against:
 *   - Mesa src/panfrost/genxml/v10.xml (CS Opcode, CS Flush Mode, CS Other Flush Mode, CS Sync Scope)
 *   - upstream/linux-degas-01/drivers/gpu/drm/panthor/panthor_sched.c (prepare_job_instrs)
 */

#ifndef _HAKIOS_MTK_MALI_CSF_SELFTEST_H_
#define _HAKIOS_MTK_MALI_CSF_SELFTEST_H_

#include "mtk_mali_fw.h"

/* Valhall Arch 10/11 CSF 64-bit Instruction Opcodes (Mesa v10.xml CS Opcode enum) */
#define MALI_CSF_OP_NOP                       0u
#define MALI_CSF_OP_MOVE48                    1u
#define MALI_CSF_OP_MOVE32                    2u
#define MALI_CSF_OP_WAIT                      3u
#define MALI_CSF_OP_FLUSH_CACHE2              36u
#define MALI_CSF_OP_ERROR_BARRIER             47u
#define MALI_CSF_OP_SYNC_ADD64                51u

/* CS Flush Mode / Other Flush Mode / Sync Scope (Mesa v10.xml) */
#define MALI_CSF_FLUSH_NONE                   0u
#define MALI_CSF_FLUSH_CLEAN                  1u
#define MALI_CSF_FLUSH_CLEAN_INV              3u
#define MALI_CSF_OTHER_FLUSH_NONE             0u
#define MALI_CSF_OTHER_FLUSH_INV              2u
#define MALI_CSF_SYNC_SCOPE_SYSTEM            0u
#define MALI_CSF_SYNC_SCOPE_CSG               2u

static inline uint64_t
mali_csf_insn_nop(void)
{
	return 0ULL;
}

static inline uint64_t
mali_csf_insn_move48(uint8_t dst_reg, uint64_t imm48)
{
	return ((uint64_t)MALI_CSF_OP_MOVE48 << 56) |
	       ((uint64_t)dst_reg << 48) |
	       (imm48 & 0x0000FFFFFFFFFFFFULL);
}

static inline uint64_t
mali_csf_insn_move32(uint8_t dst_reg, uint32_t imm32)
{
	return ((uint64_t)MALI_CSF_OP_MOVE32 << 56) |
	       ((uint64_t)dst_reg << 48) |
	       (uint64_t)imm32;
}

static inline uint64_t
mali_csf_insn_wait(uint16_t wait_mask)
{
	return ((uint64_t)MALI_CSF_OP_WAIT << 56) |
	       ((uint64_t)wait_mask << 16);
}

static inline uint64_t
mali_csf_insn_flush_cache2(uint8_t latest_flush_reg, uint8_t signal_slot,
    uint16_t wait_mask, uint8_t l2_mode, uint8_t lsc_mode, uint8_t other_mode)
{
	return ((uint64_t)MALI_CSF_OP_FLUSH_CACHE2 << 56) |
	       (((uint64_t)signal_slot & 0xFULL) << 48) |
	       ((uint64_t)latest_flush_reg << 40) |
	       ((uint64_t)wait_mask << 16) |
	       (((uint64_t)other_mode & 0xFULL) << 8) |
	       (((uint64_t)lsc_mode & 0xFULL) << 4) |
	       ((uint64_t)l2_mode & 0xFULL);
}

static inline uint64_t
mali_csf_insn_sync_add64(uint8_t addr_reg, uint8_t data_reg, uint8_t signal_slot,
    uint16_t wait_mask, uint8_t scope, bool error_propagate)
{
	return ((uint64_t)MALI_CSF_OP_SYNC_ADD64 << 56) |
	       (((uint64_t)signal_slot & 0xFULL) << 48) |
	       ((uint64_t)addr_reg << 40) |
	       ((uint64_t)data_reg << 32) |
	       ((uint64_t)wait_mask << 16) |
	       (((uint64_t)scope & 0x3ULL) << 1) |
	       (error_propagate ? 1ULL : 0ULL);
}

static inline uint64_t
mali_csf_insn_error_barrier(void)
{
	return ((uint64_t)MALI_CSF_OP_ERROR_BARRIER << 56);
}

/* Self-test VA layout */
#define MTK_MALI_SELFTEST_RING_VA             0x0000000100000000ULL /* 48-bit user VA (AS1) */
#define MTK_MALI_SELFTEST_FENCE_VA            0x0000000100010000ULL /* 48-bit user VA (AS1) */
#define MTK_MALI_SELFTEST_RING_SIZE           4096u
#define MTK_MALI_SELFTEST_MCU_QIFACE_IN_VA    0x04010000ULL         /* MCU AS0 shared range */
#define MTK_MALI_SELFTEST_MCU_QIFACE_OUT_VA   0x04011000ULL         /* MCU AS0 shared range */
#define MTK_MALI_SELFTEST_MCU_SUSPEND_VA      0x04020000ULL         /* MCU AS0 shared range */
#define MTK_MALI_SELFTEST_CS_DOORBELL_ID      1u                    /* csg_slot(0) + 1 */
#define MTK_MALI_SELFTEST_STREAM_INSN_COUNT   16u                   /* 128 B = 2 cachelines */
#define MTK_MALI_SELFTEST_STREAM_BYTES        (MTK_MALI_SELFTEST_STREAM_INSN_COUNT * 8u)

enum mtk_mali_selftest_stage {
	MTK_MALI_ST_STAGE_NONE          = 0,
	MTK_MALI_ST_STAGE_HW_FEATURES   = 1,
	MTK_MALI_ST_STAGE_FW_LOAD       = 2,
	MTK_MALI_ST_STAGE_MCU_BOOT      = 3,
	MTK_MALI_ST_STAGE_USER_VM       = 4,
	MTK_MALI_ST_STAGE_MCU_QIFACE    = 5,
	MTK_MALI_ST_STAGE_CSG_START     = 6,
	MTK_MALI_ST_STAGE_EXEC_SYNC     = 7,
	MTK_MALI_ST_STAGE_VERIFY_FENCE  = 8,
	MTK_MALI_ST_STAGE_TEARDOWN      = 9,
	MTK_MALI_ST_STAGE_PASS          = 10,
};

enum mtk_mali_selftest_err {
	MTK_MALI_ST_OK                  = 0,
	MTK_MALI_ST_ERR_INVAL           = -1,
	MTK_MALI_ST_ERR_MMU_FEATURES    = -2,
	MTK_MALI_ST_ERR_FW_LOAD         = -3,
	MTK_MALI_ST_ERR_MCU_BOOT        = -4,
	MTK_MALI_ST_ERR_USER_VM         = -5,
	MTK_MALI_ST_ERR_QIFACE          = -6,
	MTK_MALI_ST_ERR_CSG_START       = -7,
	MTK_MALI_ST_ERR_CS_FAULT        = -8,
	MTK_MALI_ST_ERR_CS_FATAL        = -9,
	MTK_MALI_ST_ERR_EXEC_TIMEOUT    = -10,
	MTK_MALI_ST_ERR_FENCE_MISMATCH  = -11,
	MTK_MALI_ST_ERR_TEARDOWN        = -12,
};

struct mtk_mali_csf_selftest_cfg {
	const struct mtk_mali_p2_ops *ops;
	const uint8_t                *fw_data;
	size_t                        fw_size;
	uint32_t                      gpu_id;         /* Live GPU_ID (optional metadata) */
	uint32_t                      mmu_features;   /* Live GPU_MMU_FEATURES (0=read MMIO) */
	uint32_t                      as_present;     /* Live GPU_AS_PRESENT (0=read MMIO) */
	uint64_t                      shader_present; /* GPUEB 0x00130013 override */
	uint64_t                      tiler_present;  /* 0x1 on Mali-G615 */
	uint32_t                      cntfrq_hz;      /* 13000000 Hz on MT6897 */
	uint32_t                      timeout_us;
	bool                          teardown_l2_and_gpueb;
};

struct mtk_mali_csf_selftest_result {
	enum mtk_mali_selftest_err   err;
	enum mtk_mali_selftest_stage reached_stage;
	int                          sub_err;

	uint32_t va_bits;
	uint32_t pa_bits;
	uint32_t as_present;
	uint32_t iface_version;
	uint32_t group_num;
	uint32_t stream_num;
	uint32_t cs_reg_count;

	uint64_t ring_va;
	uint64_t fence_va;
	uint64_t fence_before;
	uint64_t fence_after;
	uint64_t cs_insert;
	uint64_t cs_extract;
	uint32_t job_int_raw;
	uint32_t mcu_status;
	uint32_t cs_fault;
	uint32_t cs_fatal;

	bool     csg_terminated;
	bool     as1_disabled;
	bool     mcu_halted;
	bool     l2_powered_off;
	bool     gpueb_powered_off;
};

int mtk_mali_csf_build_sync_stream(uint64_t out_insns[MTK_MALI_SELFTEST_STREAM_INSN_COUNT],
    uint32_t cs_reg_count, uint32_t latest_flush_id, uint64_t fence_va);

int mtk_mali_csf_selftest_run(const struct mtk_mali_csf_selftest_cfg *cfg,
    struct mtk_mali_csf_selftest_result *out_res);
int mtk_mali_csf_run_selftest(const struct mtk_mali_csf_selftest_cfg *cfg,
    struct mtk_mali_csf_selftest_result *out_res);

#endif /* _HAKIOS_MTK_MALI_CSF_SELFTEST_H_ */
