/*
 * MT6897 UFSHCI 4.0 strictly READ-ONLY polling driver for HakiOS (Xiaomi 14T / degas).
 *
 * Operates on the live UFSHCI 4.0 link left active by Mu UEFI HakiOsUfsPrepare()
 * (HCE=1, HS Gear, fDeviceInit complete, IE=0, UTRLDBR=0, UTRLRSR=0) using the
 * dedicated < 4 GiB uncached DMA arena (0x44470000, 64 KiB) mapped as Normal
 * Non-Cacheable via hakios_normal_nc_lo/hi + ml_io_map_unmappable(..., VM_WIMG_WCOMB).
 *
 * Enforces all 5 read-only safety layers:
 *   (1) MTK_UFS_STRICT_READONLY == 1 (zero write/unmap/format/sync/query-write builders).
 *   (2) VFS rejects FWRITE / non-B_READ with EROFS, d_write = eno_rdwrt, DKIOCISWRITABLE = 0.
 *   (3) mtk_ufs_cmd_allowed() strict allowlist: NOP OUT, TUR, READ CAP(16), READ(10), LUN 2 ONLY.
 *   (4) Post-write DMA readback + memcmp + re-check mtk_ufs_cmd_allowed() before UTRLDBR.
 *   (5) Timeout / fatal-IS (0x70880) quarantine (mtk_ufs_dead = true, UTRLRSR = 0).
 */
#include <arm/pmap_public.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/memory_types.h>

#define HAKIOS_MMIO_SYNC
#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "mtk_ufs.h"
#include "time.h"

#if !defined(MTK_UFS_STRICT_READONLY) || (MTK_UFS_STRICT_READONLY != 1)
#error "MTK_UFS_STRICT_READONLY must be 1"
#endif

/* osfmk/arm/pmap/pmap.c: Normal Non-Cacheable range for VM_WIMG_WCOMB outside kernel DRAM */
extern pmap_paddr_t hakios_normal_nc_lo, hakios_normal_nc_hi;

/* iokit/Kernel/BoardMedia.cpp: publishes IOMedia "disk0" for MobileGestalt capacity */
extern int hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block_size,
    int major, int minor);

/* Minor 0 = whole LUN 2 (/dev/ufs_lun2, /dev/rufs_lun2); minors 1..N = GPT partitions */
#define MTK_UFS_MAX_MINORS      (1u + MTK_UFS_GPT_MAX_PARTS)
#define MTK_UFS_POLL_HOT_US     500u
#define MTK_UFS_POLL_FAST_US    2000u
#define MTK_UFS_POLL_TIMEOUT_MS 1000u
#define MTK_UFS_RSR_TIMEOUT_US  100000u

static LCK_GRP_DECLARE(mtk_ufs_lck_grp, "hakios-mtk-ufs");
static LCK_MTX_DECLARE(mtk_ufs_lock, &mtk_ufs_lck_grp);

static vm_offset_t ufs_hc_va;
static vm_offset_t ufs_dma_va;
static uint64_t ufs_hc_pa;
static uint32_t ufs_hc_size;
static uint64_t ufs_dma_pa;
static uint32_t ufs_dma_size;

static uint64_t ufs_lun2_blocks;
static uint8_t ufs_tag;
static bool ufs_ready;
static volatile bool mtk_ufs_dead;

static int ufs_bmajor = -1;
static int ufs_cmajor = -1;
static uint32_t ufs_part_count;
static struct mtk_ufs_gpt_part ufs_parts[MTK_UFS_MAX_MINORS];
static uint32_t ufs_part_bsize[MTK_UFS_MAX_MINORS];

static inline uint32_t
ufs_rd(uint32_t off)
{
	return rd(ufs_hc_va + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t val)
{
	wr(ufs_hc_va + off, val);
}

/* Layer 5: Stop UTRL run-stop and quarantine controller permanently. */
static void
mtk_ufs_quarantine(const char *reason, uint32_t is_val, uint32_t ocs_val, uint32_t door_val)
{
	mtk_ufs_dead = true;
	hakios_barrier();
	if (ufs_hc_va != 0) {
		ufs_wr(MTK_UFSHCI_UTRLRSR, 0u);
		for (uint32_t i = 0; i < 1000u; i++) {
			if ((ufs_rd(MTK_UFSHCI_UTRLRSR) & 1u) == 0u) {
				break;
			}
			spin_us(100u);
		}
	}
	hakios_say("mtk-ufs: QUARANTINED (%s): is=0x%08x ocs=0x%02x door=0x%08x rsr=0x%08x\n",
	    reason, is_val, ocs_val, door_val,
	    ufs_hc_va != 0 ? ufs_rd(MTK_UFSHCI_UTRLRSR) : 0u);
}

/*
 * Self-test Layer 3 allowlist before touching hardware MMIO.
 * Verifies both valid read-only commands and rejected write/unsafe commands.
 */
static bool
mtk_ufs_whitelist_selftest(void)
{
	struct mtk_ufs_utrd utrd;
	struct mtk_ufs_prdt_entry prdt;
	uint8_t upiu[MTK_UFS_UPIU_SIZE];
	const uint64_t dma_pa = MTK_UFS_DEFAULT_DMA_PA;
	const uint32_t dma_sz = MTK_UFS_DMA_MIN_SIZE;
	const uint64_t cap_blks = 0x03d96000ULL;
	unsigned passed = 0;

	/* 1. Valid NOP OUT */
	mtk_ufs_build_nop_out(&utrd, upiu, 1u, dma_pa);
	if (!mtk_ufs_cmd_allowed(&utrd, upiu, NULL, 0u, dma_pa, dma_sz, 0ULL)) {
		return false;
	}
	passed++;

	/* 2. Valid TUR on LUN 2 */
	mtk_ufs_build_tur(&utrd, upiu, 2u, dma_pa);
	if (!mtk_ufs_cmd_allowed(&utrd, upiu, NULL, 0u, dma_pa, dma_sz, 0ULL)) {
		return false;
	}
	passed++;

	/* 3. Valid READ CAPACITY(16) on LUN 2 */
	mtk_ufs_build_read_cap16(&utrd, &prdt, upiu, 3u, dma_pa);
	if (!mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_READ_CAP16_BYTES, dma_pa, dma_sz, 0ULL)) {
		return false;
	}
	passed++;

	/* 4. Valid READ(10) 14 blocks on LUN 2 */
	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, MTK_UFS_MAX_BLOCKS, 4u, dma_pa);
	if (!mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_MAX_DATA_BYTES, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	/* 5. Reject WRITE(10) 0x2a */
	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 1u, 5u, dma_pa);
	upiu[16] = 0x2au;
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	/* 6. Reject WRITE(16) 0x8a */
	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 1u, 6u, dma_pa);
	upiu[16] = 0x8au;
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	/* 7. Reject UNMAP 0x42, FORMAT 0x04, SYNC CACHE 0x35 */
	{
		static const uint8_t bad_ops[] = { 0x42u, 0x04u, 0x35u, 0x91u };
		for (size_t i = 0; i < sizeof(bad_ops); i++) {
			mtk_ufs_build_tur(&utrd, upiu, (uint8_t)(7u + i), dma_pa);
			upiu[16] = bad_ops[i];
			if (mtk_ufs_cmd_allowed(&utrd, upiu, NULL, 0u, dma_pa, dma_sz, cap_blks)) {
				return false;
			}
			passed++;
		}
	}

	/* 8. Reject QUERY REQUEST 0x16 */
	mtk_ufs_build_nop_out(&utrd, upiu, 11u, dma_pa);
	upiu[0] = 0x16u;
	if (mtk_ufs_cmd_allowed(&utrd, upiu, NULL, 0u, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	/* 9. Reject LUN 0, LUN 1, well-known LUN 0xc4 */
	{
		static const uint8_t bad_luns[] = { 0u, 1u, 3u, 0x81u, 0xc4u, 0xd0u };
		for (size_t i = 0; i < sizeof(bad_luns); i++) {
			mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 1u, 12u, dma_pa);
			upiu[2] = bad_luns[i];
			if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
				return false;
			}
			passed++;
		}
	}

	/* 10. Reject UTRD DD_OUT (0x13000000) and UPIU_FLAG_WRITE (0x20) */
	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 1u, 13u, dma_pa);
	utrd.dw[0] = (utrd.dw[0] & ~MTK_UFS_UTRD_DD_MASK) | MTK_UFS_UTRD_DD_OUT;
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 1u, 14u, dma_pa);
	upiu[1] = MTK_UFS_UPIU_FLAG_WRITE;
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	/* 11. Reject blocks > 14 and out-of-range LBA */
	mtk_ufs_build_read10(&utrd, &prdt, upiu, 0u, 15u, 15u, dma_pa);
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, 15u * MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	mtk_ufs_build_read10(&utrd, &prdt, upiu, (uint32_t)cap_blks, 1u, 16u, dma_pa);
	if (mtk_ufs_cmd_allowed(&utrd, upiu, &prdt, MTK_UFS_BLOCK_SIZE, dma_pa, dma_sz, cap_blks)) {
		return false;
	}
	passed++;

	hakios_say("mtk-ufs: whitelist selftest PASS (%u/%u checks)\n", passed, passed);
	return true;
}

/*
 * Submit one allowlisted slot-0 UFSHCI command under mtk_ufs_lock.
 * Enforces Layer 3 (allowlist), Layer 4 (post-write DMA readback verify),
 * and Layer 5 (timeout / fatal-IS quarantine).
 */
static int
mtk_ufs_submit_locked(const struct mtk_ufs_utrd *utrd,
    const uint8_t cmd_upiu[MTK_UFS_UPIU_SIZE],
    const struct mtk_ufs_prdt_entry *prdt,
    uint32_t data_bytes,
    uint8_t resp_out[MTK_UFS_RESP_SIZE])
{
	volatile uint32_t *dma_utrd = (volatile uint32_t *)(ufs_dma_va + MTK_UFS_UTRD_OFFSET);
	volatile uint8_t  *dma_ucd  = (volatile uint8_t  *)(ufs_dma_va + MTK_UFS_UCD_OFFSET);
	volatile uint8_t  *dma_resp = (volatile uint8_t  *)(ufs_dma_va + MTK_UFS_RESP_OFFSET);
	volatile uint32_t *dma_prdt = (volatile uint32_t *)(ufs_dma_va + MTK_UFS_PRDT_OFFSET);
	struct mtk_ufs_utrd rb_utrd;
	struct mtk_ufs_prdt_entry rb_prdt;
	uint8_t rb_upiu[MTK_UFS_UPIU_SIZE];
	uint32_t door = 1u, is_val = 0u, ocs;
	bool rsr_stopped = false;

	if (mtk_ufs_dead) {
		return EIO;
	}

	/* Layer 3: Strict allowlist check before touching DMA arena */
	if (!mtk_ufs_cmd_allowed(utrd, cmd_upiu, prdt, data_bytes,
	    ufs_dma_pa, ufs_dma_size, ufs_lun2_blocks)) {
		hakios_say("mtk-ufs: BLOCKED disallowed command tx=0x%02x flags=0x%02x lun=%u op=0x%02x bytes=%u\n",
		    cmd_upiu[0], cmd_upiu[1], cmd_upiu[2], cmd_upiu[16], data_bytes);
		return EROFS;
	}

	/* Verify live idle controller invariants */
	if ((ufs_rd(MTK_UFSHCI_HCE) & 1u) == 0u ||
	    (ufs_rd(MTK_UFSHCI_HCS) & MTK_UFSHCI_HCS_READY_MASK) != MTK_UFSHCI_HCS_READY_MASK ||
	    ufs_rd(MTK_UFSHCI_IE) != 0u ||
	    ufs_rd(MTK_UFSHCI_UTRLBA) != (uint32_t)ufs_dma_pa ||
	    ufs_rd(MTK_UFSHCI_UTRLBAU) != 0u ||
	    ufs_rd(MTK_UFSHCI_UTRLDBR) != 0u ||
	    ufs_rd(MTK_UFSHCI_UTRLRSR) != 0u) {
		mtk_ufs_quarantine("pre-submit HBA invariant failed",
		    ufs_rd(MTK_UFSHCI_IS), 0xffu, ufs_rd(MTK_UFSHCI_UTRLDBR));
		return EIO;
	}

	/* Program Normal Non-Cacheable DMA descriptors */
	for (size_t i = 0; i < 8u; i++) {
		dma_utrd[i] = utrd->dw[i];
	}
	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		dma_ucd[i] = cmd_upiu[i];
	}
	for (size_t i = 0; i < MTK_UFS_RESP_SIZE; i++) {
		dma_resp[i] = 0u;
	}
	if (data_bytes != 0u && prdt != NULL) {
		dma_prdt[0] = prdt->base_lo;
		dma_prdt[1] = prdt->base_hi;
		dma_prdt[2] = prdt->reserved;
		dma_prdt[3] = prdt->dbc;
	} else {
		dma_prdt[0] = 0u;
		dma_prdt[1] = 0u;
		dma_prdt[2] = 0u;
		dma_prdt[3] = 0u;
	}

	/* Layer 4: Barrier + DMA read-back + memcmp + re-validate BEFORE ringing UTRLDBR */
	hakios_barrier();
	for (size_t i = 0; i < 8u; i++) {
		rb_utrd.dw[i] = dma_utrd[i];
	}
	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		rb_upiu[i] = dma_ucd[i];
	}
	rb_prdt.base_lo  = dma_prdt[0];
	rb_prdt.base_hi  = dma_prdt[1];
	rb_prdt.reserved = dma_prdt[2];
	rb_prdt.dbc      = dma_prdt[3];

	if (memcmp(&rb_utrd, utrd, sizeof(rb_utrd)) != 0 ||
	    memcmp(rb_upiu, cmd_upiu, sizeof(rb_upiu)) != 0 ||
	    (data_bytes != 0u && memcmp(&rb_prdt, prdt, sizeof(rb_prdt)) != 0) ||
	    !mtk_ufs_cmd_allowed(&rb_utrd, rb_upiu, (data_bytes != 0u) ? &rb_prdt : NULL,
	    data_bytes, ufs_dma_pa, ufs_dma_size, ufs_lun2_blocks)) {
		mtk_ufs_quarantine("post-write DMA readback verify failed",
		    ufs_rd(MTK_UFSHCI_IS), 0xffu, 0u);
		return EIO;
	}

	/* Clear completion interrupt status, start UTRL run-stop, ring slot 0 doorbell */
	ufs_wr(MTK_UFSHCI_IS, 1u);
	ufs_wr(MTK_UFSHCI_UTRLRSR, 1u);
	if ((ufs_rd(MTK_UFSHCI_UTRLRSR) & 1u) == 0u) {
		mtk_ufs_quarantine("UTRLRSR failed to assert", ufs_rd(MTK_UFSHCI_IS), 0xffu, 0u);
		return EIO;
	}
	hakios_barrier();
	ufs_wr(MTK_UFSHCI_UTRLDBR, 1u);

	/* Hot 1 us spin for HS-G5 reads (<= 500 us), then 5 us spin up to 2 ms, then 1 ms sleep */
	for (uint32_t us = 0; us < MTK_UFS_POLL_HOT_US; us++) {
		door = ufs_rd(MTK_UFSHCI_UTRLDBR);
		is_val = ufs_rd(MTK_UFSHCI_IS);
		if ((door & 1u) == 0u || (is_val & MTK_UFSHCI_FATAL_IS) != 0u) {
			break;
		}
		spin_us(1u);
	}
	if ((door & 1u) != 0u && (is_val & MTK_UFSHCI_FATAL_IS) == 0u) {
		for (uint32_t us = MTK_UFS_POLL_HOT_US; us < MTK_UFS_POLL_FAST_US; us += 5u) {
			door = ufs_rd(MTK_UFSHCI_UTRLDBR);
			is_val = ufs_rd(MTK_UFSHCI_IS);
			if ((door & 1u) == 0u || (is_val & MTK_UFSHCI_FATAL_IS) != 0u) {
				break;
			}
			spin_us(5u);
		}
	}
	if ((door & 1u) != 0u && (is_val & MTK_UFSHCI_FATAL_IS) == 0u) {
		for (uint32_t ms = 0; ms < MTK_UFS_POLL_TIMEOUT_MS; ms++) {
			door = ufs_rd(MTK_UFSHCI_UTRLDBR);
			is_val = ufs_rd(MTK_UFSHCI_IS);
			if ((door & 1u) == 0u || (is_val & MTK_UFSHCI_FATAL_IS) != 0u) {
				break;
			}
			sleep_ms(1u);
		}
	}

	hakios_barrier();
	ocs = dma_utrd[2] & 0xffu;

	/* Stop UTRL run-stop after slot 0 completes */
	ufs_wr(MTK_UFSHCI_UTRLRSR, 0u);
	for (uint32_t us = 0; us < 100u; us++) {
		if ((ufs_rd(MTK_UFSHCI_UTRLRSR) & 1u) == 0u) {
			rsr_stopped = true;
			break;
		}
		spin_us(1u);
	}
	if (!rsr_stopped) {
		for (uint32_t us = 100u; us < MTK_UFS_RSR_TIMEOUT_US; us += 100u) {
			if ((ufs_rd(MTK_UFSHCI_UTRLRSR) & 1u) == 0u) {
				rsr_stopped = true;
				break;
			}
			spin_us(100u);
		}
	}

	/* Layer 5: Quarantine on timeout, fatal IS, non-zero OCS, or stuck UTRLRSR */
	if ((door & 1u) != 0u) {
		mtk_ufs_quarantine("command timeout", is_val, ocs, door);
		return ETIMEDOUT;
	}
	if ((is_val & MTK_UFSHCI_FATAL_IS) != 0u || ocs != MTK_UFS_OCS_SUCCESS || !rsr_stopped) {
		mtk_ufs_quarantine("transport/OCS/RSR error", is_val, ocs, door);
		return EIO;
	}

	if (resp_out != NULL) {
		for (size_t i = 0; i < MTK_UFS_RESP_SIZE; i++) {
			resp_out[i] = dma_resp[i];
		}
	}
	return 0;
}

static uint8_t
ufs_next_tag(void)
{
	ufs_tag++;
	if (ufs_tag == 0u) {
		ufs_tag = 1u;
	}
	return ufs_tag;
}

static int
mtk_ufs_nop_locked(void)
{
	struct mtk_ufs_utrd utrd;
	uint8_t upiu[MTK_UFS_UPIU_SIZE];
	uint8_t resp[MTK_UFS_RESP_SIZE];
	uint8_t tag = ufs_next_tag();
	int err;

	mtk_ufs_build_nop_out(&utrd, upiu, tag, ufs_dma_pa);
	err = mtk_ufs_submit_locked(&utrd, upiu, NULL, 0u, resp);
	if (err != 0) {
		return err;
	}
	if (resp[0] != MTK_UFS_UPIU_NOP_IN || resp[3] != tag || resp[6] != 0u) {
		hakios_say("mtk-ufs: NOP IN invalid type=0x%02x tag=0x%02x resp=0x%02x\n",
		    resp[0], resp[3], resp[6]);
		return EIO;
	}
	return 0;
}

/*
 * Run READ CAPACITY(16) on LUN 2, draining up to 2 power-on Unit Attention
 * (Sense Key == 6) CHECK CONDITION responses, matching Mu UfsCapacity.h.
 */
static int
mtk_ufs_read_capacity16_locked(uint64_t *out_blocks, uint32_t *out_bsize)
{
	struct mtk_ufs_utrd utrd;
	struct mtk_ufs_prdt_entry prdt;
	uint8_t upiu[MTK_UFS_UPIU_SIZE];
	uint8_t resp[MTK_UFS_RESP_SIZE];
	uint8_t cap[MTK_UFS_READ_CAP16_BYTES];
	const volatile uint8_t *dma_data = (const volatile uint8_t *)(ufs_dma_va + MTK_UFS_DATA_OFFSET);
	uint64_t last_lba;
	uint32_t bsize;
	int err;

	for (unsigned attempt = 0; attempt < 3u; attempt++) {
		uint8_t tag = ufs_next_tag();
		uint32_t residual;

		mtk_ufs_build_read_cap16(&utrd, &prdt, upiu, tag, ufs_dma_pa);
		err = mtk_ufs_submit_locked(&utrd, upiu, &prdt, MTK_UFS_READ_CAP16_BYTES, resp);
		if (err != 0) {
			return err;
		}
		if (resp[0] != MTK_UFS_UPIU_RESPONSE || resp[2] != MTK_UFS_LUN_USERDATA ||
		    resp[3] != tag || resp[6] > 1u || resp[8] != 0u) {
			hakios_say("mtk-ufs: READ CAP(16) bad resp hdr type=0x%02x lun=%u resp=0x%02x\n",
			    resp[0], resp[2], resp[6]);
			return EIO;
		}
		residual = mtk_ufs_be32(resp + 12);
		if (resp[7] == 0u) {
			if (resp[6] != 0u || (resp[1] & 0x60u) != 0u || residual != 0u ||
			    resp[10] != 0u || resp[11] != 0u) {
				return EIO;
			}
			for (size_t i = 0; i < sizeof(cap); i++) {
				cap[i] = dma_data[i];
			}
			last_lba = mtk_ufs_be64(cap);
			bsize    = mtk_ufs_be32(cap + 8);
			if (bsize != MTK_UFS_BLOCK_SIZE || last_lba < 8ULL ||
			    last_lba == UINT64_MAX) {
				hakios_say("mtk-ufs: unexpected LUN 2 geometry last_lba=0x%llx bsize=%u\n",
				    last_lba, bsize);
				return EIO;
			}
			*out_blocks = last_lba + 1ULL;
			*out_bsize  = bsize;
			return 0;
		}

		/* Drain bounded CHECK CONDITION with Sense Key == 6 (Unit Attention) */
		if (resp[7] == 0x02u && (resp[1] & MTK_UFS_UPIU_FLAG_OVERFLOW) == 0u &&
		    residual <= MTK_UFS_READ_CAP16_BYTES) {
			uint32_t data_len  = mtk_ufs_be16(resp + 10);
			uint32_t sense_len = mtk_ufs_be16(resp + 32);
			uint8_t fmt = resp[34] & 0x7fu;
			uint8_t sk = 0xffu;

			if (sense_len >= 3u && sense_len <= 18u && data_len == sense_len + 2u) {
				if (fmt == 0x70u || fmt == 0x71u) {
					sk = resp[36] & 0x0fu;
				} else if (fmt == 0x72u || fmt == 0x73u) {
					sk = resp[35] & 0x0fu;
				}
			}
			hakios_say("mtk-ufs: READ CAP(16) attempt %u CHECK CONDITION sk=0x%x\n",
			    attempt, sk);
			if (sk == 6u) {
				continue;
			}
		}
		return EIO;
	}
	return EIO;
}

static int
mtk_ufs_read_blocks_locked(uint64_t lba, uint32_t blocks, uint8_t *dst)
{
	const volatile uint8_t *dma_data = (const volatile uint8_t *)(ufs_dma_va + MTK_UFS_DATA_OFFSET);
	uint32_t done = 0;

	if (mtk_ufs_dead) {
		return EIO;
	}
	if (blocks == 0u) {
		return 0;
	}
	if (lba >= ufs_lun2_blocks || (uint64_t)blocks > (ufs_lun2_blocks - lba) ||
	    lba + (uint64_t)blocks > 0x100000000ULL) {
		return EINVAL;
	}

	while (done < blocks) {
		struct mtk_ufs_utrd utrd;
		struct mtk_ufs_prdt_entry prdt;
		uint8_t upiu[MTK_UFS_UPIU_SIZE];
		uint8_t resp[MTK_UFS_RESP_SIZE];
		uint32_t chunk = blocks - done;
		uint32_t bytes;
		uint8_t tag;
		int err;

		if (chunk > MTK_UFS_MAX_BLOCKS) {
			chunk = MTK_UFS_MAX_BLOCKS;
		}
		bytes = chunk * MTK_UFS_BLOCK_SIZE;
		tag   = ufs_next_tag();

		mtk_ufs_build_read10(&utrd, &prdt, upiu, (uint32_t)(lba + done),
		    (uint16_t)chunk, tag, ufs_dma_pa);
		err = mtk_ufs_submit_locked(&utrd, upiu, &prdt, bytes, resp);
		if (err != 0) {
			return err;
		}
		if (resp[0] != MTK_UFS_UPIU_RESPONSE || resp[2] != MTK_UFS_LUN_USERDATA ||
		    resp[3] != tag || resp[6] != 0u || resp[7] != 0u || resp[8] != 0u ||
		    resp[10] != 0u || resp[11] != 0u || (resp[1] & 0x60u) != 0u ||
		    mtk_ufs_be32(resp + 12) != 0u) {
			hakios_say("mtk-ufs: READ(10) lba=0x%llx chunk=%u bad resp=0x%02x scsi=0x%02x flags=0x%02x\n",
			    lba + done, chunk, resp[6], resp[7], resp[1]);
			return EIO;
		}

		/* DMA buffer is Normal Non-Cacheable, so aligned memcpy is safe and fast. */
		memcpy(dst + ((size_t)done * MTK_UFS_BLOCK_SIZE),
		    (const void *)(uintptr_t)dma_data, bytes);
		done += chunk;
	}
	return 0;
}

/* Byte-granular read within a registered minor (0 = whole LUN 2, 1..N = GPT partition). */
static int
mtk_ufs_read_minor(uint32_t part_idx, uint64_t offset, uint8_t *dst, uint64_t len)
{
	uint64_t part_bytes, base_lba, done = 0;
	uint8_t *scratch = NULL;
	int err = 0;

	if (!ufs_ready || mtk_ufs_dead || part_idx >= ufs_part_count) {
		return ENXIO;
	}
	part_bytes = ufs_parts[part_idx].blocks * MTK_UFS_BLOCK_SIZE;
	if (offset > part_bytes || len > part_bytes - offset) {
		return EINVAL;
	}
	if (len == 0ULL) {
		return 0;
	}
	base_lba = ufs_parts[part_idx].first_lba;

	/* Fast path: block-aligned offset and length */
	if ((offset & (MTK_UFS_BLOCK_SIZE - 1u)) == 0ULL &&
	    (len & (MTK_UFS_BLOCK_SIZE - 1u)) == 0ULL) {
		uint64_t lba = base_lba + (offset / MTK_UFS_BLOCK_SIZE);
		uint64_t rem = len / MTK_UFS_BLOCK_SIZE;

		while (rem > 0ULL) {
			uint32_t chunk = (rem > MTK_UFS_MAX_BLOCKS) ? MTK_UFS_MAX_BLOCKS : (uint32_t)rem;

			lck_mtx_lock(&mtk_ufs_lock);
			err = mtk_ufs_read_blocks_locked(lba, chunk, dst + done);
			lck_mtx_unlock(&mtk_ufs_lock);
			if (err != 0) {
				return err;
			}
			lba  += chunk;
			done += (uint64_t)chunk * MTK_UFS_BLOCK_SIZE;
			rem  -= chunk;
		}
		return 0;
	}

	/* Unaligned path: bounce through a 1-block kernel buffer */
	scratch = kalloc_data(MTK_UFS_BLOCK_SIZE, Z_WAITOK);
	if (scratch == NULL) {
		return ENOMEM;
	}
	while (done < len) {
		uint64_t pos  = offset + done;
		uint64_t lba  = base_lba + (pos / MTK_UFS_BLOCK_SIZE);
		uint32_t head = (uint32_t)(pos % MTK_UFS_BLOCK_SIZE);
		uint64_t want = len - done;

		if (head == 0u && want >= MTK_UFS_BLOCK_SIZE) {
			uint32_t blocks = (uint32_t)(want / MTK_UFS_BLOCK_SIZE);

			if (blocks > MTK_UFS_MAX_BLOCKS) {
				blocks = MTK_UFS_MAX_BLOCKS;
			}
			lck_mtx_lock(&mtk_ufs_lock);
			err = mtk_ufs_read_blocks_locked(lba, blocks, dst + done);
			lck_mtx_unlock(&mtk_ufs_lock);
			if (err != 0) {
				break;
			}
			done += (uint64_t)blocks * MTK_UFS_BLOCK_SIZE;
			continue;
		}

		if (want > MTK_UFS_BLOCK_SIZE - head) {
			want = MTK_UFS_BLOCK_SIZE - head;
		}
		lck_mtx_lock(&mtk_ufs_lock);
		err = mtk_ufs_read_blocks_locked(lba, 1u, scratch);
		lck_mtx_unlock(&mtk_ufs_lock);
		if (err != 0) {
			break;
		}
		memcpy(dst + done, scratch + head, (size_t)want);
		done += want;
	}
	kfree_data(scratch, MTK_UFS_BLOCK_SIZE);
	return err;
}

/* ---- Layer 2: Strictly READ-ONLY BSD block & char device interfaces ---- */

static int
mtk_ufs_open(dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	uint32_t part = (uint32_t)minor(dev);

	if ((flags & FWRITE) != 0) {
		return EROFS;
	}
	if (!ufs_ready || mtk_ufs_dead || part >= ufs_part_count) {
		return ENXIO;
	}
	return 0;
}

static int
mtk_ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
mtk_ufs_strategy(buf_t bp)
{
	uint32_t part = (uint32_t)minor(buf_device(bp));
	uint64_t size, offset, len;
	caddr_t mapped;
	int error;

	if ((buf_flags(bp) & B_READ) == 0) {
		buf_seterror(bp, EROFS);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (!ufs_ready || mtk_ufs_dead || part >= ufs_part_count) {
		buf_seterror(bp, ENXIO);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}

	size   = ufs_parts[part].blocks * MTK_UFS_BLOCK_SIZE;
	offset = (uint64_t)buf_blkno(bp) * ufs_part_bsize[part];
	len    = (uint64_t)buf_count(bp);
	if (offset >= size) {
		buf_seterror(bp, offset == size ? 0 : EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (len > size - offset) {
		len = size - offset;
	}
	if ((error = buf_map_range(bp, &mapped)) == 0) {
		error = mtk_ufs_read_minor(part, offset, (uint8_t *)mapped, len);
		buf_unmap_range(bp);
	}
	buf_setresid(bp, (uint32_t)(buf_count(bp) - (error == 0 ? (uint32_t)len : 0u)));
	if (error != 0) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
mtk_ufs_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	uint32_t part = (uint32_t)minor(dev);
	uint64_t size;

	if (!ufs_ready || mtk_ufs_dead || part >= ufs_part_count) {
		return ENXIO;
	}
	size = ufs_parts[part].blocks * MTK_UFS_BLOCK_SIZE;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = ufs_part_bsize[part];
		return 0;
	case DKIOCSETBLOCKSIZE: {
		uint32_t req = *(uint32_t *)data;

		if (req < 512u || req > MTK_UFS_BLOCK_SIZE || (req & (req - 1u)) != 0u) {
			return EINVAL;
		}
		ufs_part_bsize[part] = req;
		return 0;
	}
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = MTK_UFS_BLOCK_SIZE;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = size / ufs_part_bsize[part];
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0u;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = MTK_UFS_MAX_DATA_BYTES / ufs_part_bsize[part];
		return 0;
	default:
		return ENOTTY;
	}
}

static int
mtk_ufs_psize(dev_t dev)
{
	uint32_t part = (uint32_t)minor(dev);

	return (ufs_ready && !mtk_ufs_dead && part < ufs_part_count) ?
	    (int)ufs_part_bsize[part] : -1;
}

static int
mtk_ufs_cread(dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t part = (uint32_t)minor(dev);
	uint64_t size;
	uint8_t *bounce;
	int error = 0;

	if (!ufs_ready || mtk_ufs_dead || part >= ufs_part_count) {
		return ENXIO;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	size = ufs_parts[part].blocks * MTK_UFS_BLOCK_SIZE;
	bounce = kalloc_data(MTK_UFS_MAX_DATA_BYTES, Z_WAITOK);
	if (bounce == NULL) {
		return ENOMEM;
	}
	while (error == 0 && uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < size) {
		uint64_t at   = (uint64_t)uio_offset(uio);
		uint64_t want = (uint64_t)uio_resid(uio);

		if (want > MTK_UFS_MAX_DATA_BYTES) {
			want = MTK_UFS_MAX_DATA_BYTES;
		}
		if (want > size - at) {
			want = size - at;
		}
		error = mtk_ufs_read_minor(part, at, bounce, want);
		if (error == 0) {
			error = uiomove((caddr_t)bounce, (int)want, uio);
		}
	}
	kfree_data(bounce, MTK_UFS_MAX_DATA_BYTES);
	return error;
}

static const struct bdevsw mtk_ufs_bdevsw = {
	.d_open     = mtk_ufs_open,
	.d_close    = mtk_ufs_close,
	.d_strategy = mtk_ufs_strategy,
	.d_ioctl    = mtk_ufs_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = mtk_ufs_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw mtk_ufs_cdevsw = {
	.d_open       = mtk_ufs_open,
	.d_close      = mtk_ufs_close,
	.d_read       = mtk_ufs_cread,
	.d_write      = eno_rdwrt,
	.d_ioctl      = mtk_ufs_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* ---- SecureDT discovery (/arm-io ranges + /arm-io/ufs reg & dma-region) ---- */

static bool
mtk_ufs_dt_compat_matches(const void *prop, unsigned int size, const char *needle)
{
	const char *p = (const char *)prop;
	size_t nlen = strlen(needle);
	unsigned int pos = 0;

	while (pos < size) {
		size_t slen = strnlen(p + pos, size - pos);

		if (slen == nlen && memcmp(p + pos, needle, nlen) == 0) {
			return true;
		}
		pos += (unsigned int)slen + 1u;
	}
	return false;
}

static bool
mtk_ufs_read_dt(uint64_t *hc_pa_out, uint32_t *hc_sz_out,
    uint64_t *dma_pa_out, uint32_t *dma_sz_out)
{
	DTEntry arm_io = NULL, ufs_node = NULL;
	const void *prop = NULL;
	unsigned int prop_sz = 0;
	uint64_t child_base = 0, parent_base = 0, range_sz = 0;
	uint64_t reg_off, reg_sz, hc_pa, dma_pa, dma_sz;

	if (SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "ranges", &prop, &prop_sz) != kSuccess ||
	    prop == NULL || prop_sz < 24u) {
		hakios_say("mtk-ufs: SecureDT /arm-io ranges missing\n");
		return false;
	}
	{
		uint64_t ranges[3];

		memcpy(ranges, prop, sizeof(ranges));
		child_base  = ranges[0];
		parent_base = ranges[1];
		range_sz    = ranges[2];
	}

	if (SecureDTLookupEntry(NULL, "/arm-io/ufs", &ufs_node) != kSuccess) {
		hakios_say("mtk-ufs: SecureDT /arm-io/ufs node missing\n");
		return false;
	}
	if (SecureDTGetProperty(ufs_node, "compatible", &prop, &prop_sz) != kSuccess ||
	    prop == NULL || !mtk_ufs_dt_compat_matches(prop, prop_sz, "mediatek,mt6897-ufshci")) {
		hakios_say("mtk-ufs: /arm-io/ufs compatible != mediatek,mt6897-ufshci\n");
		return false;
	}
	if (SecureDTGetProperty(ufs_node, "reg", &prop, &prop_sz) != kSuccess ||
	    prop == NULL || prop_sz < 16u) {
		hakios_say("mtk-ufs: /arm-io/ufs reg property missing\n");
		return false;
	}
	{
		uint64_t reg[2];

		memcpy(reg, prop, sizeof(reg));
		reg_off = reg[0];
		reg_sz  = reg[1];
	}
	if (reg_off < child_base || reg_off - child_base >= range_sz ||
	    reg_sz < MTK_UFS_MIN_HC_SIZE || reg_sz > 0x100000ULL) {
		hakios_say("mtk-ufs: /arm-io/ufs reg out of /arm-io range (off=0x%llx sz=0x%llx)\n",
		    reg_off, reg_sz);
		return false;
	}
	hc_pa = parent_base + (reg_off - child_base);

	if (SecureDTGetProperty(ufs_node, "dma-region", &prop, &prop_sz) != kSuccess ||
	    prop == NULL || prop_sz < 16u) {
		hakios_say("mtk-ufs: /arm-io/ufs dma-region property missing\n");
		return false;
	}
	{
		uint64_t dma[2];

		memcpy(dma, prop, sizeof(dma));
		dma_pa = dma[0];
		dma_sz = dma[1];
	}
	if (dma_pa == 0ULL || (dma_pa & 0xfffULL) != 0ULL ||
	    dma_sz < MTK_UFS_DMA_MIN_SIZE || dma_sz > 0x1000000ULL ||
	    dma_pa > MTK_UFS_DMA_4G_LIMIT - dma_sz) {
		hakios_say("mtk-ufs: invalid <4GiB dma-region pa=0x%llx sz=0x%llx\n", dma_pa, dma_sz);
		return false;
	}

	*hc_pa_out  = hc_pa;
	*hc_sz_out  = (uint32_t)reg_sz;
	*dma_pa_out = dma_pa;
	*dma_sz_out = (uint32_t)dma_sz;
	return true;
}

static bool
mtk_ufs_name_exists(const char *name, uint32_t upto)
{
	for (uint32_t i = 0; i < upto; i++) {
		if (strncmp(ufs_parts[i].name, name, MTK_UFS_PART_NAME_MAX) == 0) {
			return true;
		}
	}
	return false;
}

void
hakios_mtk_ufs_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enable = 0;
	uint32_t ver, hce, hcs, ie, dbr, rsr, mdb, mrs, bsize = 0;
	uint64_t lun2_blocks = 0;
	uint8_t *gpt_buf = NULL;
	struct mtk_ufs_gpt_header gpt_hdr;
	struct mtk_ufs_gpt_part *parsed = NULL;
	uint32_t parsed_count = 0, made = 0;
	int err;

	/* Default OFF unless explicitly enabled via boot-arg mtk_ufs=1 */
	if (!PE_parse_boot_argn("mtk_ufs", &enable, sizeof(enable)) || enable == 0u) {
		return;
	}
	if (board == NULL || strcmp(board->name, "degas-mt6897") != 0) {
		return;
	}

	/* Run compile-time/runtime allowlist self-test before touching any MMIO */
	if (!mtk_ufs_whitelist_selftest()) {
		hakios_say("mtk-ufs: FATAL whitelist selftest FAILED; aborting init\n");
		mtk_ufs_dead = true;
		return;
	}

	if (!mtk_ufs_read_dt(&ufs_hc_pa, &ufs_hc_size, &ufs_dma_pa, &ufs_dma_size)) {
		return;
	}

	ufs_hc_va = ml_io_map((vm_offset_t)ufs_hc_pa, (vm_size_t)ufs_hc_size);
	if (ufs_hc_va == 0) {
		hakios_say("mtk-ufs: ml_io_map(hc=0x%llx, 0x%x) failed\n", ufs_hc_pa, ufs_hc_size);
		return;
	}

	/*
	 * Set hakios_normal_nc_lo/hi BEFORE ml_io_map_unmappable(..., VM_WIMG_WCOMB)
	 * so pmap wimg_to_pte maps the <4 GiB reserved DMA arena as Normal Non-Cacheable
	 * instead of Device memory (preventing alignment faults in memcpy/bzero).
	 */
	hakios_normal_nc_lo = (pmap_paddr_t)ufs_dma_pa;
	hakios_normal_nc_hi = (pmap_paddr_t)(ufs_dma_pa + ufs_dma_size);
	hakios_barrier();
	ufs_dma_va = ml_io_map_unmappable((vm_offset_t)ufs_dma_pa, (vm_size_t)ufs_dma_size,
	    VM_WIMG_WCOMB);
	if (ufs_dma_va == 0) {
		hakios_say("mtk-ufs: ml_io_map_unmappable(dma=0x%llx, 0x%x) failed\n",
		    ufs_dma_pa, ufs_dma_size);
		return;
	}

	/* Verify live UFSHCI 4.0 state left by Mu HakiOsUfsPrepare() */
	ver = ufs_rd(MTK_UFSHCI_VER);
	hce = ufs_rd(MTK_UFSHCI_HCE);
	hcs = ufs_rd(MTK_UFSHCI_HCS);
	ie  = ufs_rd(MTK_UFSHCI_IE);
	dbr = ufs_rd(MTK_UFSHCI_UTRLDBR);
	rsr = ufs_rd(MTK_UFSHCI_UTRLRSR);
	mdb = ufs_rd(MTK_UFSHCI_UTMRLDBR);
	mrs = ufs_rd(MTK_UFSHCI_UTMRLRSR);
	if (ver != MTK_UFSHCI_VER_4_0 || (hce & 1u) == 0u ||
	    (hcs & MTK_UFSHCI_HCS_READY_MASK) != MTK_UFSHCI_HCS_READY_MASK ||
	    ie != 0u || dbr != 0u || rsr != 0u || mdb != 0u || mrs != 0u) {
		hakios_say("mtk-ufs: HBA precondition failed ver=0x%x hce=0x%x hcs=0x%x ie=0x%x dbr=0x%x rsr=0x%x\n",
		    ver, hce, hcs, ie, dbr, rsr);
		return;
	}

	/* Point UTRLBA/UTRLBAU at our < 4 GiB DMA arena while UTRLRSR == 0 */
	ufs_wr(MTK_UFSHCI_UTRLBA, (uint32_t)ufs_dma_pa);
	ufs_wr(MTK_UFSHCI_UTRLBAU, 0u);
	if (ufs_rd(MTK_UFSHCI_UTRLBA) != (uint32_t)ufs_dma_pa ||
	    ufs_rd(MTK_UFSHCI_UTRLBAU) != 0u) {
		hakios_say("mtk-ufs: UTRLBA readback failed (0x%08x:0x%08x)\n",
		    ufs_rd(MTK_UFSHCI_UTRLBAU), ufs_rd(MTK_UFSHCI_UTRLBA));
		return;
	}

	hakios_say("mtk-ufs: UFSHCI 4.0 STRICT-RO hc=0x%llx dma=0x%llx/0x%x hcs=0x%x\n",
	    ufs_hc_pa, ufs_dma_pa, ufs_dma_size, hcs);

	/* NOP OUT -> READ CAPACITY(16) (draining SK=6 Unit Attention) */
	lck_mtx_lock(&mtk_ufs_lock);
	err = mtk_ufs_nop_locked();
	if (err == 0) {
		err = mtk_ufs_read_capacity16_locked(&lun2_blocks, &bsize);
	}
	if (err == 0) {
		ufs_lun2_blocks = lun2_blocks;
	}
	lck_mtx_unlock(&mtk_ufs_lock);
	if (err != 0) {
		hakios_say("mtk-ufs: bringup NOP/READCAP16 failed (err=%d)\n", err);
		return;
	}
	hakios_say("mtk-ufs: LUN 2 online: %llu blocks x %u B (%llu MiB), READ-ONLY\n",
	    ufs_lun2_blocks, bsize, (ufs_lun2_blocks * (uint64_t)bsize) >> 20);

	/* Read GPT primary header (LBA 1) + partition entry array (LBAs 2..5) */
	gpt_buf = kalloc_data((1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE, Z_WAITOK);
	if (gpt_buf == NULL) {
		hakios_say("mtk-ufs: out of memory for GPT buffer\n");
		return;
	}
	lck_mtx_lock(&mtk_ufs_lock);
	err = mtk_ufs_read_blocks_locked(1ULL, 1u + MTK_UFS_GPT_ARRAY_BLOCKS, gpt_buf);
	lck_mtx_unlock(&mtk_ufs_lock);
	if (err != 0) {
		hakios_say("mtk-ufs: GPT read LBAs 1..5 failed (err=%d)\n", err);
		kfree_data(gpt_buf, (1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE);
		return;
	}
	if (!mtk_ufs_parse_gpt_header(gpt_buf, ufs_lun2_blocks, &gpt_hdr)) {
		hakios_say("mtk-ufs: GPT primary header / CRC32 check FAILED\n");
		kfree_data(gpt_buf, (1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE);
		return;
	}
	parsed = kalloc_data(sizeof(*parsed) * MTK_UFS_GPT_MAX_PARTS, Z_WAITOK);
	if (parsed == NULL) {
		hakios_say("mtk-ufs: out of memory for GPT partition table\n");
		kfree_data(gpt_buf, (1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE);
		return;
	}
	if (!mtk_ufs_parse_gpt_entries(&gpt_hdr, gpt_buf + MTK_UFS_BLOCK_SIZE,
	    MTK_UFS_GPT_ARRAY_BLOCKS * MTK_UFS_BLOCK_SIZE, ufs_lun2_blocks,
	    parsed, MTK_UFS_GPT_MAX_PARTS, &parsed_count)) {
		hakios_say("mtk-ufs: GPT entry array CRC32 check FAILED\n");
		kfree_data(parsed, sizeof(*parsed) * MTK_UFS_GPT_MAX_PARTS);
		kfree_data(gpt_buf, (1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE);
		return;
	}
	kfree_data(gpt_buf, (1u + MTK_UFS_GPT_ARRAY_BLOCKS) * MTK_UFS_BLOCK_SIZE);
	hakios_say("mtk-ufs: GPT CRC32 OK (hdr=0x%08x arr=0x%08x, %u partitions)\n",
	    gpt_hdr.header_crc32, gpt_hdr.part_array_crc32, parsed_count);

	/* Populate minor table: minor 0 = whole LUN 2, minors 1..N = GPT partitions */
	ufs_parts[0].first_lba  = 0ULL;
	ufs_parts[0].last_lba   = ufs_lun2_blocks - 1ULL;
	ufs_parts[0].blocks     = ufs_lun2_blocks;
	ufs_parts[0].block_size = MTK_UFS_BLOCK_SIZE;
	strlcpy(ufs_parts[0].name, "lun2", sizeof(ufs_parts[0].name));
	ufs_part_bsize[0] = MTK_UFS_BLOCK_SIZE;
	ufs_part_count = 1u;

	for (uint32_t i = 0; i < parsed_count && ufs_part_count < MTK_UFS_MAX_MINORS; i++) {
		struct mtk_ufs_gpt_part *dst = &ufs_parts[ufs_part_count];

		*dst = parsed[i];
		if (mtk_ufs_name_exists(dst->name, ufs_part_count)) {
			snprintf(dst->name, sizeof(dst->name), "p%u_%s", i + 1u, parsed[i].name);
		}
		ufs_part_bsize[ufs_part_count] = MTK_UFS_BLOCK_SIZE;
		if (strcmp(dst->name, "darwin") == 0 || strcmp(dst->name, "super") == 0 ||
		    strcmp(dst->name, "userdata") == 0 || strcmp(dst->name, "boot_b") == 0) {
			hakios_say("mtk-ufs: part[%u] %-20s lba 0x%08llx..0x%08llx (%llu blks)\n",
			    ufs_part_count, dst->name, dst->first_lba, dst->last_lba, dst->blocks);
		}
		ufs_part_count++;
	}
	if (ufs_part_count > 1u) {
		hakios_say("mtk-ufs: parsed %u GPT partitions (first=%s last=%s)\n",
		    ufs_part_count - 1u, ufs_parts[1].name, ufs_parts[ufs_part_count - 1u].name);
	} else {
		hakios_say("mtk-ufs: parsed 0 GPT partitions\n");
	}

	kfree_data(parsed, sizeof(*parsed) * MTK_UFS_GPT_MAX_PARTS);

	ufs_bmajor = bdevsw_add(-1, &mtk_ufs_bdevsw);
	ufs_cmajor = (ufs_bmajor < 0) ? -1 : cdevsw_add_with_bdev(-1, &mtk_ufs_cdevsw, ufs_bmajor);
	if (ufs_bmajor < 0 || ufs_cmajor < 0) {
		hakios_say("mtk-ufs: bdevsw/cdevsw registration failed (%d/%d)\n",
		    ufs_bmajor, ufs_cmajor);
		return;
	}

	for (uint32_t i = 0; i < ufs_part_count; i++) {
		char devname[64];

		snprintf(devname, sizeof(devname), "ufs_%s", ufs_parts[i].name);
		if (devfs_make_node(makedev(ufs_bmajor, (int)i), DEVFS_BLOCK,
		    UID_ROOT, GID_OPERATOR, 0440, "%s", devname) == NULL) {
			hakios_say("mtk-ufs: devfs_make_node(/dev/%s) failed\n", devname);
			continue;
		}
		snprintf(devname, sizeof(devname), "rufs_%s", ufs_parts[i].name);
		(void)devfs_make_node(makedev(ufs_cmajor, (int)i), DEVFS_CHAR,
		    UID_ROOT, GID_OPERATOR, 0440, "%s", devname);
		made++;
	}

	ufs_ready = true;

	/* Publish "darwin" partition as IOKit disk0 when present */
	for (uint32_t i = 1u; i < ufs_part_count; i++) {
		if (strcmp(ufs_parts[i].name, "darwin") == 0) {
			(void)hakios_media_publish("disk0",
			    ufs_parts[i].blocks * MTK_UFS_BLOCK_SIZE,
			    MTK_UFS_BLOCK_SIZE, ufs_bmajor, (int)i);
			hakios_say("mtk-ufs: published /dev/ufs_darwin as IOKit disk0 (%llu MiB)\n",
			    (ufs_parts[i].blocks * MTK_UFS_BLOCK_SIZE) >> 20);
			break;
		}
	}

	hakios_say("mtk-ufs: ready (%u read-only 0440 block+char nodes, major %d/%d)\n",
	    made, ufs_bmajor, ufs_cmajor);
}

void
hakios_mtk_ufs_quiesce(void)
{
	mtk_ufs_dead = true;
	hakios_barrier();
	if (ufs_hc_va == 0) {
		return;
	}
	/* Wait briefly for any active slot-0 read to complete, then stop UTRLRSR. */
	for (uint32_t i = 0; i < 1000u; i++) {
		if ((ufs_rd(MTK_UFSHCI_UTRLDBR) & 1u) == 0u) {
			break;
		}
		spin_us(100u);
	}
	ufs_wr(MTK_UFSHCI_UTRLRSR, 0u);
	for (uint32_t i = 0; i < 1000u; i++) {
		if ((ufs_rd(MTK_UFSHCI_UTRLRSR) & 1u) == 0u) {
			break;
		}
		spin_us(100u);
	}
	ufs_wr(MTK_UFSHCI_IE, 0u);
}

bool
hakios_mtk_ufs_dev(dev_t dev)
{
	int maj = major(dev);

	return ufs_ready && (maj == ufs_bmajor || maj == ufs_cmajor);
}

int
hakios_mtk_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst,
    uint64_t len, uint64_t *bytes)
{
	if (bytes != NULL) {
		*bytes = 0ULL;
	}
	if (!ufs_ready || mtk_ufs_dead || name == NULL || dst == NULL) {
		return ENXIO;
	}
	for (uint32_t i = 0; i < ufs_part_count; i++) {
		if (strcmp(ufs_parts[i].name, name) == 0) {
			uint64_t size = ufs_parts[i].blocks * MTK_UFS_BLOCK_SIZE;
			uint64_t want = len;
			int err;

			if (offset >= size) {
				return 0;
			}
			if (want > size - offset) {
				want = size - offset;
			}
			err = mtk_ufs_read_minor(i, offset, dst, want);
			if (err == 0 && bytes != NULL) {
				*bytes = want;
			}
			return err;
		}
	}
	return ENOENT;
}
