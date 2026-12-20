/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) 48-Bit 4-Level ARMv8 LPAE GPU MMU
 *
 * Register offsets and bitmasks verified verbatim against upstream/linux-degas-01:
 *   - drivers/gpu/drm/panthor/panthor_mmu_regs.h
 *   - drivers/gpu/drm/panthor/panthor_mmu.c
 *   - drivers/iommu/io-pgtable-arm.c
 */

#ifndef _HAKIOS_MTK_MALI_MMU_H_
#define _HAKIOS_MTK_MALI_MMU_H_

#include "mtk_mali_p2_platform.h"

/* MMU interrupt block (relative to Mali MMIO base 0x13000000) */
#ifndef MALI_MMU_INT_BASE
#define MALI_MMU_INT_BASE                     0x2000u
#endif
#ifndef MALI_MMU_INT_RAWSTAT
#define MALI_MMU_INT_RAWSTAT                  (MALI_MMU_INT_BASE + 0x00u)
#endif
#ifndef MALI_MMU_INT_CLEAR
#define MALI_MMU_INT_CLEAR                    (MALI_MMU_INT_BASE + 0x04u)
#endif
#ifndef MALI_MMU_INT_MASK
#define MALI_MMU_INT_MASK                     (MALI_MMU_INT_BASE + 0x08u)
#endif
#ifndef MALI_MMU_INT_STAT
#define MALI_MMU_INT_STAT                     (MALI_MMU_INT_BASE + 0x0Cu)
#endif

/* Address space register block (relative to Mali MMIO base 0x13000000) */
#define MALI_MMU_AS_BASE                      0x2400u
#define MALI_MMU_AS_SHIFT                     6u
#define MALI_MMU_AS(as)                       (MALI_MMU_AS_BASE + ((uint32_t)(as) << MALI_MMU_AS_SHIFT))

#define MALI_AS_TRANSTAB(as)                  (MALI_MMU_AS(as) + 0x00u)
#define MALI_AS_MEMATTR(as)                   (MALI_MMU_AS(as) + 0x08u)
#define MALI_AS_LOCKADDR(as)                  (MALI_MMU_AS(as) + 0x10u)
#define MALI_AS_COMMAND(as)                   (MALI_MMU_AS(as) + 0x18u)
#define MALI_AS_FAULTSTATUS(as)               (MALI_MMU_AS(as) + 0x1Cu)
#define MALI_AS_FAULTADDRESS(as)              (MALI_MMU_AS(as) + 0x20u)
#define MALI_AS_STATUS(as)                    (MALI_MMU_AS(as) + 0x28u)
#define MALI_AS_TRANSCFG(as)                  (MALI_MMU_AS(as) + 0x30u)
#define MALI_AS_FAULTEXTRA(as)                (MALI_MMU_AS(as) + 0x38u)

/* AS_MEMATTR AArch64 encoding (panthor_mmu_regs.h:18-29) */
#define MALI_AS_MEMATTR_AARCH64_INNER_ALLOC_IMPL          (2u << 2)
#define MALI_AS_MEMATTR_AARCH64_INNER_ALLOC_EXPL(w, r)    ((3u << 2) | ((w) ? 1u : 0u) | ((r) ? 2u : 0u))
#define MALI_AS_MEMATTR_AARCH64_SH_MIDGARD_INNER          (0u << 4)
#define MALI_AS_MEMATTR_AARCH64_SH_CPU_INNER              (1u << 4)
#define MALI_AS_MEMATTR_AARCH64_SH_CPU_INNER_SHADER_COH   (2u << 4)
#define MALI_AS_MEMATTR_AARCH64_SHARED                    (0u << 6)
#define MALI_AS_MEMATTR_AARCH64_INNER_OUTER_NC            (1u << 6)
#define MALI_AS_MEMATTR_AARCH64_INNER_OUTER_WB            (2u << 6)
#define MALI_AS_MEMATTR_AARCH64_FAULT                     (3u << 6)

/*
 * MT6897 non-coherent AS_MEMATTR attribute table (8 x 8-bit slots):
 *   Index 0 (WB): 0x8F = INNER_OUTER_WB | SH_MIDGARD_INNER | INNER_ALLOC_EXPL(w=1, r=1)
 *   Index 1 (NC): 0x4C = INNER_OUTER_NC | SH_MIDGARD_INNER | INNER_ALLOC_EXPL(w=0, r=0)
 *   Indices 2..7: 0x4C (safe NC fallback)
 */
#define MTK_MALI_MEMATTR_IDX_WB               0u
#define MTK_MALI_MEMATTR_IDX_NC               1u

#define MTK_MALI_MEMATTR_BYTE_WB              \
	(MALI_AS_MEMATTR_AARCH64_INNER_OUTER_WB | \
	 MALI_AS_MEMATTR_AARCH64_SH_MIDGARD_INNER | \
	 MALI_AS_MEMATTR_AARCH64_INNER_ALLOC_EXPL(1u, 1u)) /* 0x8F */

#define MTK_MALI_MEMATTR_BYTE_NC              \
	(MALI_AS_MEMATTR_AARCH64_INNER_OUTER_NC | \
	 MALI_AS_MEMATTR_AARCH64_SH_MIDGARD_INNER | \
	 MALI_AS_MEMATTR_AARCH64_INNER_ALLOC_EXPL(0u, 0u)) /* 0x4C */

#define MTK_MALI_AS_MEMATTR_NONCOHERENT       \
	(((uint64_t)MTK_MALI_MEMATTR_BYTE_WB << 0)  | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 8)  | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 16) | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 24) | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 32) | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 40) | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 48) | \
	 ((uint64_t)MTK_MALI_MEMATTR_BYTE_NC << 56))

/* AS_COMMAND values (panthor_mmu_regs.h:32-37) */
#define MALI_AS_CMD_NOP                       0u
#define MALI_AS_CMD_UPDATE                    1u
#define MALI_AS_CMD_LOCK                      2u
#define MALI_AS_CMD_UNLOCK                    3u
#define MALI_AS_CMD_FLUSH_PT                  4u
#define MALI_AS_CMD_FLUSH_MEM                 5u

#define MALI_AS_LOCK_REGION_MIN_SIZE          (1ULL << 15) /* 32 KiB */
#define MALI_AS_LOCK_REGION_MIN_SHIFT         15u

/* AS_STATUS (panthor_mmu_regs.h:47) */
#define MALI_AS_STATUS_ACTIVE                 (1u << 0)

/* AS_FAULTSTATUS access types (panthor_mmu_regs.h:40-44) */
#define MALI_AS_FAULTSTATUS_ACCESS_MASK       (0x3u << 8)
#define MALI_AS_FAULTSTATUS_ACCESS_ATOMIC     (0x0u << 8)
#define MALI_AS_FAULTSTATUS_ACCESS_EX         (0x1u << 8)
#define MALI_AS_FAULTSTATUS_ACCESS_READ       (0x2u << 8)
#define MALI_AS_FAULTSTATUS_ACCESS_WRITE      (0x3u << 8)

/* AS_TRANSCFG bits (panthor_mmu_regs.h:49-65) */
#define MALI_AS_TRANSCFG_ADRMODE_UNMAPPED     (1ULL << 0)
#define MALI_AS_TRANSCFG_ADRMODE_IDENTITY     (2ULL << 0)
#define MALI_AS_TRANSCFG_ADRMODE_AARCH64_4K   (6ULL << 0)
#define MALI_AS_TRANSCFG_ADRMODE_AARCH64_64K  (8ULL << 0)
#define MALI_AS_TRANSCFG_INA_BITS(x)          ((uint64_t)(x) << 6)
#define MALI_AS_TRANSCFG_OUTA_BITS(x)         ((uint64_t)(x) << 14)
#define MALI_AS_TRANSCFG_SL_CONCAT            (1ULL << 22)
#define MALI_AS_TRANSCFG_PTW_MEMATTR_NC       (1ULL << 24)
#define MALI_AS_TRANSCFG_PTW_MEMATTR_WB       (2ULL << 24)
#define MALI_AS_TRANSCFG_PTW_SH_NS            (0ULL << 28)
#define MALI_AS_TRANSCFG_PTW_SH_OS            (2ULL << 28)
#define MALI_AS_TRANSCFG_PTW_SH_IS            (3ULL << 28)
#define MALI_AS_TRANSCFG_PTW_RA               (1ULL << 30)
#define MALI_AS_TRANSCFG_DISABLE_HIER_AP      (1ULL << 33)
#define MALI_AS_TRANSCFG_DISABLE_AF_FAULT     (1ULL << 34)
#define MALI_AS_TRANSCFG_WXN                  (1ULL << 35)
#define MALI_AS_TRANSCFG_XREADABLE            (1ULL << 36)

/* ARMv8 Stage-1 4 KiB LPAE Descriptor Bits (io-pgtable-arm.c:66-92) */
#define MALI_LPAE_PTE_TYPE_MASK               0x3ULL
#define MALI_LPAE_PTE_TYPE_TABLE              0x3ULL
#define MALI_LPAE_PTE_TYPE_PAGE               0x3ULL
#define MALI_LPAE_PTE_ADDR_MASK               0x0000FFFFFFFFF000ULL /* bits [47:12] */
#define MALI_LPAE_PTE_ATTRINDX(idx)           (((uint64_t)((idx) & 7u)) << 2)
#define MALI_LPAE_PTE_ATTRINDX_MASK           (7ULL << 2)
#define MALI_LPAE_PTE_NS                      (1ULL << 5)
#define MALI_LPAE_PTE_AP_UNPRIV               (1ULL << 6)
#define MALI_LPAE_PTE_AP_RDONLY               (1ULL << 7)
#define MALI_LPAE_PTE_SH_NS                   (0ULL << 8)
#define MALI_LPAE_PTE_SH_OS                   (2ULL << 8)
#define MALI_LPAE_PTE_SH_IS                   (3ULL << 8)
#define MALI_LPAE_PTE_SH_MASK                 (3ULL << 8)
#define MALI_LPAE_PTE_AF                      (1ULL << 10)
#define MALI_LPAE_PTE_nG                      (1ULL << 11)
#define MALI_LPAE_PTE_PXN                     (1ULL << 53)
#define MALI_LPAE_PTE_UXN                     (1ULL << 54)
#define MALI_LPAE_PTE_XN                      (3ULL << 53)

/* Mapping permission / cacheability flags */
#define MTK_MALI_MAP_READ                     (1u << 0)
#define MTK_MALI_MAP_WRITE                    (1u << 1)
#define MTK_MALI_MAP_NOEXEC                   (1u << 2)
#define MTK_MALI_MAP_UNCACHED                 (1u << 3) /* Uses AS_MEMATTR index 1 (NC) */

#define MTK_MALI_MMU_MAX_AS                   32u
#define MTK_MALI_MMU_SUBPAGES_PER_SLAB        4u  /* 16 KiB host page / 4 KiB GPU PT */
#define MTK_MALI_MMU_PT_ENTRIES               512u
#define MTK_MALI_MMU_DEFAULT_TIMEOUT_US       100000u /* 100 ms, matching panthor_mmu.c:550 */

enum mtk_mali_mmu_err {
	MTK_MALI_MMU_OK                 = 0,
	MTK_MALI_MMU_ERR_INVAL          = -1,
	MTK_MALI_MMU_ERR_NOMEM          = -2,
	MTK_MALI_MMU_ERR_VA_RANGE       = -3,
	MTK_MALI_MMU_ERR_PA_RANGE       = -4,
	MTK_MALI_MMU_ERR_ALIGN          = -5,
	MTK_MALI_MMU_ERR_ALREADY_MAPPED = -6,
	MTK_MALI_MMU_ERR_NOT_MAPPED     = -7,
	MTK_MALI_MMU_ERR_TIMEOUT        = -8,
	MTK_MALI_MMU_ERR_HW_FAULT       = -9,
};

struct mtk_mali_pt_slab {
	struct mtk_mali_pt_slab *next;
	void *kva;                                            /* 16 KiB host wired block */
	uint64_t sub_pa[MTK_MALI_MMU_SUBPAGES_PER_SLAB];      /* Physical addr of each 4 KiB subpage */
	uint8_t used_mask;                                    /* Bits [3:0] = carved 4 KiB subpages */
};

struct mtk_mali_mmu_vm {
	const struct mtk_mali_p2_ops *ops;
	bool for_mcu;
	uint32_t va_bits;
	uint32_t pa_bits;
	uint64_t va_limit;
	uint64_t pa_limit;
	int32_t as_id;

	/* Root L0 4 KiB page table (512 x uint64_t) */
	uint64_t *root_l0_kva;
	uint64_t root_l0_pa;

	/* Hardware AS register images */
	uint64_t transtab;
	uint64_t memattr;
	uint64_t transcfg;

	/* 16 KiB host-page slab pool for 4 KiB GPU page tables */
	struct mtk_mali_pt_slab *slabs;
	uint32_t slab_count;
	uint32_t pt_count;
	uint64_t mapped_pages;
};

/* VM lifecycle & 4-level LPAE page-table operations */
struct mtk_mali_mmu_vm *mtk_mali_mmu_vm_create(const struct mtk_mali_p2_ops *ops,
    bool for_mcu, uint32_t va_bits, uint32_t pa_bits);
void mtk_mali_mmu_vm_destroy(struct mtk_mali_mmu_vm *vm);

int mtk_mali_mmu_vm_map_pages(struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t pa, uint64_t size, uint32_t flags);
int mtk_mali_mmu_vm_map_kva(struct mtk_mali_mmu_vm *vm,
    uint64_t va, const void *kva, uint64_t size, uint32_t flags);
int mtk_mali_mmu_vm_unmap_pages(struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t size, uint64_t *unmapped_pages_out);
int mtk_mali_mmu_vm_walk(const struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t *out_pa, uint64_t *out_pte);

/* Hardware AS programming, lock/flush/unlock, and cache flush */
uint64_t mtk_mali_mmu_pack_lockaddr(uint64_t *region_start, uint64_t *size);
int mtk_mali_mmu_wait_ready(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    uint32_t timeout_us);
int mtk_mali_mmu_as_enable(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    struct mtk_mali_mmu_vm *vm, uint32_t timeout_us);
int mtk_mali_mmu_as_disable(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    struct mtk_mali_mmu_vm *vm, bool flush_gpu_caches, uint32_t timeout_us);
int mtk_mali_mmu_flush_region(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    uint64_t va, uint64_t size, uint32_t flush_cmd, uint32_t timeout_us);
int mtk_mali_gpu_flush_caches(const struct mtk_mali_p2_ops *ops,
    uint32_t l2_mode, uint32_t lsc_mode, uint32_t other_mode, uint32_t timeout_us);

#endif /* _HAKIOS_MTK_MALI_MMU_H_ */
