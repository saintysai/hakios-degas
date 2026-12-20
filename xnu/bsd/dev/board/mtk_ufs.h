/*
 * MT6897 UFSHCI 4.0 strictly READ-ONLY polling driver for HakiOS (Xiaomi 14T / degas).
 *
 * 5-layer compile-time & runtime read-only protection:
 *   Layer 1: MTK_UFS_STRICT_READONLY == 1 (zero write/unmap/format/sync/query-write builders).
 *   Layer 2: VFS rejects FWRITE / non-B_READ with EROFS, d_write = eno_rdwrt, DKIOCISWRITABLE = 0.
 *   Layer 3: mtk_ufs_cmd_allowed() strict allowlist (NOP OUT, TUR, READ CAP(16), READ(10), LUN 2 ONLY).
 *   Layer 4: Post-write DMA readback + memcmp + re-check mtk_ufs_cmd_allowed() before UTRLDBR.
 *   Layer 5: Timeout / fatal-IS (0x70880) quarantine (mtk_ufs_dead = true, UTRLRSR = 0).
 *
 * Pure protocol, allowlist, and GPT helpers live here so standalone host unit tests
 * exercise the exact same code compiled into XNU.
 */
#ifndef _HAKIOS_MTK_UFS_H_
#define _HAKIOS_MTK_UFS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Layer 1: Hard compile-time read-only enforcement. */
#define MTK_UFS_STRICT_READONLY         1
#if !defined(MTK_UFS_STRICT_READONLY) || (MTK_UFS_STRICT_READONLY != 1)
#error "MTK_UFS_STRICT_READONLY must be 1: write support is forbidden in mtk_ufs"
#endif

/* Expected Xiaomi 14T (degas / MT6897) UFSHCI 4.0 defaults (discovered from SecureDT). */
#define MTK_UFS_DEFAULT_HC_PA           0x112b0000ULL
#define MTK_UFS_MIN_HC_SIZE             0x3000u
#define MTK_UFS_DEFAULT_DMA_PA          0x44470000ULL
#define MTK_UFS_DMA_MIN_SIZE            0x10000u        /* 64 KiB (< 4 GiB) */
#define MTK_UFS_DMA_4G_LIMIT            0x100000000ULL

/* DMA arena sub-layout (matches Mu CheckpointDxe/UfsCapacity.h & UfsReadCommand.h). */
#define MTK_UFS_UTRD_OFFSET             0x0000u         /* 32-byte slot 0 UTRD */
#define MTK_UFS_UCD_OFFSET              0x1000u         /* 32-byte Command UPIU */
#define MTK_UFS_RESP_OFFSET             0x1080u         /* 64-byte Response UPIU */
#define MTK_UFS_PRDT_OFFSET             0x1100u         /* 16-byte single PRDT entry */
#define MTK_UFS_DATA_OFFSET             0x2000u         /* 56 KiB data window [0x2000..0x10000) */

/* UFSHCI 4.0 register offsets */
#define MTK_UFSHCI_CAP                  0x00u
#define MTK_UFSHCI_VER                  0x08u
#define MTK_UFSHCI_IS                   0x20u
#define MTK_UFSHCI_IE                   0x24u
#define MTK_UFSHCI_HCS                  0x30u
#define MTK_UFSHCI_HCE                  0x34u
#define MTK_UFSHCI_UTRLBA               0x50u
#define MTK_UFSHCI_UTRLBAU              0x54u
#define MTK_UFSHCI_UTRLDBR              0x58u
#define MTK_UFSHCI_UTRLCLR              0x5cu
#define MTK_UFSHCI_UTRLRSR              0x60u
#define MTK_UFSHCI_UTMRLDBR             0x78u
#define MTK_UFSHCI_UTMRLRSR             0x80u

#define MTK_UFSHCI_VER_4_0              0x00000400u
#define MTK_UFSHCI_HCS_READY_MASK       0x0000000fu     /* DP | UTRLRDY | UTMRLRDY | UCRDY */
#define MTK_UFSHCI_FATAL_IS             0x00070880u     /* CEFES|SBFES|HCFES|DFES|UTPES */

/* UTRD field constants */
#define MTK_UFS_UTRD_CT_UFS_STORAGE     (0x1u << 28)
#define MTK_UFS_UTRD_DD_SHIFT           25u
#define MTK_UFS_UTRD_DD_MASK            (0x3u << 25)
#define MTK_UFS_UTRD_DD_NONE            (0x0u << 25)
#define MTK_UFS_UTRD_DD_OUT             (0x1u << 25)    /* FORBIDDEN: host -> device */
#define MTK_UFS_UTRD_DD_IN              (0x2u << 25)    /* device -> host (read) */
#define MTK_UFS_UTRD_DD_RESV            (0x3u << 25)    /* FORBIDDEN */
#define MTK_UFS_UTRD_INT                (0x1u << 24)
#define MTK_UFS_UTRD_CRYPTO_EN          (0x1u << 23)

#define MTK_UFS_UTRD_DW0_NODATA         (MTK_UFS_UTRD_CT_UFS_STORAGE | MTK_UFS_UTRD_DD_NONE | MTK_UFS_UTRD_INT) /* 0x11000000 */
#define MTK_UFS_UTRD_DW0_READ           (MTK_UFS_UTRD_CT_UFS_STORAGE | MTK_UFS_UTRD_DD_IN   | MTK_UFS_UTRD_INT) /* 0x15000000 */
#define MTK_UFS_OCS_SUCCESS             0x00u
#define MTK_UFS_OCS_INVALID             0x0fu
#define MTK_UFS_RESP_DW6                0x00200010u     /* offset=0x20 dwords (0x80 B), len=0x10 dwords (64 B) */
#define MTK_UFS_PRDT_DW7_ONE            0x00400001u     /* offset=0x40 dwords (0x100 B), count=1 */

/* UPIU constants */
#define MTK_UFS_UPIU_SIZE               32u
#define MTK_UFS_RESP_SIZE               64u
#define MTK_UFS_UPIU_NOP_OUT            0x00u
#define MTK_UFS_UPIU_COMMAND            0x01u
#define MTK_UFS_UPIU_NOP_IN             0x20u
#define MTK_UFS_UPIU_RESPONSE           0x21u

#define MTK_UFS_UPIU_FLAG_WRITE         0x20u           /* FORBIDDEN */
#define MTK_UFS_UPIU_FLAG_READ          0x40u
#define MTK_UFS_UPIU_FLAG_OVERFLOW      0x40u           /* Response UPIU overflow */
#define MTK_UFS_UPIU_FLAG_UNDERFLOW     0x20u           /* Response UPIU underflow */

/* Allowed LUN and block transfer geometry */
#define MTK_UFS_LUN_USERDATA            2u              /* LUN 2 ONLY */
#define MTK_UFS_WLUN_MIN                0x80u
#define MTK_UFS_BLOCK_SIZE              4096u
#define MTK_UFS_MAX_BLOCKS              14u             /* 14 * 4096 = 56 KiB <= [0x2000..0x10000) */
#define MTK_UFS_MAX_DATA_BYTES          (MTK_UFS_MAX_BLOCKS * MTK_UFS_BLOCK_SIZE)
#define MTK_UFS_READ_CAP16_BYTES        32u

/* Strictly allowlisted SCSI opcodes */
#define MTK_SCSI_OP_TUR                 0x00u
#define MTK_SCSI_OP_READ_10             0x28u
#define MTK_SCSI_OP_SERVICE_ACTION_IN16 0x9eu
#define MTK_SCSI_SAI_READ_CAP_16        0x10u

/* GPT limits */
#define MTK_UFS_GPT_MAX_PARTS           128u
#define MTK_UFS_GPT_ENTRY_SIZE          128u
#define MTK_UFS_GPT_ARRAY_BLOCKS        4u              /* 128 * 128 = 16384 = 4 * 4096 */
#define MTK_UFS_PART_NAME_MAX           40u

struct mtk_ufs_utrd {
	uint32_t dw[8];
};

struct mtk_ufs_prdt_entry {
	uint32_t base_lo;
	uint32_t base_hi;
	uint32_t reserved;
	uint32_t dbc;
};

struct mtk_ufs_gpt_header {
	uint32_t header_size;
	uint32_t header_crc32;
	uint64_t my_lba;
	uint64_t alternate_lba;
	uint64_t first_usable_lba;
	uint64_t last_usable_lba;
	uint64_t part_entry_lba;
	uint32_t num_part_entries;
	uint32_t part_entry_size;
	uint32_t part_array_crc32;
};

struct mtk_ufs_gpt_part {
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t blocks;
	uint32_t block_size;
	char name[MTK_UFS_PART_NAME_MAX];
};

static inline uint16_t
mtk_ufs_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t
mtk_ufs_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint64_t
mtk_ufs_be64(const uint8_t *p)
{
	return ((uint64_t)mtk_ufs_be32(p) << 32) | (uint64_t)mtk_ufs_be32(p + 4);
}

static inline uint16_t
mtk_ufs_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
mtk_ufs_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
mtk_ufs_le64(const uint8_t *p)
{
	return (uint64_t)mtk_ufs_le32(p) | ((uint64_t)mtk_ufs_le32(p + 4) << 32);
}

static inline bool
mtk_ufs_bytes_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i] != 0u) {
			return false;
		}
	}
	return true;
}

/*
 * Layer 3: Strict read-only UFSHCI command allowlist.
 *
 * Permits ONLY:
 *   - NOP OUT (0x00), no data, LUN field 0
 *   - SCSI TEST UNIT READY (0x00), no data, LUN 2 ONLY
 *   - SCSI READ CAPACITY(16) (0x9e / SA 0x10), 32 bytes DD_IN, LUN 2 ONLY
 *   - SCSI READ(10) (0x28), 1..14 blocks (4096 B each) DD_IN, LUN 2 ONLY, within lun2_blocks
 *
 * Rejects everything else (all writes, unmap, format, sync, query requests,
 * task management, LUN 0/1/3+, well-known LUNs >= 0x80, DD_OUT, UPIU_FLAG_WRITE,
 * crypto, overflow/out-of-range LBAs, length/PRDT mismatches).
 */
static inline bool
mtk_ufs_cmd_allowed(const struct mtk_ufs_utrd *utrd,
    const uint8_t cmd_upiu[MTK_UFS_UPIU_SIZE],
    const struct mtk_ufs_prdt_entry *prdt,
    uint32_t data_bytes,
    uint64_t dma_pa,
    uint32_t dma_size,
    uint64_t lun2_blocks)
{
	uint32_t dd, expected_len;
	uint8_t tx_type, flags, lun, opcode;

	if (utrd == NULL || cmd_upiu == NULL) {
		return false;
	}
	if (dma_pa == 0 || (dma_pa & 0xfffULL) != 0 || dma_size < MTK_UFS_DMA_MIN_SIZE ||
	    dma_pa > MTK_UFS_DMA_4G_LIMIT - (uint64_t)dma_size) {
		return false;
	}

	/* UTRD structural and direction validation */
	if (utrd->dw[1] != 0u || utrd->dw[3] != 0u || utrd->dw[2] != MTK_UFS_OCS_INVALID) {
		return false;
	}
	if (utrd->dw[4] != (uint32_t)(dma_pa + MTK_UFS_UCD_OFFSET) || utrd->dw[5] != 0u) {
		return false;
	}
	if (utrd->dw[6] != MTK_UFS_RESP_DW6) {
		return false;
	}
	if ((utrd->dw[0] & MTK_UFS_UTRD_CRYPTO_EN) != 0u) {
		return false;
	}
	dd = utrd->dw[0] & MTK_UFS_UTRD_DD_MASK;
	if (dd == MTK_UFS_UTRD_DD_OUT || dd == MTK_UFS_UTRD_DD_RESV) {
		return false;
	}

	tx_type = cmd_upiu[0];
	flags   = cmd_upiu[1];
	lun     = cmd_upiu[2];

	/* Hard-reject UPIU WRITE flag unconditionally */
	if ((flags & MTK_UFS_UPIU_FLAG_WRITE) != 0u) {
		return false;
	}
	/* Bytes 4..11 must be zero (Command Set = SCSI 0, no Query/EHS/DataSegment) */
	if (!mtk_ufs_bytes_zero(cmd_upiu + 4, 8)) {
		return false;
	}

	expected_len = mtk_ufs_be32(cmd_upiu + 12);
	if (expected_len != data_bytes) {
		return false;
	}

	if (data_bytes == 0u) {
		if (utrd->dw[0] != MTK_UFS_UTRD_DW0_NODATA || utrd->dw[7] != 0u || flags != 0u) {
			return false;
		}
	} else {
		if (utrd->dw[0] != MTK_UFS_UTRD_DW0_READ ||
		    utrd->dw[7] != MTK_UFS_PRDT_DW7_ONE ||
		    flags != MTK_UFS_UPIU_FLAG_READ ||
		    prdt == NULL) {
			return false;
		}
		if (data_bytes > MTK_UFS_MAX_DATA_BYTES ||
		    (data_bytes & 3u) != 0u ||
		    MTK_UFS_DATA_OFFSET + data_bytes > dma_size) {
			return false;
		}
		if (prdt->base_lo != (uint32_t)(dma_pa + MTK_UFS_DATA_OFFSET) ||
		    prdt->base_hi != 0u ||
		    prdt->reserved != 0u ||
		    prdt->dbc != (data_bytes - 1u)) {
			return false;
		}
	}

	if (tx_type == MTK_UFS_UPIU_NOP_OUT) {
		if (data_bytes != 0u || lun != 0u) {
			return false;
		}
		return mtk_ufs_bytes_zero(cmd_upiu + 16, 16);
	}

	if (tx_type != MTK_UFS_UPIU_COMMAND) {
		return false;
	}

	/* Strictly LUN 2 ONLY for all SCSI commands (rejects LUN 0, LUN 1, LUN 3+, WLUN >= 0x80). */
	if (lun != MTK_UFS_LUN_USERDATA || lun >= MTK_UFS_WLUN_MIN) {
		return false;
	}

	opcode = cmd_upiu[16];
	switch (opcode) {
	case MTK_SCSI_OP_TUR:
		if (data_bytes != 0u) {
			return false;
		}
		return mtk_ufs_bytes_zero(cmd_upiu + 17, 15);

	case MTK_SCSI_OP_SERVICE_ACTION_IN16: {
		uint32_t alloc_len;

		if (data_bytes != MTK_UFS_READ_CAP16_BYTES) {
			return false;
		}
		if (cmd_upiu[17] != MTK_SCSI_SAI_READ_CAP_16) {
			return false;
		}
		if (!mtk_ufs_bytes_zero(cmd_upiu + 18, 8)) {
			return false;
		}
		alloc_len = mtk_ufs_be32(cmd_upiu + 26);
		if (alloc_len != MTK_UFS_READ_CAP16_BYTES ||
		    cmd_upiu[30] != 0u || cmd_upiu[31] != 0u) {
			return false;
		}
		return true;
	}

	case MTK_SCSI_OP_READ_10: {
		uint32_t lba, blocks;

		if (cmd_upiu[17] != 0u || cmd_upiu[22] != 0u ||
		    !mtk_ufs_bytes_zero(cmd_upiu + 25, 7)) {
			return false;
		}
		lba    = mtk_ufs_be32(cmd_upiu + 18);
		blocks = mtk_ufs_be16(cmd_upiu + 23);
		if (blocks == 0u || blocks > MTK_UFS_MAX_BLOCKS) {
			return false;
		}
		if (data_bytes != blocks * MTK_UFS_BLOCK_SIZE) {
			return false;
		}
		if (lun2_blocks == 0ULL ||
		    (uint64_t)lba >= lun2_blocks ||
		    (uint64_t)blocks > (lun2_blocks - (uint64_t)lba)) {
			return false;
		}
		return true;
	}

	default:
		return false;
	}
}

/* ---- Read-only packet builders (zero write/unmap/format/sync/query builders exist) ---- */

static inline void
mtk_ufs_fill_utrd_prdt(struct mtk_ufs_utrd *utrd, struct mtk_ufs_prdt_entry *prdt,
    uint32_t data_bytes, uint64_t dma_pa)
{
	for (size_t i = 0; i < 8; i++) {
		utrd->dw[i] = 0u;
	}
	utrd->dw[0] = (data_bytes != 0u) ? MTK_UFS_UTRD_DW0_READ : MTK_UFS_UTRD_DW0_NODATA;
	utrd->dw[2] = MTK_UFS_OCS_INVALID;
	utrd->dw[4] = (uint32_t)(dma_pa + MTK_UFS_UCD_OFFSET);
	utrd->dw[5] = 0u;
	utrd->dw[6] = MTK_UFS_RESP_DW6;
	if (data_bytes != 0u && prdt != NULL) {
		utrd->dw[7]    = MTK_UFS_PRDT_DW7_ONE;
		prdt->base_lo  = (uint32_t)(dma_pa + MTK_UFS_DATA_OFFSET);
		prdt->base_hi  = 0u;
		prdt->reserved = 0u;
		prdt->dbc      = data_bytes - 1u;
	}
}

static inline void
mtk_ufs_build_nop_out(struct mtk_ufs_utrd *utrd, uint8_t upiu[MTK_UFS_UPIU_SIZE],
    uint8_t tag, uint64_t dma_pa)
{
	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		upiu[i] = 0u;
	}
	upiu[0] = MTK_UFS_UPIU_NOP_OUT;
	upiu[3] = tag;
	mtk_ufs_fill_utrd_prdt(utrd, NULL, 0u, dma_pa);
}

static inline void
mtk_ufs_build_tur(struct mtk_ufs_utrd *utrd, uint8_t upiu[MTK_UFS_UPIU_SIZE],
    uint8_t tag, uint64_t dma_pa)
{
	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		upiu[i] = 0u;
	}
	upiu[0]  = MTK_UFS_UPIU_COMMAND;
	upiu[2]  = MTK_UFS_LUN_USERDATA;
	upiu[3]  = tag;
	upiu[16] = MTK_SCSI_OP_TUR;
	mtk_ufs_fill_utrd_prdt(utrd, NULL, 0u, dma_pa);
}

static inline void
mtk_ufs_build_read_cap16(struct mtk_ufs_utrd *utrd, struct mtk_ufs_prdt_entry *prdt,
    uint8_t upiu[MTK_UFS_UPIU_SIZE], uint8_t tag, uint64_t dma_pa)
{
	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		upiu[i] = 0u;
	}
	upiu[0]  = MTK_UFS_UPIU_COMMAND;
	upiu[1]  = MTK_UFS_UPIU_FLAG_READ;
	upiu[2]  = MTK_UFS_LUN_USERDATA;
	upiu[3]  = tag;
	upiu[15] = MTK_UFS_READ_CAP16_BYTES;
	upiu[16] = MTK_SCSI_OP_SERVICE_ACTION_IN16;
	upiu[17] = MTK_SCSI_SAI_READ_CAP_16;
	upiu[29] = MTK_UFS_READ_CAP16_BYTES;
	mtk_ufs_fill_utrd_prdt(utrd, prdt, MTK_UFS_READ_CAP16_BYTES, dma_pa);
}

static inline void
mtk_ufs_build_read10(struct mtk_ufs_utrd *utrd, struct mtk_ufs_prdt_entry *prdt,
    uint8_t upiu[MTK_UFS_UPIU_SIZE], uint32_t lba, uint16_t blocks, uint8_t tag, uint64_t dma_pa)
{
	uint32_t bytes = (uint32_t)blocks * MTK_UFS_BLOCK_SIZE;

	for (size_t i = 0; i < MTK_UFS_UPIU_SIZE; i++) {
		upiu[i] = 0u;
	}
	upiu[0]  = MTK_UFS_UPIU_COMMAND;
	upiu[1]  = MTK_UFS_UPIU_FLAG_READ;
	upiu[2]  = MTK_UFS_LUN_USERDATA;
	upiu[3]  = tag;
	upiu[12] = (uint8_t)(bytes >> 24);
	upiu[13] = (uint8_t)(bytes >> 16);
	upiu[14] = (uint8_t)(bytes >> 8);
	upiu[15] = (uint8_t)bytes;
	upiu[16] = MTK_SCSI_OP_READ_10;
	upiu[18] = (uint8_t)(lba >> 24);
	upiu[19] = (uint8_t)(lba >> 16);
	upiu[20] = (uint8_t)(lba >> 8);
	upiu[21] = (uint8_t)lba;
	upiu[23] = (uint8_t)(blocks >> 8);
	upiu[24] = (uint8_t)blocks;
	mtk_ufs_fill_utrd_prdt(utrd, prdt, bytes, dma_pa);
}

/* ---- IEEE 802.3 CRC32 & GPT header/entry parser ---- */

static inline uint32_t
mtk_ufs_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i];
		for (unsigned bit = 0; bit < 8u; bit++) {
			crc = (crc >> 1) ^ ((0u - (crc & 1u)) & 0xedb88320u);
		}
	}
	return ~crc;
}

static inline bool
mtk_ufs_parse_gpt_header(const uint8_t sector[MTK_UFS_BLOCK_SIZE],
    uint64_t lun2_blocks, struct mtk_ufs_gpt_header *out)
{
	static const uint8_t sig[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
	uint32_t hdr_size, stored_crc, calc_crc, crc = 0xffffffffu;
	struct mtk_ufs_gpt_header h;

	if (sector == NULL || out == NULL || lun2_blocks < 8ULL) {
		return false;
	}
	for (size_t i = 0; i < 8; i++) {
		if (sector[i] != sig[i]) {
			return false;
		}
	}
	hdr_size = mtk_ufs_le32(sector + 12);
	if (hdr_size < 92u || hdr_size > MTK_UFS_BLOCK_SIZE) {
		return false;
	}
	stored_crc = mtk_ufs_le32(sector + 16);
	for (size_t i = 0; i < hdr_size; i++) {
		uint8_t b = (i >= 16u && i < 20u) ? 0u : sector[i];

		crc ^= (uint32_t)b;
		for (unsigned bit = 0; bit < 8u; bit++) {
			crc = (crc >> 1) ^ ((0u - (crc & 1u)) & 0xedb88320u);
		}
	}
	calc_crc = ~crc;
	if (calc_crc != stored_crc) {
		return false;
	}

	h.header_size      = hdr_size;
	h.header_crc32     = stored_crc;
	h.my_lba           = mtk_ufs_le64(sector + 24);
	h.alternate_lba    = mtk_ufs_le64(sector + 32);
	h.first_usable_lba = mtk_ufs_le64(sector + 40);
	h.last_usable_lba  = mtk_ufs_le64(sector + 48);
	h.part_entry_lba   = mtk_ufs_le64(sector + 72);
	h.num_part_entries = mtk_ufs_le32(sector + 80);
	h.part_entry_size  = mtk_ufs_le32(sector + 84);
	h.part_array_crc32 = mtk_ufs_le32(sector + 88);

	if (h.my_lba != 1ULL || h.part_entry_lba != 2ULL ||
	    h.part_entry_size != MTK_UFS_GPT_ENTRY_SIZE ||
	    h.num_part_entries == 0u || h.num_part_entries > MTK_UFS_GPT_MAX_PARTS ||
	    h.last_usable_lba >= lun2_blocks || h.first_usable_lba > h.last_usable_lba) {
		return false;
	}
	*out = h;
	return true;
}

static inline bool
mtk_ufs_utf16le_to_name(const uint8_t *utf16, size_t code_units,
    char *dst, size_t dst_cap)
{
	size_t out_len = 0;

	if (utf16 == NULL || dst == NULL || dst_cap < 2u) {
		return false;
	}
	for (size_t i = 0; i < code_units && out_len + 1u < dst_cap; i++) {
		uint16_t ch = mtk_ufs_le16(utf16 + (i * 2u));

		if (ch == 0u) {
			break;
		}
		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
		    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.') {
			dst[out_len++] = (char)ch;
		} else {
			dst[out_len++] = '_';
		}
	}
	dst[out_len] = '\0';
	return out_len > 0u;
}

static inline bool
mtk_ufs_parse_gpt_entries(const struct mtk_ufs_gpt_header *hdr,
    const uint8_t *array, size_t array_bytes,
    uint64_t lun2_blocks,
    struct mtk_ufs_gpt_part *parts, uint32_t max_parts, uint32_t *out_count)
{
	uint64_t needed;
	uint32_t calc_crc, count = 0;

	if (hdr == NULL || array == NULL || parts == NULL || out_count == NULL) {
		return false;
	}
	needed = (uint64_t)hdr->num_part_entries * (uint64_t)hdr->part_entry_size;
	if (needed == 0ULL || needed > (uint64_t)array_bytes) {
		return false;
	}
	calc_crc = mtk_ufs_crc32(array, (size_t)needed);
	if (calc_crc != hdr->part_array_crc32) {
		return false;
	}
	for (uint32_t i = 0; i < hdr->num_part_entries; i++) {
		const uint8_t *e = array + ((size_t)i * hdr->part_entry_size);
		uint64_t first_lba, last_lba;

		if (mtk_ufs_bytes_zero(e, 16)) {
			continue;
		}
		first_lba = mtk_ufs_le64(e + 32);
		last_lba  = mtk_ufs_le64(e + 40);
		if (first_lba == 0ULL || last_lba < first_lba || last_lba >= lun2_blocks) {
			continue;
		}
		if (count >= max_parts) {
			break;
		}
		parts[count].first_lba  = first_lba;
		parts[count].last_lba   = last_lba;
		parts[count].blocks     = (last_lba - first_lba) + 1ULL;
		parts[count].block_size = MTK_UFS_BLOCK_SIZE;
		if (!mtk_ufs_utf16le_to_name(e + 56, 36u, parts[count].name, sizeof(parts[count].name))) {
			parts[count].name[0] = 'p';
			parts[count].name[1] = (char)('0' + ((i / 100u) % 10u));
			parts[count].name[2] = (char)('0' + ((i / 10u) % 10u));
			parts[count].name[3] = (char)('0' + (i % 10u));
			parts[count].name[4] = '\0';
		}
		count++;
	}
	*out_count = count;
	return true;
}

#ifdef KERNEL
#include <sys/types.h>

void hakios_mtk_ufs_init(void);
void hakios_mtk_ufs_quiesce(void);
bool hakios_mtk_ufs_dev(dev_t dev);
int hakios_mtk_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst,
    uint64_t len, uint64_t *bytes);
#endif /* KERNEL */

#endif /* _HAKIOS_MTK_UFS_H_ */
