/*
 * MT6897 PMIF SWINF2 SPMI shared helper for HakiOS (Xiaomi 14T / degas).
 *
 * Register layout matches MiCode MT6897 spmi-mtk-pmif-core.c (mt6xxx_regs)
 * and Mu degasPkg/Drivers/CheckpointDxe/{PmicRead.h,TouchPower.h}.
 */
#ifndef _HAKIOS_MTK_PMIF_H_
#define _HAKIOS_MTK_PMIF_H_

#include <stdbool.h>
#include <stdint.h>

#define MTK_PMIF_PA                     0x1cc04000ULL
#define MTK_PMIF_SIZE                   0x1000u

/* MT6897 PMIF SWINF2 register offsets */
#define MTK_PMIF_INIT_DONE              0x000u
#define MTK_PMIF_SWINF_2_ACC            0x880u
#define MTK_PMIF_SWINF_2_WDATA_31_0     0x884u
#define MTK_PMIF_SWINF_2_RDATA_31_0     0x894u
#define MTK_PMIF_SWINF_2_VLD_CLR        0x8a4u
#define MTK_PMIF_SWINF_2_STA            0x8a8u

#define MTK_PMIF_INIT_DONE_BIT          (1u << 0)
#define MTK_PMIF_SWINF_FSM_SHIFT        1u
#define MTK_PMIF_SWINF_FSM_MASK         0x7u
#define MTK_PMIF_SWINF_FSM_IDLE         0u
#define MTK_PMIF_SWINF_FSM_WFVLDCLR     6u

/* SPMI extended register long opcodes (1-byte transfer, bc = 0) */
#define MTK_PMIF_CMD_EXT_READL          0xc0000000u
#define MTK_PMIF_CMD_EXT_WRITEL         0xe0000000u

/* Known Xiaomi 14T (degas) SPMI slave IDs and registers */
#define MTK_PMIF_SID_MT6363             4u
#define MTK_PMIF_SID_MT6368             5u

#define MT6363_REG_KEY_STATUS           0x001eu
#define MT6363_KEY_PWRKEY_BIT           (1u << 1)
#define MT6363_KEY_HOMEKEY_VOLDN_BIT    (1u << 3)

#define MT6368_REG_VTP_ENABLE           0x1c87u
#define MT6368_REG_VTP_TRIM             0x1da4u
#define MT6368_REG_VTP_SELECTOR         0x1da5u

/*
 * Map and verify MT6897 PMIF SWINF2 (idempotent, serialized by internal mutex).
 * Returns 0 on success or an errno (ENODEV / ENOMEM / EIO).
 */
int mtk_pmif_init(void);

/*
 * Read a single byte from SPMI slave `sid` (0..15) register `addr` (0..0xffff).
 * Thread-safe (serialized by internal lck_mtx_t). Returns 0 or errno.
 */
int mtk_pmif_read_byte(uint8_t sid, uint16_t addr, uint8_t *val);

/*
 * Write a single byte to SPMI slave `sid` (0..15) register `addr` (0..0xffff).
 * Thread-safe (serialized by internal lck_mtx_t). Returns 0 or errno.
 */
int mtk_pmif_write_byte(uint8_t sid, uint16_t addr, uint8_t val);

/*
 * Write a single byte and read it back to confirm the hardware latched `val`.
 * Returns 0 on verified match or errno.
 */
int mtk_pmif_write_byte_verified(uint8_t sid, uint16_t addr, uint8_t val);

/*
 * Scoped MT6368 (SID 5) VTP enable bit (0x1c87 bit 0) toggle with readback.
 * Never touches voltage selector (0x1da5) or trim (0x1da4).
 */
int mtk_pmif_vtp_set_enable(bool enable);

#endif /* _HAKIOS_MTK_PMIF_H_ */
