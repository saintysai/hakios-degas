/*
 * MT6897 Arm Mali-G615 MC6 (Valhall Arch 11.8.10 CSF) 48-Bit 4-Level ARMv8 LPAE GPU MMU
 */

#include "mtk_mali_mmu.h"

#ifdef MTK_MALI_P2_HOST_TEST
#include <string.h>
#endif

static uint32_t
mmu_l0_idx(uint64_t va)
{
	return (uint32_t)((va >> 39) & 0x1FFULL);
}

static uint32_t
mmu_l1_idx(uint64_t va)
{
	return (uint32_t)((va >> 30) & 0x1FFULL);
}

static uint32_t
mmu_l2_idx(uint64_t va)
{
	return (uint32_t)((va >> 21) & 0x1FFULL);
}

static uint32_t
mmu_l3_idx(uint64_t va)
{
	return (uint32_t)((va >> 12) & 0x1FFULL);
}

static int
mmu_vm_alloc_pt(struct mtk_mali_mmu_vm *vm, uint64_t **out_kva, uint64_t *out_pa)
{
	struct mtk_mali_pt_slab *slab = vm->slabs;
	uint32_t sub;

	while (slab != NULL) {
		if (slab->used_mask != 0x0Fu) {
			break;
		}
		slab = slab->next;
	}

	if (slab == NULL) {
		void *wired;
		struct mtk_mali_pt_slab *nslab;

		nslab = (struct mtk_mali_pt_slab *)mtk_mali_p2_zalloc_meta(vm->ops, sizeof(*nslab));
		if (nslab == NULL) {
			return MTK_MALI_MMU_ERR_NOMEM;
		}

		wired = mtk_mali_p2_alloc_wired(vm->ops, MTK_MALI_HOST_PAGE_SIZE);
		if (wired == NULL) {
			mtk_mali_p2_free_meta(vm->ops, nslab, sizeof(*nslab));
			return MTK_MALI_MMU_ERR_NOMEM;
		}

		nslab->kva = wired;
		for (sub = 0; sub < MTK_MALI_MMU_SUBPAGES_PER_SLAB; sub++) {
			uint8_t *sub_kva = (uint8_t *)wired + ((size_t)sub * MTK_MALI_GPU_PAGE_SIZE);
			uint64_t pa = mtk_mali_p2_virt_to_phys(vm->ops, sub_kva);

			if (pa == 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL || pa >= vm->pa_limit) {
				mtk_mali_p2_free_wired(vm->ops, wired, MTK_MALI_HOST_PAGE_SIZE);
				mtk_mali_p2_free_meta(vm->ops, nslab, sizeof(*nslab));
				return MTK_MALI_MMU_ERR_PA_RANGE;
			}
			nslab->sub_pa[sub] = pa;
		}

		nslab->used_mask = 0u;
		nslab->next = vm->slabs;
		vm->slabs = nslab;
		vm->slab_count++;
		slab = nslab;
	}

	for (sub = 0; sub < MTK_MALI_MMU_SUBPAGES_PER_SLAB; sub++) {
		if ((slab->used_mask & (uint8_t)(1u << sub)) == 0u) {
			uint8_t *pt_bytes = (uint8_t *)slab->kva + ((size_t)sub * MTK_MALI_GPU_PAGE_SIZE);
			slab->used_mask |= (uint8_t)(1u << sub);
			memset(pt_bytes, 0, MTK_MALI_GPU_PAGE_SIZE);
			mtk_mali_p2_cache_flush_poc(vm->ops, pt_bytes, MTK_MALI_GPU_PAGE_SIZE);
			vm->pt_count++;
			*out_kva = (uint64_t *)pt_bytes;
			*out_pa = slab->sub_pa[sub];
			return MTK_MALI_MMU_OK;
		}
	}

	return MTK_MALI_MMU_ERR_NOMEM;
}

static uint64_t *
mmu_vm_pt_pa_to_kva(const struct mtk_mali_mmu_vm *vm, uint64_t pt_pa)
{
	const struct mtk_mali_pt_slab *slab = vm->slabs;
	uint32_t sub;

	while (slab != NULL) {
		for (sub = 0; sub < MTK_MALI_MMU_SUBPAGES_PER_SLAB; sub++) {
			if ((slab->used_mask & (uint8_t)(1u << sub)) != 0u &&
			    slab->sub_pa[sub] == pt_pa) {
				return (uint64_t *)((uint8_t *)slab->kva +
				    ((size_t)sub * MTK_MALI_GPU_PAGE_SIZE));
			}
		}
		slab = slab->next;
	}
	return NULL;
}

static uint64_t
mmu_make_leaf_pte(uint64_t pa, uint32_t flags)
{
	uint64_t pte = (pa & MALI_LPAE_PTE_ADDR_MASK) |
	    MALI_LPAE_PTE_TYPE_PAGE |
	    MALI_LPAE_PTE_AF |
	    MALI_LPAE_PTE_nG |
	    MALI_LPAE_PTE_AP_UNPRIV;

	if ((flags & MTK_MALI_MAP_WRITE) == 0u) {
		pte |= MALI_LPAE_PTE_AP_RDONLY;
	}

	if ((flags & MTK_MALI_MAP_NOEXEC) != 0u) {
		pte |= MALI_LPAE_PTE_XN;
	}

	if ((flags & MTK_MALI_MAP_UNCACHED) != 0u) {
		pte |= MALI_LPAE_PTE_ATTRINDX(MTK_MALI_MEMATTR_IDX_NC) |
		    MALI_LPAE_PTE_SH_OS;
	} else {
		/*
		 * Non-coherent MT6897: SH_IS selects SH_MIDGARD_INNER via AS_MEMATTR byte 0 (0x8F)
		 * so L2/shader coherency stays strictly internal to the GPU.
		 */
		pte |= MALI_LPAE_PTE_ATTRINDX(MTK_MALI_MEMATTR_IDX_WB) |
		    MALI_LPAE_PTE_SH_IS;
	}

	return pte;
}

static int
mmu_vm_ensure_next_table(struct mtk_mali_mmu_vm *vm, uint64_t *parent_tbl,
    uint32_t idx, uint64_t **out_child_kva)
{
	uint64_t entry = parent_tbl[idx];

	if (entry == 0ULL) {
		uint64_t *child_kva = NULL;
		uint64_t child_pa = 0ULL;
		int rc = mmu_vm_alloc_pt(vm, &child_kva, &child_pa);
		if (rc != MTK_MALI_MMU_OK) {
			return rc;
		}

		parent_tbl[idx] = (child_pa & MALI_LPAE_PTE_ADDR_MASK) | MALI_LPAE_PTE_TYPE_TABLE;
		mtk_mali_p2_cache_flush_poc(vm->ops, &parent_tbl[idx], sizeof(uint64_t));
		*out_child_kva = child_kva;
		return MTK_MALI_MMU_OK;
	}

	if ((entry & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	*out_child_kva = mmu_vm_pt_pa_to_kva(vm, entry & MALI_LPAE_PTE_ADDR_MASK);
	if (*out_child_kva == NULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	return MTK_MALI_MMU_OK;
}

static int
mmu_vm_map_one_page(struct mtk_mali_mmu_vm *vm, uint64_t va, uint64_t pa, uint32_t flags)
{
	uint64_t *l1 = NULL;
	uint64_t *l2 = NULL;
	uint64_t *l3 = NULL;
	uint32_t i3;
	int rc;

	if ((va & MTK_MALI_GPU_PAGE_MASK) != 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_MALI_MMU_ERR_ALIGN;
	}
	if (va >= vm->va_limit) {
		return MTK_MALI_MMU_ERR_VA_RANGE;
	}
	if (pa >= vm->pa_limit) {
		return MTK_MALI_MMU_ERR_PA_RANGE;
	}

	rc = mmu_vm_ensure_next_table(vm, vm->root_l0_kva, mmu_l0_idx(va), &l1);
	if (rc != MTK_MALI_MMU_OK) {
		return rc;
	}
	rc = mmu_vm_ensure_next_table(vm, l1, mmu_l1_idx(va), &l2);
	if (rc != MTK_MALI_MMU_OK) {
		return rc;
	}
	rc = mmu_vm_ensure_next_table(vm, l2, mmu_l2_idx(va), &l3);
	if (rc != MTK_MALI_MMU_OK) {
		return rc;
	}

	i3 = mmu_l3_idx(va);
	if (l3[i3] != 0ULL) {
		return MTK_MALI_MMU_ERR_ALREADY_MAPPED;
	}

	l3[i3] = mmu_make_leaf_pte(pa, flags);
	mtk_mali_p2_cache_flush_poc(vm->ops, &l3[i3], sizeof(uint64_t));
	vm->mapped_pages++;
	return MTK_MALI_MMU_OK;
}

struct mtk_mali_mmu_vm *
mtk_mali_mmu_vm_create(const struct mtk_mali_p2_ops *ops, bool for_mcu,
    uint32_t va_bits, uint32_t pa_bits)
{
	struct mtk_mali_mmu_vm *vm;
	int rc;

	if (ops == NULL) {
		return NULL;
	}
	if (va_bits < 40u || va_bits > 48u || pa_bits < 32u || pa_bits > 48u) {
		return NULL;
	}

	vm = (struct mtk_mali_mmu_vm *)mtk_mali_p2_zalloc_meta(ops, sizeof(*vm));
	if (vm == NULL) {
		return NULL;
	}

	vm->ops = ops;
	vm->for_mcu = for_mcu;
	vm->va_bits = va_bits;
	vm->pa_bits = pa_bits;
	vm->va_limit = 1ULL << va_bits;
	vm->pa_limit = 1ULL << pa_bits;
	vm->as_id = -1;

	rc = mmu_vm_alloc_pt(vm, &vm->root_l0_kva, &vm->root_l0_pa);
	if (rc != MTK_MALI_MMU_OK) {
		mtk_mali_mmu_vm_destroy(vm);
		return NULL;
	}

	vm->transtab = vm->root_l0_pa & MALI_LPAE_PTE_ADDR_MASK;
	vm->memattr = MTK_MALI_AS_MEMATTR_NONCOHERENT;
	/*
	 * Verbatim panthor_mmu.c:798-801 for non-coherent GPU (GPU_COHERENCY_NONE = 31):
	 * PTW_SH_NS (0), PTW_MEMATTR_WB, PTW_RA, ADRMODE_AARCH64_4K, INA_BITS(55 - va_bits).
	 */
	vm->transcfg = MALI_AS_TRANSCFG_ADRMODE_AARCH64_4K |
	    MALI_AS_TRANSCFG_INA_BITS(55u - va_bits) |
	    MALI_AS_TRANSCFG_PTW_MEMATTR_WB |
	    MALI_AS_TRANSCFG_PTW_RA |
	    MALI_AS_TRANSCFG_PTW_SH_NS;

	return vm;
}

void
mtk_mali_mmu_vm_destroy(struct mtk_mali_mmu_vm *vm)
{
	struct mtk_mali_pt_slab *slab;
	const struct mtk_mali_p2_ops *ops;

	if (vm == NULL) {
		return;
	}

	ops = vm->ops;
	slab = vm->slabs;
	while (slab != NULL) {
		struct mtk_mali_pt_slab *next = slab->next;
		if (slab->kva != NULL) {
			mtk_mali_p2_free_wired(ops, slab->kva, MTK_MALI_HOST_PAGE_SIZE);
		}
		mtk_mali_p2_free_meta(ops, slab, sizeof(*slab));
		slab = next;
	}

	mtk_mali_p2_free_meta(ops, vm, sizeof(*vm));
}

int
mtk_mali_mmu_vm_map_pages(struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t pa, uint64_t size, uint32_t flags)
{
	uint64_t off;
	int rc;

	if (vm == NULL || size == 0ULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if ((flags & (MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE)) == 0u) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if ((va & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    (size & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_MALI_MMU_ERR_ALIGN;
	}
	if (va > vm->va_limit || size > vm->va_limit - va) {
		return MTK_MALI_MMU_ERR_VA_RANGE;
	}
	if (pa > vm->pa_limit || size > vm->pa_limit - pa) {
		return MTK_MALI_MMU_ERR_PA_RANGE;
	}

	for (off = 0ULL; off < size; off += MTK_MALI_GPU_PAGE_SIZE) {
		rc = mmu_vm_map_one_page(vm, va + off, pa + off, flags);
		if (rc != MTK_MALI_MMU_OK) {
			if (off > 0ULL) {
				(void)mtk_mali_mmu_vm_unmap_pages(vm, va, off, NULL);
			}
			return rc;
		}
	}

	return MTK_MALI_MMU_OK;
}

int
mtk_mali_mmu_vm_map_kva(struct mtk_mali_mmu_vm *vm,
    uint64_t va, const void *kva, uint64_t size, uint32_t flags)
{
	uint64_t off;
	int rc;

	if (vm == NULL || kva == NULL || size == 0ULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if ((flags & (MTK_MALI_MAP_READ | MTK_MALI_MAP_WRITE)) == 0u) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if ((va & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    (size & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_MALI_MMU_ERR_ALIGN;
	}
	if (va > vm->va_limit || size > vm->va_limit - va) {
		return MTK_MALI_MMU_ERR_VA_RANGE;
	}

	for (off = 0ULL; off < size; off += MTK_MALI_GPU_PAGE_SIZE) {
		const uint8_t *page_kva = (const uint8_t *)kva + (size_t)off;
		uint64_t pa = mtk_mali_p2_virt_to_phys(vm->ops, page_kva);

		if (pa == 0ULL || (pa & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
			rc = MTK_MALI_MMU_ERR_ALIGN;
		} else if (pa >= vm->pa_limit) {
			rc = MTK_MALI_MMU_ERR_PA_RANGE;
		} else {
			rc = mmu_vm_map_one_page(vm, va + off, pa, flags);
		}

		if (rc != MTK_MALI_MMU_OK) {
			if (off > 0ULL) {
				(void)mtk_mali_mmu_vm_unmap_pages(vm, va, off, NULL);
			}
			return rc;
		}
	}

	return MTK_MALI_MMU_OK;
}

int
mtk_mali_mmu_vm_unmap_pages(struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t size, uint64_t *unmapped_pages_out)
{
	uint64_t off;
	uint64_t unmapped = 0ULL;

	if (vm == NULL || size == 0ULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if ((va & MTK_MALI_GPU_PAGE_MASK) != 0ULL ||
	    (size & MTK_MALI_GPU_PAGE_MASK) != 0ULL) {
		return MTK_MALI_MMU_ERR_ALIGN;
	}
	if (va > vm->va_limit || size > vm->va_limit - va) {
		return MTK_MALI_MMU_ERR_VA_RANGE;
	}

	for (off = 0ULL; off < size; off += MTK_MALI_GPU_PAGE_SIZE) {
		uint64_t cur_va = va + off;
		uint64_t e0, e1, e2;
		uint64_t *l1, *l2, *l3;
		uint32_t i3;

		e0 = vm->root_l0_kva[mmu_l0_idx(cur_va)];
		if ((e0 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
			continue;
		}
		l1 = mmu_vm_pt_pa_to_kva(vm, e0 & MALI_LPAE_PTE_ADDR_MASK);
		if (l1 == NULL) {
			continue;
		}

		e1 = l1[mmu_l1_idx(cur_va)];
		if ((e1 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
			continue;
		}
		l2 = mmu_vm_pt_pa_to_kva(vm, e1 & MALI_LPAE_PTE_ADDR_MASK);
		if (l2 == NULL) {
			continue;
		}

		e2 = l2[mmu_l2_idx(cur_va)];
		if ((e2 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
			continue;
		}
		l3 = mmu_vm_pt_pa_to_kva(vm, e2 & MALI_LPAE_PTE_ADDR_MASK);
		if (l3 == NULL) {
			continue;
		}

		i3 = mmu_l3_idx(cur_va);
		if (l3[i3] != 0ULL) {
			l3[i3] = 0ULL;
			mtk_mali_p2_cache_flush_poc(vm->ops, &l3[i3], sizeof(uint64_t));
			if (vm->mapped_pages > 0ULL) {
				vm->mapped_pages--;
			}
			unmapped++;
		}
	}

	if (unmapped_pages_out != NULL) {
		*unmapped_pages_out = unmapped;
	}
	return MTK_MALI_MMU_OK;
}

int
mtk_mali_mmu_vm_walk(const struct mtk_mali_mmu_vm *vm,
    uint64_t va, uint64_t *out_pa, uint64_t *out_pte)
{
	uint64_t e0, e1, e2, e3;
	const uint64_t *l1, *l2, *l3;
	uint64_t page_pa;

	if (vm == NULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if (va >= vm->va_limit) {
		return MTK_MALI_MMU_ERR_VA_RANGE;
	}

	e0 = vm->root_l0_kva[mmu_l0_idx(va)];
	if ((e0 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}
	l1 = mmu_vm_pt_pa_to_kva(vm, e0 & MALI_LPAE_PTE_ADDR_MASK);
	if (l1 == NULL) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}

	e1 = l1[mmu_l1_idx(va)];
	if ((e1 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}
	l2 = mmu_vm_pt_pa_to_kva(vm, e1 & MALI_LPAE_PTE_ADDR_MASK);
	if (l2 == NULL) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}

	e2 = l2[mmu_l2_idx(va)];
	if ((e2 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_TABLE) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}
	l3 = mmu_vm_pt_pa_to_kva(vm, e2 & MALI_LPAE_PTE_ADDR_MASK);
	if (l3 == NULL) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}

	e3 = l3[mmu_l3_idx(va)];
	if ((e3 & MALI_LPAE_PTE_TYPE_MASK) != MALI_LPAE_PTE_TYPE_PAGE ||
	    (e3 & MALI_LPAE_PTE_AF) == 0ULL) {
		return MTK_MALI_MMU_ERR_NOT_MAPPED;
	}

	page_pa = (e3 & MALI_LPAE_PTE_ADDR_MASK) | (va & MTK_MALI_GPU_PAGE_MASK);
	if (out_pa != NULL) {
		*out_pa = page_pa;
	}
	if (out_pte != NULL) {
		*out_pte = e3;
	}
	return MTK_MALI_MMU_OK;
}

uint64_t
mtk_mali_mmu_pack_lockaddr(uint64_t *region_start, uint64_t *size)
{
	uint64_t start;
	uint64_t len;
	uint64_t end_m1;
	uint64_t diff;
	uint32_t fls_diff;
	uint32_t width_bits;
	uint32_t region_width;

	if (region_start == NULL || size == NULL || *size == 0ULL) {
		return 0ULL;
	}

	start = *region_start;
	len = *size;
	if (start > UINT64_MAX - (len - 1ULL)) {
		end_m1 = UINT64_MAX;
	} else {
		end_m1 = start + len - 1ULL;
	}

	diff = start ^ end_m1;
	fls_diff = (diff == 0ULL) ? 0u : (64u - (uint32_t)__builtin_clzll(diff));
	width_bits = (fls_diff > MALI_AS_LOCK_REGION_MIN_SHIFT) ?
	    fls_diff : MALI_AS_LOCK_REGION_MIN_SHIFT;
	region_width = width_bits - 1u;

	if (width_bits >= 64u) {
		*region_start = 0ULL;
		*size = UINT64_MAX;
		return (uint64_t)region_width; /* 63: full 64-bit space */
	}

	{
		uint64_t block_size = 1ULL << width_bits;
		uint64_t aligned_start = start & ~(block_size - 1ULL);
		*region_start = aligned_start;
		*size = block_size;
		return aligned_start | (uint64_t)region_width;
	}
}

int
mtk_mali_mmu_wait_ready(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t elapsed_us = 0u;
	uint32_t max_us = (timeout_us == 0u) ? MTK_MALI_MMU_DEFAULT_TIMEOUT_US : timeout_us;

	if (ops == NULL || as_nr >= MTK_MALI_MMU_MAX_AS) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	start_us = mtk_mali_p2_now_us(ops);
	for (;;) {
		uint32_t st = mtk_mali_p2_rd32(ops, MALI_AS_STATUS(as_nr));
		if ((st & MALI_AS_STATUS_ACTIVE) == 0u) {
			return MTK_MALI_MMU_OK;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)max_us) {
				return MTK_MALI_MMU_ERR_TIMEOUT;
			}
		} else if (elapsed_us >= max_us) {
			return MTK_MALI_MMU_ERR_TIMEOUT;
		}
		uint32_t step = (elapsed_polls < 32u) ? 1u : ((elapsed_polls < 96u) ? 10u : 50u);
		mtk_mali_p2_delay_us(ops, step);
		elapsed_us += step;
		elapsed_polls++;
	}
}

static int
mmu_as_send_cmd_and_wait(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    uint32_t cmd, uint32_t timeout_us)
{
	int rc = mtk_mali_mmu_wait_ready(ops, as_nr, timeout_us);
	if (rc != MTK_MALI_MMU_OK) {
		return rc;
	}

	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(ops, MALI_AS_COMMAND(as_nr), cmd);
	mtk_mali_dsb_sy();

	return mtk_mali_mmu_wait_ready(ops, as_nr, timeout_us);
}

int
mtk_mali_gpu_flush_caches(const struct mtk_mali_p2_ops *ops,
    uint32_t l2_mode, uint32_t lsc_mode, uint32_t other_mode, uint32_t timeout_us)
{
	uint64_t start_us;
	uint32_t elapsed_polls = 0u;
	uint32_t max_us = (timeout_us == 0u) ? MTK_MALI_MMU_DEFAULT_TIMEOUT_US : timeout_us;

	if (ops == NULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	mtk_mali_p2_wr32(ops, MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED);
	mtk_mali_dsb_sy();
	mtk_mali_p2_wr32(ops, MALI_GPU_CMD, MALI_GPU_FLUSH_CACHES(l2_mode, lsc_mode, other_mode));
	mtk_mali_dsb_sy();

	uint32_t elapsed_us = 0u;
	start_us = mtk_mali_p2_now_us(ops);
	for (;;) {
		uint32_t raw = mtk_mali_p2_rd32(ops, MALI_GPU_INT_RAWSTAT);
		if ((raw & MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED) != 0u) {
			mtk_mali_p2_wr32(ops, MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED);
			return MTK_MALI_MMU_OK;
		}
		if (ops->now_us != NULL) {
			if ((mtk_mali_p2_now_us(ops) - start_us) >= (uint64_t)max_us) {
				return MTK_MALI_MMU_ERR_TIMEOUT;
			}
		} else if (elapsed_us >= max_us) {
			return MTK_MALI_MMU_ERR_TIMEOUT;
		}
		uint32_t step = (elapsed_polls < 32u) ? 1u : ((elapsed_polls < 96u) ? 10u : 50u);
		mtk_mali_p2_delay_us(ops, step);
		elapsed_us += step;
		elapsed_polls++;
	}
}

int
mtk_mali_mmu_as_enable(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    struct mtk_mali_mmu_vm *vm, uint32_t timeout_us)
{
	int rc;

	if (ops == NULL || vm == NULL || as_nr >= MTK_MALI_MMU_MAX_AS) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if (vm->root_l0_pa == 0ULL || vm->root_l0_pa >= vm->pa_limit) {
		return MTK_MALI_MMU_ERR_PA_RANGE;
	}

	mtk_mali_p2_wr64(ops, MALI_AS_TRANSTAB(as_nr), vm->transtab);
	mtk_mali_p2_wr64(ops, MALI_AS_MEMATTR(as_nr), vm->memattr);
	mtk_mali_p2_wr64(ops, MALI_AS_TRANSCFG(as_nr), vm->transcfg);
	mtk_mali_dsb_sy();

	rc = mmu_as_send_cmd_and_wait(ops, as_nr, MALI_AS_CMD_UPDATE, timeout_us);
	if (rc == MTK_MALI_MMU_OK) {
		vm->as_id = (int32_t)as_nr;
	}
	return rc;
}

int
mtk_mali_mmu_as_disable(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    struct mtk_mali_mmu_vm *vm, bool flush_gpu_caches, uint32_t timeout_us)
{
	int rc;

	if (ops == NULL || as_nr >= MTK_MALI_MMU_MAX_AS) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	if (flush_gpu_caches) {
		rc = mtk_mali_gpu_flush_caches(ops,
		    MALI_CACHE_CLEAN | MALI_CACHE_INV,
		    MALI_CACHE_CLEAN | MALI_CACHE_INV,
		    MALI_CACHE_INV, timeout_us);
		if (rc != MTK_MALI_MMU_OK) {
			return rc;
		}
	}

	mtk_mali_p2_wr64(ops, MALI_AS_TRANSTAB(as_nr), 0ULL);
	mtk_mali_p2_wr64(ops, MALI_AS_MEMATTR(as_nr), 0ULL);
	mtk_mali_p2_wr64(ops, MALI_AS_TRANSCFG(as_nr), MALI_AS_TRANSCFG_ADRMODE_UNMAPPED);
	mtk_mali_dsb_sy();

	rc = mmu_as_send_cmd_and_wait(ops, as_nr, MALI_AS_CMD_UPDATE, timeout_us);
	if (rc == MTK_MALI_MMU_OK && vm != NULL && vm->as_id == (int32_t)as_nr) {
		vm->as_id = -1;
	}
	return rc;
}

int
mtk_mali_mmu_flush_region(const struct mtk_mali_p2_ops *ops, uint32_t as_nr,
    uint64_t va, uint64_t size, uint32_t flush_cmd, uint32_t timeout_us)
{
	uint64_t lock_va = va;
	uint64_t lock_size = size;
	uint64_t packed;
	int rc;

	if (ops == NULL || as_nr >= MTK_MALI_MMU_MAX_AS || size == 0ULL) {
		return MTK_MALI_MMU_ERR_INVAL;
	}
	if (flush_cmd != MALI_AS_CMD_FLUSH_PT && flush_cmd != MALI_AS_CMD_FLUSH_MEM) {
		return MTK_MALI_MMU_ERR_INVAL;
	}

	packed = mtk_mali_mmu_pack_lockaddr(&lock_va, &lock_size);
	mtk_mali_p2_wr64(ops, MALI_AS_LOCKADDR(as_nr), packed);
	mtk_mali_dsb_sy();

	rc = mmu_as_send_cmd_and_wait(ops, as_nr, MALI_AS_CMD_LOCK, timeout_us);
	if (rc != MTK_MALI_MMU_OK) {
		return rc;
	}

	rc = mmu_as_send_cmd_and_wait(ops, as_nr, flush_cmd, timeout_us);
	if (rc != MTK_MALI_MMU_OK) {
		/* Force-issue UNLOCK directly with bounded 1ms poll so AS never stays locked on hang */
		mtk_mali_dsb_sy();
		mtk_mali_p2_wr32(ops, MALI_AS_COMMAND(as_nr), MALI_AS_CMD_UNLOCK);
		mtk_mali_dsb_sy();
		(void)mtk_mali_mmu_wait_ready(ops, as_nr, 1000u);
		return rc;
	}

	return mmu_as_send_cmd_and_wait(ops, as_nr, MALI_AS_CMD_UNLOCK, timeout_us);
}

void
mtk_mali_p2_logf(const struct mtk_mali_p2_ops *ops, const char *fmt, ...)
{
	char line[256];
	va_list ap;

	if (fmt == NULL) {
		return;
	}
	va_start(ap, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);

	mtk_mali_p2_log(ops, line);
	mtk_mali_dsb_sy();
}
