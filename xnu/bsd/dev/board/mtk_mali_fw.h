/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) Firmware Parser,
 * MCU AS0 Loader, and Global (GLB) / CSG / CS Interface Manager.
 *
 * Register offsets, TLV encoding, and shared interface layouts verified verbatim against:
 *   - upstream/linux-degas-01/drivers/gpu/drm/panthor/{panthor_fw.h,panthor_fw.c,panthor_fw_regs.h}
 *   - Xiaomi 14T stock /vendor/firmware/mali_csffw.bin (290,816 B, CSF FW 2.5.0, fmt 0.3)
 */

#ifndef _HAKIOS_MTK_MALI_FW_H_
#define _HAKIOS_MTK_MALI_FW_H_

#include "mtk_mali_mmu.h"

/* MCU / JOB / Doorbell registers (relative to Mali MMIO base 0x13000000, panthor_fw_regs.h) */
#ifndef MALI_MCU_CONTROL_BASE
#define MALI_MCU_CONTROL_BASE                 0x0700u
#endif
#ifndef MALI_MCU_CONTROL
#define MALI_MCU_CONTROL                      (MALI_MCU_CONTROL_BASE + 0x00u)
#endif
#ifndef MALI_MCU_CONTROL_DISABLE
#define MALI_MCU_CONTROL_DISABLE              0u
#endif
#ifndef MALI_MCU_CONTROL_ENABLE
#define MALI_MCU_CONTROL_ENABLE               1u
#endif
#ifndef MALI_MCU_CONTROL_AUTO
#define MALI_MCU_CONTROL_AUTO                 2u
#endif

#ifndef MALI_MCU_STATUS
#define MALI_MCU_STATUS                       (MALI_MCU_CONTROL_BASE + 0x04u)
#endif
#ifndef MALI_MCU_STATUS_DISABLED
#define MALI_MCU_STATUS_DISABLED              0u
#endif
#ifndef MALI_MCU_STATUS_ENABLED
#define MALI_MCU_STATUS_ENABLED               1u
#endif
#ifndef MALI_MCU_STATUS_HALT
#define MALI_MCU_STATUS_HALT                  2u
#endif
#ifndef MALI_MCU_STATUS_FATAL
#define MALI_MCU_STATUS_FATAL                 3u
#endif

#ifndef MALI_JOB_INT_BASE
#define MALI_JOB_INT_BASE                     0x1000u
#endif
#ifndef MALI_JOB_INT_RAWSTAT
#define MALI_JOB_INT_RAWSTAT                  (MALI_JOB_INT_BASE + 0x00u)
#endif
#ifndef MALI_JOB_INT_CLEAR
#define MALI_JOB_INT_CLEAR                    (MALI_JOB_INT_BASE + 0x04u)
#endif
#ifndef MALI_JOB_INT_MASK
#define MALI_JOB_INT_MASK                     (MALI_JOB_INT_BASE + 0x08u)
#endif
#ifndef MALI_JOB_INT_STAT
#define MALI_JOB_INT_STAT                     (MALI_JOB_INT_BASE + 0x0Cu)
#endif
#define MALI_JOB_INT_GLOBAL_IF                (1u << 31)
#define MALI_JOB_INT_CSG_IF(x)                (1u << (x))

#ifndef MALI_CSF_GPU_LATEST_FLUSH_ID
#define MALI_CSF_GPU_LATEST_FLUSH_ID          0x10000u
#endif
#define MALI_CSF_DOORBELL(i)                  (0x80000u + ((uint32_t)(i) * 0x10000u))
#define MALI_CSF_GLB_DOORBELL_ID              0u

/* CSF binary format constants (panthor_fw.c:42-145) */
#define MALI_CSF_FW_BINARY_MAGIC              0xC3F13A6Eu
#define MALI_CSF_FW_BINARY_MAJOR_MAX          0u

#define MALI_CSF_FW_ENTRY_TYPE(ehdr)          ((ehdr) & 0xFFu)
#define MALI_CSF_FW_ENTRY_SIZE(ehdr)          (((ehdr) >> 8) & 0xFFu)
#define MALI_CSF_FW_ENTRY_UPDATE              (1u << 30)
#define MALI_CSF_FW_ENTRY_OPTIONAL            (1u << 31)

enum mtk_mali_fw_entry_type {
	MALI_CSF_FW_ENTRY_IFACE             = 0u,
	MALI_CSF_FW_ENTRY_CONFIG            = 1u,
	MALI_CSF_FW_ENTRY_FUTF_TEST         = 2u,
	MALI_CSF_FW_ENTRY_TRACE_BUFFER      = 3u,
	MALI_CSF_FW_ENTRY_TIMELINE_METADATA = 4u,
	MALI_CSF_FW_ENTRY_BUILD_INFO        = 6u,
};

#define MALI_CSF_IFACE_RD                     (1u << 0)
#define MALI_CSF_IFACE_WR                     (1u << 1)
#define MALI_CSF_IFACE_EX                     (1u << 2)
#define MALI_CSF_IFACE_CACHE_NONE             (0u << 3)
#define MALI_CSF_IFACE_CACHE_CACHED           (1u << 3)
#define MALI_CSF_IFACE_CACHE_UNCACHED_COH     (2u << 3)
#define MALI_CSF_IFACE_CACHE_CACHED_COH       (3u << 3)
#define MALI_CSF_IFACE_CACHE_MASK             (3u << 3)
#define MALI_CSF_IFACE_PROT                   (1u << 5)
#define MALI_CSF_IFACE_SHARED                 (1u << 30)
#define MALI_CSF_IFACE_ZERO                   (1u << 31)

#define MALI_CSF_IFACE_SUPPORTED_FLAGS        \
	(MALI_CSF_IFACE_RD | MALI_CSF_IFACE_WR | MALI_CSF_IFACE_EX | \
	 MALI_CSF_IFACE_CACHE_MASK | MALI_CSF_IFACE_PROT | \
	 MALI_CSF_IFACE_SHARED | MALI_CSF_IFACE_ZERO)

#define MALI_CSF_MCU_SHARED_REGION_START      0x04000000ULL
#define MALI_CSF_MCU_SHARED_REGION_SIZE       0x04000000ULL
#define MALI_CSF_GROUP_CONTROL_OFFSET         0x1000u
#define MALI_CSF_STREAM_CONTROL_OFFSET        0x40u
#define MALI_CSF_UNPRESERVED_REG_COUNT        4u

#define MALI_CSF_MIN_CSGS                     3u
#define MALI_CSF_MAX_CSGS                     31u
#define MALI_CSF_MIN_CS_PER_CSG               8u
#define MALI_CSF_MAX_CS_PER_CSG               32u

#define MALI_CSF_IFACE_VERSION(maj, min, pat) \
	((((uint32_t)(maj)) << 24) | (((uint32_t)(min)) << 16) | ((uint32_t)(pat)))
#define MALI_CSF_IFACE_VER_MAJOR(v)           ((v) >> 24)
#define MALI_CSF_IFACE_VER_MINOR(v)           (((v) >> 16) & 0xFFu)
#define MALI_CSF_IFACE_VER_PATCH(v)           ((v) & 0xFFFFu)

/* Global interface request/event bits (panthor_fw.h:430-467) */
#define MALI_GLB_HALT                         (1u << 0)
#define MALI_GLB_CFG_PROGRESS_TIMER           (1u << 1)
#define MALI_GLB_CFG_ALLOC_EN                 (1u << 2)
#define MALI_GLB_CFG_POWEROFF_TIMER           (1u << 3)
#define MALI_GLB_PROTM_ENTER                  (1u << 4)
#define MALI_GLB_PERFCNT_EN                   (1u << 5)
#define MALI_GLB_PERFCNT_SAMPLE               (1u << 6)
#define MALI_GLB_COUNTER_EN                   (1u << 7)
#define MALI_GLB_PING                         (1u << 8)
#define MALI_GLB_FWCFG_UPDATE                 (1u << 9)
#define MALI_GLB_IDLE_EN                      (1u << 10)
#define MALI_GLB_STATE_MASK                   (0x7u << 12)
#define MALI_GLB_STATE_ACTIVE                 0u
#define MALI_GLB_STATE_HALT                   1u
#define MALI_GLB_STATE_SLEEP                  2u
#define MALI_GLB_STATE_SUSPEND                3u
#define MALI_GLB_STATE(x)                     (((uint32_t)(x) << 12) & MALI_GLB_STATE_MASK)
#define MALI_GLB_STATE_GET(x)                 (((x) & MALI_GLB_STATE_MASK) >> 12)
#define MALI_GLB_IDLE                         (1u << 26)
#define MALI_GLB_REQ_MASK                     0x000007FFu

#define MALI_GLB_TIMER_VAL(x)                 ((uint32_t)(x) & 0x7FFFFFFFu)
#define MALI_GLB_TIMER_SOURCE_GPU_COUNTER     (1u << 31)

/* Default timers matching panthor_fw.c:35-38 and Xiaomi 14T 13 MHz arch timer */
#define MALI_CSF_PROGRESS_TIMEOUT_CYCLES      (5ULL * 500ULL * 1024ULL * 1024ULL)
#define MALI_CSF_PROGRESS_TIMEOUT_SCALE_SHIFT 10u
#define MALI_CSF_IDLE_HYSTERESIS_US           800u
#define MALI_CSF_PWROFF_HYSTERESIS_US         10000u
#define MALI_CSF_DEFAULT_CNTFRQ_HZ            13000000u

/* CSG interface request/event bits (panthor_fw.h:362-396) */
#define MALI_CSG_STATE_MASK                   0x7u
#define MALI_CSG_STATE_TERMINATE              0u
#define MALI_CSG_STATE_START                  1u
#define MALI_CSG_STATE_SUSPEND                2u
#define MALI_CSG_STATE_RESUME                 3u
#define MALI_CSG_ENDPOINT_CONFIG              (1u << 4)
#define MALI_CSG_STATUS_UPDATE                (1u << 5)
#define MALI_CSG_SYNC_UPDATE                  (1u << 28)
#define MALI_CSG_IDLE                         (1u << 29)
#define MALI_CSG_DOORBELL                     (1u << 30)
#define MALI_CSG_PROGRESS_TIMER_EVENT         (1u << 31)
#define MALI_CSG_REQ_MASK                     (MALI_CSG_STATE_MASK | MALI_CSG_ENDPOINT_CONFIG | MALI_CSG_STATUS_UPDATE)

#define MALI_CSG_EP_REQ_COMPUTE(x)            ((uint32_t)(x) & 0xFFu)
#define MALI_CSG_EP_REQ_FRAGMENT(x)           (((uint32_t)(x) & 0xFFu) << 8)
#define MALI_CSG_EP_REQ_TILER(x)              (((uint32_t)(x) & 0x0Fu) << 16)
#define MALI_CSG_EP_REQ_PRIORITY(x)           (((uint32_t)(x) & 0x0Fu) << 28)

/* CS interface request/event bits (panthor_fw.h:250-287) */
#define MALI_CS_FEATURES_WORK_REGS(x)         (((x) & 0xFFu) + 1u)
#define MALI_CS_FEATURES_SCOREBOARDS(x)       (((x) >> 8) & 0xFFu)
#define MALI_CS_FEATURES_COMPUTE              (1u << 16)
#define MALI_CS_FEATURES_FRAGMENT             (1u << 17)
#define MALI_CS_FEATURES_TILER                (1u << 18)

#define MALI_CS_STATE_MASK                    0x7u
#define MALI_CS_STATE_STOP                    0u
#define MALI_CS_STATE_START                   1u
#define MALI_CS_EXTRACT_EVENT                 (1u << 4)
#define MALI_CS_IDLE_SYNC_WAIT                (1u << 8)
#define MALI_CS_IDLE_PROTM_PENDING            (1u << 9)
#define MALI_CS_IDLE_EMPTY                    (1u << 10)
#define MALI_CS_IDLE_RESOURCE_REQ             (1u << 11)
#define MALI_CS_FATAL                         (1u << 30)
#define MALI_CS_FAULT                         (1u << 31)

#define MALI_CS_CONFIG_PRIORITY(x)            ((uint32_t)(x) & 0x0Fu)
#define MALI_CS_CONFIG_DOORBELL(x)            (((uint32_t)(x) & 0xFFu) << 8)

/* On-disk binary header structs */
struct mtk_mali_fw_binary_hdr {
	uint32_t magic;
	uint8_t  minor;
	uint8_t  major;
	uint16_t padding1;
	uint32_t version_hash;
	uint32_t padding2;
	uint32_t size;
};

struct mtk_mali_fw_section_entry_hdr {
	uint32_t flags;
	uint32_t va_start;
	uint32_t va_end;
	uint32_t data_start;
	uint32_t data_end;
};

struct mtk_mali_fw_meta_entry_hdr {
	uint32_t meta_start;
	uint32_t meta_size;
};

/* Shared-memory CSF ABI structures (verbatim panthor_fw.h) */
struct mtk_mali_fw_ringbuf_input {
	uint64_t insert;
	uint64_t extract;
};

struct mtk_mali_fw_ringbuf_output {
	uint64_t extract;
	uint32_t active;
	uint32_t reserved;
};

struct mtk_mali_fw_cs_control {
	uint32_t features;
	uint32_t input_va;
	uint32_t output_va;
};

struct mtk_mali_fw_cs_input {
	uint32_t req;
	uint32_t config;
	uint32_t reserved1;
	uint32_t ack_irq_mask;
	uint64_t ringbuf_base;
	uint32_t ringbuf_size;
	uint32_t reserved2;
	uint64_t heap_start;
	uint64_t heap_end;
	uint64_t ringbuf_input;
	uint64_t ringbuf_output;
	uint32_t instr_config;
	uint32_t instrbuf_size;
	uint64_t instrbuf_base;
	uint64_t instrbuf_offset_ptr;
};

struct mtk_mali_fw_cs_output {
	uint32_t ack;
	uint32_t reserved1[15];
	uint64_t status_cmd_ptr;
	uint32_t status_wait;
	uint32_t status_req_resource;
	uint64_t status_wait_sync_ptr;
	uint32_t status_wait_sync_value;
	uint32_t status_scoreboards;
	uint32_t status_blocked_reason;
	uint32_t status_wait_sync_value_hi;
	uint32_t reserved2[6];
	uint32_t fault;
	uint32_t fatal;
	uint64_t fault_info;
	uint64_t fatal_info;
	uint32_t reserved3[10];
	uint32_t heap_vt_start;
	uint32_t heap_vt_end;
	uint32_t reserved4;
	uint32_t heap_frag_end;
	uint64_t heap_address;
};

struct mtk_mali_fw_csg_control {
	uint32_t features;
	uint32_t input_va;
	uint32_t output_va;
	uint32_t suspend_size;
	uint32_t protm_suspend_size;
	uint32_t stream_num;
	uint32_t stream_stride;
};

struct mtk_mali_fw_csg_input {
	uint32_t req;
	uint32_t ack_irq_mask;
	uint32_t doorbell_req;
	uint32_t cs_irq_ack;
	uint32_t reserved1[4];
	uint64_t allow_compute;
	uint64_t allow_fragment;
	uint32_t allow_other;
	uint32_t endpoint_req;
	uint64_t endpoint_req2;
	uint64_t suspend_buf;
	uint64_t protm_suspend_buf;
	uint32_t config;
	uint32_t iter_trace_config;
};

struct mtk_mali_fw_csg_output {
	uint32_t ack;
	uint32_t reserved1;
	uint32_t doorbell_ack;
	uint32_t cs_irq_req;
	uint32_t status_endpoint_current;
	uint32_t status_endpoint_req;
	uint32_t status_state;
	uint32_t resource_dep;
};

struct mtk_mali_fw_glb_control {
	uint32_t version;
	uint32_t features;
	uint32_t input_va;
	uint32_t output_va;
	uint32_t group_num;
	uint32_t group_stride;
	uint32_t perfcnt_size;
	uint32_t instr_features;
	uint32_t perfcnt_features;
};

struct mtk_mali_fw_glb_input {
	uint32_t req;
	uint32_t ack_irq_mask;
	uint32_t doorbell_req;
	uint32_t reserved1;
	uint32_t progress_timer;
	uint32_t poweroff_timer;
	uint64_t core_en_mask;
	uint32_t reserved2;
	uint32_t perfcnt_as;
	uint64_t perfcnt_base;
	uint32_t perfcnt_extract;
	uint32_t reserved3[3];
	uint32_t perfcnt_config;
	uint32_t perfcnt_csg_select;
	uint32_t perfcnt_fw_enable;
	uint32_t perfcnt_csg_enable;
	uint32_t perfcnt_csf_enable;
	uint32_t perfcnt_shader_enable;
	uint32_t perfcnt_tiler_enable;
	uint32_t perfcnt_mmu_l2_enable;
	uint32_t reserved4[8];
	uint32_t idle_timer;
};

struct mtk_mali_fw_glb_output {
	uint32_t ack;
	uint32_t reserved1;
	uint32_t doorbell_ack;
	uint32_t reserved2;
	uint32_t halt_status;
	uint32_t perfcnt_status;
	uint32_t perfcnt_insert;
};

_Static_assert(sizeof(struct mtk_mali_fw_binary_hdr) == 20u, "fw binary hdr size");
_Static_assert(sizeof(struct mtk_mali_fw_section_entry_hdr) == 20u, "fw section hdr size");
_Static_assert(offsetof(struct mtk_mali_fw_glb_input, core_en_mask) == 0x18u, "glb core_en_mask");
_Static_assert(offsetof(struct mtk_mali_fw_glb_input, idle_timer) == 0x80u, "glb idle_timer");
_Static_assert(offsetof(struct mtk_mali_fw_glb_output, halt_status) == 0x10u, "glb halt_status");
_Static_assert(offsetof(struct mtk_mali_fw_csg_input, allow_compute) == 0x20u, "csg allow_compute");
_Static_assert(offsetof(struct mtk_mali_fw_csg_input, endpoint_req) == 0x34u, "csg endpoint_req");
_Static_assert(offsetof(struct mtk_mali_fw_csg_input, config) == 0x50u, "csg config");
_Static_assert(offsetof(struct mtk_mali_fw_cs_input, ringbuf_base) == 0x10u, "cs ringbuf_base");
_Static_assert(offsetof(struct mtk_mali_fw_cs_input, ringbuf_input) == 0x30u, "cs ringbuf_input");
_Static_assert(offsetof(struct mtk_mali_fw_cs_output, fault) == 0x80u, "cs fault");
_Static_assert(offsetof(struct mtk_mali_fw_cs_output, fatal) == 0x84u, "cs fatal");

#define MTK_MALI_FW_MAX_SECTIONS              16u
#define MTK_MALI_FW_GIT_SHA_MAX               64u

enum mtk_mali_fw_err {
	MTK_MALI_FW_OK                    = 0,
	MTK_MALI_FW_ERR_INVAL             = -1,
	MTK_MALI_FW_ERR_BAD_MAGIC         = -2,
	MTK_MALI_FW_ERR_BAD_VERSION       = -3,
	MTK_MALI_FW_ERR_TRUNCATED         = -4,
	MTK_MALI_FW_ERR_BAD_TLV           = -5,
	MTK_MALI_FW_ERR_BAD_FLAGS         = -6,
	MTK_MALI_FW_ERR_BAD_SECTION       = -7,
	MTK_MALI_FW_ERR_OVERLAP           = -8,
	MTK_MALI_FW_ERR_NO_SHARED         = -9,
	MTK_MALI_FW_ERR_UNSUPPORTED_ENTRY = -10,
	MTK_MALI_FW_ERR_NOMEM             = -11,
	MTK_MALI_FW_ERR_MMU               = -12,
	MTK_MALI_FW_ERR_BOOT_TIMEOUT      = -13,
	MTK_MALI_FW_ERR_MCU_FATAL         = -14,
	MTK_MALI_FW_ERR_BAD_IFACE         = -15,
	MTK_MALI_FW_ERR_ACK_TIMEOUT       = -16,
	MTK_MALI_FW_ERR_HALT_TIMEOUT      = -17,
};

struct mtk_mali_fw_section_desc {
	uint32_t flags;
	uint32_t va_start;
	uint32_t va_end;
	uint32_t data_start;
	uint32_t data_end;
	bool     is_prot;
	bool     is_shared;
};

struct mtk_mali_fw_image_info {
	uint32_t magic;
	uint8_t  format_major;
	uint8_t  format_minor;
	uint32_t interface_version;
	uint32_t tlv_end;
	uint32_t total_tlvs;
	uint32_t num_sections;
	uint32_t num_mapped_sections;
	int32_t  shared_section_idx;
	struct mtk_mali_fw_section_desc sections[MTK_MALI_FW_MAX_SECTIONS];
	bool     has_git_sha;
	char     git_sha[MTK_MALI_FW_GIT_SHA_MAX];
	bool     has_timeline;
	uint32_t timeline_offset;
	uint32_t timeline_size;
	uint32_t num_config_entries;
	uint32_t num_trace_entries;
};

struct mtk_mali_fw_loaded_section {
	struct mtk_mali_fw_section_desc desc;
	void    *kva;
	size_t   alloc_size;
	uint32_t mmu_flags;
	bool     mapped;
};

struct mtk_mali_fw_cs_iface {
	const struct mtk_mali_fw_cs_control *control;
	struct mtk_mali_fw_cs_input         *input;
	const struct mtk_mali_fw_cs_output  *output;
};

struct mtk_mali_fw_csg_iface {
	const struct mtk_mali_fw_csg_control *control;
	struct mtk_mali_fw_csg_input         *input;
	const struct mtk_mali_fw_csg_output  *output;
	struct mtk_mali_fw_cs_iface           streams[MALI_CSF_MAX_CS_PER_CSG];
};

struct mtk_mali_fw_glb_iface {
	const struct mtk_mali_fw_glb_control *control;
	struct mtk_mali_fw_glb_input         *input;
	const struct mtk_mali_fw_glb_output  *output;
};

struct mtk_mali_fw_ctx {
	const struct mtk_mali_p2_ops *ops;
	struct mtk_mali_mmu_vm       *mcu_vm;
	struct mtk_mali_fw_image_info info;

	struct mtk_mali_fw_loaded_section loaded[MTK_MALI_FW_MAX_SECTIONS];
	uint32_t loaded_count;
	int32_t  shared_loaded_idx;

	bool     as0_enabled;
	bool     mcu_booted;
	uint32_t iface_version;
	uint32_t group_num;
	uint32_t group_stride;
	uint32_t stream_num;
	uint32_t cs_reg_count;
	uint32_t cs_scoreboard_count;

	struct mtk_mali_fw_glb_iface glb;
	struct mtk_mali_fw_csg_iface groups[MALI_CSF_MAX_CSGS];
};

/* Pure zero-trust binary parser (usable standalone without GPU MMIO) */
int mtk_mali_fw_parse(const uint8_t *fw_data, size_t fw_size,
    struct mtk_mali_fw_image_info *out_info);

/* MCU VM creation, section loading into AS0, and AS0 activation */
int mtk_mali_fw_load_to_mcu(struct mtk_mali_fw_ctx *fw,
    const struct mtk_mali_p2_ops *ops,
    const uint8_t *fw_data, size_t fw_size,
    uint32_t va_bits, uint32_t pa_bits);

/* Boot MCU, parse GLB/CSG/CS shared interfaces, configure GLB_INPUT, and verify GLB_PING */
int mtk_mali_fw_reload_sections(struct mtk_mali_fw_ctx *fw,
                                const uint8_t *fw_data, size_t fw_size);
int mtk_mali_fw_boot(struct mtk_mali_fw_ctx *fw,
    uint64_t shader_present, uint32_t cntfrq_hz, uint32_t timeout_us);
int mtk_mali_fw_boot_and_handshake(struct mtk_mali_fw_ctx *fw,
    uint64_t shader_present, uint32_t cntfrq_hz, uint32_t timeout_us);

/* Send GLB_PING and wait for GLB_ACK match */
int mtk_mali_fw_ping(struct mtk_mali_fw_ctx *fw, uint32_t timeout_us);

/* Clean MCU halt (GLB_HALT -> MCU_STATUS_HALT -> MCU_CONTROL_DISABLE -> MCU_STATUS_DISABLED) */
int mtk_mali_fw_halt(struct mtk_mali_fw_ctx *fw, uint32_t timeout_us);

/* Release AS0, free all wired FW sections, and destroy MCU VM */
void mtk_mali_fw_unload(struct mtk_mali_fw_ctx *fw, bool disable_as0);

/* Safe lock + plain load/store CSF interface helpers (zero LSE/LDXR/STXR on WC/uncached RAM) */
uint32_t mtk_mali_fw_conv_timeout(uint32_t cntfrq_hz, uint32_t timeout_us);
void mtk_mali_fw_toggle_reqs32(const struct mtk_mali_p2_ops *ops,
    volatile uint32_t *in_reg, const volatile uint32_t *out_reg, uint32_t mask);
void mtk_mali_fw_update_reqs32(const struct mtk_mali_p2_ops *ops,
    volatile uint32_t *in_reg, uint32_t val, uint32_t mask);
int mtk_mali_fw_wait_acks32(const struct mtk_mali_p2_ops *ops,
    const volatile uint32_t *in_reg, const volatile uint32_t *out_reg,
    uint32_t req_mask, uint32_t *acked_out, uint32_t timeout_us);
void mtk_mali_fw_ring_doorbell(const struct mtk_mali_p2_ops *ops, uint32_t doorbell_id);
void mtk_mali_fw_ring_csg_doorbells(struct mtk_mali_fw_ctx *fw, uint32_t csg_mask);
void mtk_mali_fw_csg_set_endpoint_req(struct mtk_mali_fw_ctx *fw,
    struct mtk_mali_fw_csg_iface *csg, uint64_t val);

#endif /* _HAKIOS_MTK_MALI_FW_H_ */
