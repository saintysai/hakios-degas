/*
 * FocalTech FT3683 touchscreen driver over MT6897 SPI2 FIFO for HakiOS (Xiaomi 14T / degas).
 *
 * Wire framing, LE CRC-16/0x8408, and Type-2 8-byte contact decoding live here so
 * host unit tests exercise the exact same parser compiled into XNU.
 *
 * Reference:
 *   - Mu degasPkg/Drivers/CheckpointDxe/{TouchPower.h,TouchSpi.h}
 *   - Mu diagnostic/degas/touch/{mtk_spi_fifo.h,fts_protocol.h,fts_contact.h}
 *   - Linux drivers/input/touchscreen/degas-ft3683.c
 */
#ifndef _HAKIOS_MTK_FT3683_H_
#define _HAKIOS_MTK_FT3683_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* MT6897 MMIO physical bases */
#define MTK_FT3683_TOPCK_PA         0x10000000ULL
#define MTK_FT3683_GPIO_PA          0x10005000ULL
#define MTK_FT3683_SPI2_PA          0x11012000ULL
#define MTK_FT3683_PERI_PA          0x11036000ULL
#define MTK_FT3683_MMIO_SIZE        0x1000u

/* MT6897 SPI2 registers */
#define MTK_SPI_CFG0                0x00u
#define MTK_SPI_CFG1                0x04u
#define MTK_SPI_TX_DATA             0x10u
#define MTK_SPI_RX_DATA             0x14u
#define MTK_SPI_CMD                 0x18u
#define MTK_SPI_STATUS0             0x1cu
#define MTK_SPI_STATUS1             0x20u
#define MTK_SPI_PAD_SEL             0x24u
#define MTK_SPI_CFG2                0x28u
#define MTK_SPI_CFG3                0x40u

#define MTK_SPI_CMD_ACT             (1u << 0)
#define MTK_SPI_CMD_RESUME          (1u << 1)
#define MTK_SPI_CMD_RESET           (1u << 2)
#define MTK_SPI_CMD_CS_POL          (1u << 7)
#define MTK_SPI_CMD_DMA_MASK        (3u << 10)
#define MTK_SPI_BASE_CMD            ((3u << 12) | (1u << 18) | (1u << 19) | (3u << 22))
#define MTK_SPI_FIFO_BYTES          32u

/* SPI2 clocks in topckgen (0x10000000) & pericfg (0x11036000) */
#define MTK_TOPCK_CLK_UPDATE        0x00cu
#define MTK_TOPCK_CLK_CFG15         0x130u
#define MTK_TOPCK_CLK_CFG15_SET     0x134u
#define MTK_TOPCK_CLK_CFG15_CLR     0x138u
#define MTK_CLK_SPI2_FIELD          0x87000000u     /* PWR_DOWN (bit 31) | MUX (bits 26:24) */
#define MTK_CLK_SPI2_UPDATE         (1u << 13)

#define MTK_PERI_CG_STA             0x010u
#define MTK_PERI_CG_SET             0x024u
#define MTK_PERI_CG_CLR             0x028u
#define MTK_CLK_SPI2_GATE           (1u << 14)

/* GPIO offsets in 0x10005000 (LK pre-configured pins) */
#define MTK_GPIO_DIR1               0x010u          /* GPIO 60 = bit 28 */
#define MTK_GPIO_DIR2               0x020u          /* GPIO 73 = bit 9 */
#define MTK_GPIO_DOUT1              0x110u          /* GPIO 60 reset (+4 SET, +8 CLR) */
#define MTK_GPIO_DOUT2              0x120u          /* GPIO 73 AVDD  (+4 SET, +8 CLR) */
#define MTK_GPIO_DIN0               0x200u          /* GPIO 9 IRQ    (bit 9, active low) */
#define MTK_GPIO_MODE1              0x310u          /* SPI2 4-pin mux == 0x01111000 */
#define MTK_GPIO_MODE7              0x370u          /* GPIO 60 mux [19:16] == 0 */
#define MTK_GPIO_MODE9              0x390u          /* GPIO 73 mux [7:4]   == 0 */

#define MTK_GPIO_BIT_IRQ            (1u << 9)       /* GPIO 9 */
#define MTK_GPIO_BIT_RESET          (1u << 28)      /* GPIO 60 */
#define MTK_GPIO_BIT_AVDD           (1u << 9)       /* GPIO 73 */
#define MTK_GPIO_SPI2_MUX_MASK      0x0ffff000u
#define MTK_GPIO_SPI2_MUX_VAL       0x01111000u

/* FT3683 registers & geometry */
#define FTS_REG_REPORT              0x01u
#define FTS_REG_RAW_MODE            0x9eu
#define FTS_REG_CHIP_ID_L           0x9fu
#define FTS_REG_CHIP_ID_H           0xa3u
#define FTS_CHIP_ID_H_EXPECTED      0x36u
#define FTS_CHIP_ID_L_EXPECTED      0x83u
#define FTS_RAW_MODE_ENABLED        0x41u

#define FTS_SPI_READ_CRC            0xa0u
#define FTS_SPI_HEADER_BYTES        7u
#define FTS_SPI_CRC_BYTES           2u
#define FTS_SPI_OVERHEAD            (FTS_SPI_HEADER_BYTES + FTS_SPI_CRC_BYTES)

/* 32-byte FIFO holds 9 overhead + up to 23 payload bytes -> 20 B = 4B hdr + 2 x 8B contacts (29B frame) */
#define FTS_FIFO_MAX_CONTACTS       2u
#define FTS_REPORT_PAYLOAD_BYTES    20u             /* 4 + 2 * 8 */
#define FTS_REPORT_FRAME_BYTES      (FTS_REPORT_PAYLOAD_BYTES + FTS_SPI_OVERHEAD) /* 29 <= 32 */

#define FTS_MAX_FINGERS             10u
#define FTS_SUPER_RES_SCALE         100u
#define FTS_X_MAX                   121999u
#define FTS_Y_MAX                   271199u

#define FTS_EVENT_DOWN              0u
#define FTS_EVENT_UP                1u
#define FTS_EVENT_CONTACT           2u
#define FTS_EVENT_INVALID           3u

struct mtk_ft3683_contact {
	uint32_t x;
	uint32_t y;
	uint8_t id;
	uint8_t event;
	uint8_t major;
	uint8_t minor;
};

struct mtk_ft3683_report {
	uint8_t count;          /* decoded contacts in contacts[0..count-1] */
	uint8_t reported_count; /* raw count from payload[1] low nibble */
	bool truncated;         /* true if reported_count exceeded payload capacity */
	struct mtk_ft3683_contact contacts[FTS_MAX_FINGERS];
};

/* Reflected CRC-16/CCITT (poly 0x8408, init 0xffff) matching focaltech_touch_rothko.ko */
static inline uint16_t
mtk_ft3683_crc16(const uint8_t *p, size_t n)
{
	uint16_t crc = 0xffffu;

	for (size_t i = 0; i < n; i++) {
		crc ^= (uint16_t)p[i];
		for (unsigned bit = 0; bit < 8u; bit++) {
			crc = (uint16_t)((crc >> 1) ^ ((crc & 1u) ? 0x8408u : 0u));
		}
	}
	return crc;
}

static inline size_t
mtk_ft3683_build_read_frame(uint8_t reg, size_t count, uint8_t *tx, size_t cap)
{
	size_t total;

	if (tx == NULL || count == 0u || count > 512u) {
		return 0u;
	}
	total = count + FTS_SPI_OVERHEAD;
	if (cap < total) {
		return 0u;
	}
	for (size_t i = 0; i < total; i++) {
		tx[i] = 0u;
	}
	tx[0] = reg;
	tx[1] = FTS_SPI_READ_CRC;
	tx[2] = (uint8_t)(count >> 8);
	tx[3] = (uint8_t)count;
	return total;
}

/* Validates status byte rx[3] & 0xa0 == 0 and LE CRC-16; leaves `out` untouched on failure. */
static inline bool
mtk_ft3683_parse_read_reply(const uint8_t *rx, size_t rx_len, size_t count,
    uint8_t *out, size_t out_cap)
{
	uint16_t wire_crc;

	if (rx == NULL || out == NULL || count == 0u || count > 512u ||
	    out_cap < count || rx_len != count + FTS_SPI_OVERHEAD) {
		return false;
	}
	if ((rx[3] & FTS_SPI_READ_CRC) != 0u) {
		return false;
	}
	wire_crc = (uint16_t)((uint16_t)rx[FTS_SPI_HEADER_BYTES + count] |
	    ((uint16_t)rx[FTS_SPI_HEADER_BYTES + count + 1u] << 8));
	if (mtk_ft3683_crc16(rx + FTS_SPI_HEADER_BYTES, count) != wire_crc) {
		return false;
	}
	for (size_t i = 0; i < count; i++) {
		out[i] = rx[FTS_SPI_HEADER_BYTES + i];
	}
	return true;
}

/* Decode one 8-byte Type-2 FT3683 contact record. */
static inline bool
mtk_ft3683_decode_contact8(const uint8_t *rec, size_t rec_len,
    struct mtk_ft3683_contact *out)
{
	struct mtk_ft3683_contact c;
	uint32_t raw_x, raw_y;

	if (rec == NULL || out == NULL || rec_len < 8u) {
		return false;
	}
	c.event = (uint8_t)(rec[0] >> 6);
	c.id    = (uint8_t)(rec[2] >> 4);
	if (c.id >= FTS_MAX_FINGERS || c.event == FTS_EVENT_INVALID) {
		return false;
	}
	raw_x = ((uint32_t)(rec[0] & 0x0fu) << 12) | ((uint32_t)rec[1] << 4) | ((uint32_t)rec[4] >> 4);
	raw_y = ((uint32_t)(rec[2] & 0x0fu) << 12) | ((uint32_t)rec[3] << 4) | ((uint32_t)rec[4] & 0x0fu);
	c.x = (raw_x * FTS_SUPER_RES_SCALE) >> 4;
	c.y = (raw_y * FTS_SUPER_RES_SCALE) >> 4;
	if (c.x > FTS_X_MAX || c.y > FTS_Y_MAX) {
		return false;
	}
	c.major = rec[5] != 0u ? rec[5] : 9u;
	c.minor = rec[6] != 0u ? rec[6] : 9u;
	*out = c;
	return true;
}

/*
 * Decode a Type-2 FT3683 touch report (4-byte header + N x 8-byte contacts).
 * Supports 1-2 contacts inside the 20-byte FIFO payload (29-byte SPI frame <= 32B FIFO)
 * as well as full multi-contact payloads up to 10 fingers.
 * Rejects unknown packet types, zero/out-of-range counts, truncated 1-2 finger frames,
 * duplicate finger IDs, and out-of-bounds coordinates.
 */
static inline bool
mtk_ft3683_decode_report2(const uint8_t *payload, size_t len,
    struct mtk_ft3683_report *out)
{
	struct mtk_ft3683_report r;
	uint8_t raw_count, decode_n;
	size_t max_fit;
	uint16_t seen_ids = 0u;

	if (payload == NULL || out == NULL || len < 12u) {
		return false;
	}
	if ((payload[1] >> 4) != 2u) {
		return false;
	}
	raw_count = payload[1] & 0x0fu;
	if (raw_count == 0u || raw_count > FTS_MAX_FINGERS) {
		return false;
	}
	max_fit = (len - 4u) / 8u;
	if (raw_count <= FTS_FIFO_MAX_CONTACTS) {
		if (max_fit < raw_count) {
			return false;
		}
		decode_n = raw_count;
	} else {
		if (max_fit < FTS_FIFO_MAX_CONTACTS) {
			return false;
		}
		decode_n = (raw_count <= max_fit) ? raw_count : (uint8_t)max_fit;
	}

	r.count          = decode_n;
	r.reported_count = raw_count;
	r.truncated      = (decode_n < raw_count);
	for (uint8_t i = 0; i < decode_n; i++) {
		uint16_t bit;

		if (!mtk_ft3683_decode_contact8(payload + 4u + (8u * (size_t)i), 8u, &r.contacts[i])) {
			return false;
		}
		bit = (uint16_t)(1u << r.contacts[i].id);
		if ((seen_ids & bit) != 0u) {
			return false;
		}
		seen_ids |= bit;
	}
	*out = r;
	return true;
}

static inline uint32_t
mtk_ft3683_norm_x(uint32_t x)
{
	if (x > FTS_X_MAX) {
		x = FTS_X_MAX;
	}
	return (uint32_t)(((uint64_t)x * 65535ULL) / FTS_X_MAX);
}

static inline uint32_t
mtk_ft3683_norm_y(uint32_t y)
{
	if (y > FTS_Y_MAX) {
		y = FTS_Y_MAX;
	}
	return (uint32_t)(((uint64_t)y * 65535ULL) / FTS_Y_MAX);
}

#ifdef KERNEL
void hakios_mtk_ft3683_init(void);
void hakios_mtk_ft3683_quiesce(void);
#endif

#endif /* _HAKIOS_MTK_FT3683_H_ */
