/* SPDX-License-Identifier: MIT */
/*
 * MT6897 On-SoC Connsys (conninfra + MT6637 A-die) Phase 1 Bring-Up Driver
 * for HakiOS (Xiaomi 14T / degas).
 *
 * Hardware-verified bring-up & unwind sequence (degas OS3.0.306 / EL3 ATF 0xc2000534):
 *   Gate 0: Read-only FirmwarePack inventory (wifi.cfg, conninfra.cfg, soc7_0_ram_mcu_*)
 *           + /chosen/mac-address-wifi0 lookup.
 *   Gate 1: QEMU-safe SPM/PMIF liveness + cold baseline validation (zero writes on abort).
 *   Gate 2: EL3 ATF OP0 init (config=0, clock=1) + MT6363 SID4 VRFIO18 & VCN13 enable.
 *   Gate 3: GPIO192..202/IOCFG_RT pinmux + SCPSYS CONN power-on + bus-prot clear +
 *           infracfg_ao mirror check + CONN_INFRA_CFG_VERSION (0x02050400) + HOST_CSR.
 *   Gate 4: EL3 ATF OP10/OP70/OP11/OP12/OP13 + OP90(1)/OP20(5,0x2c)/OP90(0) dual-path
 *           MT6637 A-die identification (0x66378a01).
 *   Gate 5: Optional mode>=2 extended conninfra init (OP14..OP19, OP25 thermal query).
 *   Gate 6: Mandatory reverse unwind on EVERY exit path (CONN bus-prot + power-off +
 *           pinmux restore + independent CONN OFF check + RF PMIC reverse restore).
 */
#ifndef _HAKIOS_MTK_CONNINFRA_H_
#define _HAKIOS_MTK_CONNINFRA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Physical MMIO bases (4 KiB pages) from live degas LK DTB */
#define MTK_CONN_SPM_PA                 0x1c001000ULL
#define MTK_CONN_SPM_SIZE               0x1000u
#define MTK_CONN_CFG_OFF                0x000u
#define MTK_CONN_CTL_OFF                0xe04u
#define MTK_CONN_CFG_PA                 (MTK_CONN_SPM_PA + MTK_CONN_CFG_OFF)
#define MTK_CONN_CTL_PA                 (MTK_CONN_SPM_PA + MTK_CONN_CTL_OFF)

#define MTK_CONN_BUS_PA                 0x1002c000ULL
#define MTK_CONN_BUS_SIZE               0x1000u
#define MTK_CONN_BUS_EN0_OFF            0x000u
#define MTK_CONN_BUS_SET0_OFF           0x004u
#define MTK_CONN_BUS_CLR0_OFF           0x008u
#define MTK_CONN_BUS_RDY0_OFF           0x00cu
#define MTK_CONN_BUS_EN1_OFF            0x1c0u
#define MTK_CONN_BUS_SET1_OFF           0x1c4u
#define MTK_CONN_BUS_CLR1_OFF           0x1c8u
#define MTK_CONN_BUS_RDY1_OFF           0x1ccu

#define MTK_CONN_INFRACFG_AO_PA         0x10001000ULL
#define MTK_CONN_INFRACFG_AO_SIZE       0x1000u
#define MTK_CONN_MIRROR0_OFF            0x00cu
#define MTK_CONN_MIRROR1_OFF            0x1ccu
#define MTK_CONN_MIRROR0_PA             (MTK_CONN_INFRACFG_AO_PA + MTK_CONN_MIRROR0_OFF)
#define MTK_CONN_MIRROR1_PA             (MTK_CONN_INFRACFG_AO_PA + MTK_CONN_MIRROR1_OFF)

#define MTK_CONN_SRCLKEN_RC_PA          0x1c00d000ULL
#define MTK_CONN_SRCLKEN_RC_SIZE        0x1000u
#define MTK_CONN_SRCLKEN_RC_CFG_OFF     0x004u
#define MTK_CONN_SRCLKEN_RC_CFG_PA      (MTK_CONN_SRCLKEN_RC_PA + MTK_CONN_SRCLKEN_RC_CFG_OFF)

#define MTK_CONN_GPIO_PA                0x10005000ULL
#define MTK_CONN_GPIO_SIZE              0x1000u
#define MTK_CONN_GPIO_MODE_A_PA         0x10005480ULL
#define MTK_CONN_GPIO_MODE_B_PA         0x10005490ULL

#define MTK_CONN_IOCFG_RT_PA            0x11b20000ULL
#define MTK_CONN_IOCFG_RT_SIZE          0x1000u
#define MTK_CONN_IOCFG_A_PA             0x11b20030ULL
#define MTK_CONN_IOCFG_B_PA             0x11b200d0ULL

#define MTK_CONN_INFRA_CFG_PA           0x18011000ULL
#define MTK_CONN_INFRA_CFG_SIZE         0x1000u
#define MTK_CONN_INFRA_VER_PA           0x18011000ULL

#define MTK_CONN_HOST_CSR_PA            0x18060000ULL
#define MTK_CONN_HOST_CSR_SIZE          0x1000u
#define MTK_CONN_HOST_OWN_PA            0x18060010ULL

/* Reserved EMI regions from live degas LK DTB (consys@18000000 + wifi@18000000) */
#define MTK_CONN_EMI_RESERVED_PA        0x87e00000ULL
#define MTK_CONN_EMI_RESERVED_SIZE      0x00d00000ULL
#define MTK_WF_ROM_EMI_OFFSET           0x00380000ULL
#define MTK_WF_ROM_EMI_PA               (MTK_CONN_EMI_RESERVED_PA + MTK_WF_ROM_EMI_OFFSET) /* 0x88180000 */
#define MTK_WF_ROM_EMI_SIZE             0x00300000u
#define MTK_WF_COREDUMP_REL_OFS         0x00115400u /* 0x495400 - 0x380000 */
#define MTK_WF_COREDUMP_SIZE            0x00018000u /* 96 KiB */
#define MTK_WF_DATE_REL_OFS             0x001154e0u /* 0x4954e0 - 0x380000 */
#define MTK_WIFI_DMA_EMI_PA             0x88b00000ULL
#define MTK_WIFI_DMA_EMI_SIZE           0x01400000ULL

/* Phase 2 WFSYS MMIO bases (verified against degas_live_lk.dtb consys@18000000 & wifi@18000000) */
#define MTK_CONN_RGU_ON_PA              0x18000000ULL
#define MTK_CONN_RGU_WFSYS_ON_PA        (MTK_CONN_RGU_ON_PA + 0x010u)
#define MTK_CONN_RGU_WF_CPU_RST_PA      (MTK_CONN_RGU_ON_PA + 0x120u)
#define MTK_CONN_RGU_WF_SW_RST_PA       (MTK_CONN_RGU_ON_PA + 0x140u)

#define MTK_CONN_CFG_ON_PA              0x18001000ULL
#define MTK_CONN_CFG_ON_PWRCTL1_PA      (MTK_CONN_CFG_ON_PA + 0x210u)
#define MTK_CONN_CFG_ON_C2W_SLP_PA      (MTK_CONN_CFG_ON_PA + 0x440u)
#define MTK_CONN_CFG_ON_C2W_RDY_PA      (MTK_CONN_CFG_ON_PA + 0x444u)

#define MTK_CONN_CLKGEN_TOP_PA          0x18012000ULL
#define MTK_CONN_CLKGEN_COEX0_PA        (MTK_CONN_CLKGEN_TOP_PA + 0x064u)
#define MTK_CONN_CLKGEN_COEX1_PA        (MTK_CONN_CLKGEN_TOP_PA + 0x074u)

#define MTK_CONN_HOST_LPCTL_PA          (MTK_CONN_HOST_CSR_PA + 0x010u)
#define MTK_CONN_HOST_IRQ_STAT_PA       (MTK_CONN_HOST_CSR_PA + 0x014u)
#define MTK_CONN_HOST_WF_FORCE_ON_PA    (MTK_CONN_HOST_CSR_PA + 0x1a4u)
#define MTK_CONN_HOST_WFSYS_PWR_PA      (MTK_CONN_HOST_CSR_PA + 0xa10u)
#define MTK_CONN_HOST_MON_EN_PA         (MTK_CONN_HOST_CSR_PA + 0xb00u)
#define MTK_CONN_HOST_MON_SEL_PA        (MTK_CONN_HOST_CSR_PA + 0xb04u)
#define MTK_CONN_HOST_MON_OUT_PA        (MTK_CONN_HOST_CSR_PA + 0xb10u)

#define MTK_WF_WFDMA0_PA                0x18024000ULL
#define MTK_WF_WFDMA0_INT_STA_PA        (MTK_WF_WFDMA0_PA + 0x200u)
#define MTK_WF_WFDMA0_INT_ENA_PA        (MTK_WF_WFDMA0_PA + 0x204u)
#define MTK_WF_WFDMA0_GLO_CFG_PA        (MTK_WF_WFDMA0_PA + 0x208u)

#define MTK_WF_MCU_BUS_CR_PA            0x18400000ULL
#define MTK_WF_MCU_BUS_REMAP_PA         (MTK_WF_MCU_BUS_CR_PA + 0x120u)

#define MTK_WF_TOP_CFG_PA               0x184b0000ULL
#define MTK_WF_TOP_CFG_IP_VER_PA        (MTK_WF_TOP_CFG_PA + 0x010u)

#define MTK_WF_TOP_CFG_ON_PA            0x184c1000ULL
#define MTK_WF_TOP_CFG_ON_ROM_IDX_PA    (MTK_WF_TOP_CFG_ON_PA + 0x604u)

#define MTK_WF_TOP_SLPPROT_ON_PA        0x184c3000ULL
#define MTK_WF_TOP_SLPPROT_RDY_PA       (MTK_WF_TOP_SLPPROT_ON_PA + 0x00cu)

#define MTK_WF_MCU_CONFG_LS_PA          0x184f0000ULL
#define MTK_WF_MCU_CONFG_LS_CTL_PA      (MTK_WF_MCU_CONFG_LS_PA + 0x440u)

#define MTK_WF_AP2WF_REMAP1_PA          0x18500000ULL
#define MTK_WF_AP2WF_REMAP1_0_PA        (MTK_WF_AP2WF_REMAP1_PA + 0x000u)
#define MTK_WF_AP2WF_REMAP1_C_PA        (MTK_WF_AP2WF_REMAP1_PA + 0x00cu)

#define MTK_WF_RGU_KEY                  0x57460000u
#define MTK_WF_MCU_ROM_DONE_EXPECT      0x00001d1eu

/* MT6368 (SID 5) Wi-Fi PA PMIC VCN33_2 register map (verified in degas_live_lk.dtb second_pmic@5) */
#define MTK_CONN_PMIC_SID_MT6368        5u
#define MTK_PMIC_REG_VCN33_2_CON0       0x1cceu
#define MTK_PMIC_REG_VCN33_2_MON        0x1cd2u
#define MTK_PMIC_REG_VCN33_2_VOCAL      0x1db4u
#define MTK_PMIC_REG_VCN33_2_VOSEL      0x1db5u

/* Hardware masks & expected IDs */
#define MTK_CONN_CTL_STATE_MASK         0xc000001fu
#define MTK_CONN_CTL_STATE_OFF          0x00000012u
#define MTK_CONN_CTL_STATE_ON           0xc000000du
#define MTK_CONN_BUS_I_MASK             0x06000000u
#define MTK_CONN_BUS_C_MASK             0x00000003u

#define MTK_CONN_EXPECTED_IP_VER        0x02050400u
#define MTK_CONN_EXPECTED_ADIE_ID       0x66378a01u

/* MT6363 (SID 4) RF PMIC register map */
#define MTK_CONN_PMIC_SID_MT6363        4u
#define MTK_PMIC_REG_COCLOCK            0x07f4u
#define MTK_PMIC_REG_VCN13_SEL          0x1b3fu
#define MTK_PMIC_REG_VRFIO18_EN         0x1bcdu
#define MTK_PMIC_REG_VRFIO18_OPCFG      0x1bd4u
#define MTK_PMIC_REG_VCN13_EN           0x1d07u
#define MTK_PMIC_REG_VCN13_OPCFG        0x1d16u
#define MTK_PMIC_REG_VRFIO18_CAL        0x1f2bu
#define MTK_PMIC_REG_VRFIO18_SEL        0x1f2cu
#define MTK_PMIC_REG_VCN13_CAL          0x1f88u

/* EL3 ATF SiP SMC FID & verified MT6897 conninfra opcodes */
#define MTK_SIP_KERNEL_CONNSYS_CONTROL  0xc2000534u
#define MTK_CONNSYS_OP_INIT_ATF_DATA    0u
#define MTK_CONNSYS_OP_POLL_CHIPID      10u
#define MTK_CONNSYS_OP_DDIE_CFG         11u
#define MTK_CONNSYS_OP_SPI_MASTER_CFG   12u
#define MTK_CONNSYS_OP_ADIE_CFG         13u
#define MTK_CONNSYS_OP_AFE_SW_PATCH     14u
#define MTK_CONNSYS_OP_AFE_WBG_CAL      15u
#define MTK_CONNSYS_OP_SUBSYS_PLL_INIT  16u
#define MTK_CONNSYS_OP_LOW_POWER_SET    17u
#define MTK_CONNSYS_OP_WAKEUP           18u
#define MTK_CONNSYS_OP_SLEEP            19u
#define MTK_CONNSYS_OP_SPI_READ         20u
#define MTK_CONNSYS_OP_SUBSYS_STATUS    24u
#define MTK_CONNSYS_OP_THERMAL_QUERY    25u
#define MTK_CONNSYS_OP_EMI_REMAP        70u
#define MTK_CONNSYS_OP_ADIE_TOP_CK_EN   90u

/* Error codes */
enum mtk_conninfra_code {
	MTK_WIFI_OK = 0,
	MTK_WIFI_DISABLED = 1,
	MTK_WIFI_ERR_QEMU_ABSENT = 2,
	MTK_WIFI_ERR_PMIF_INIT = 3,
	MTK_WIFI_ERR_IO = 4,
	MTK_WIFI_ERR_UNEXPECTED_STATE = 5,
	MTK_WIFI_ERR_SPM_LOCKED = 6,
	MTK_WIFI_ERR_RF_BASELINE = 7,
	MTK_WIFI_ERR_RF_PREPARE = 8,
	MTK_WIFI_ERR_PINMUX = 9,
	MTK_WIFI_ERR_ACK_TIMEOUT = 10,
	MTK_WIFI_ERR_PROT_TIMEOUT = 11,
	MTK_WIFI_ERR_IP_MISMATCH = 12,
	MTK_WIFI_ERR_ATF_CALL = 13,
	MTK_WIFI_ERR_ADIE_ID = 14,
	MTK_WIFI_ERR_RESTORE_FAIL = 15,
	MTK_WIFI_ERR_WF_VCN33 = 16,
	MTK_WIFI_ERR_WF_PWR_TIMEOUT = 17,
	MTK_WIFI_ERR_WF_SLP_TIMEOUT = 18,
	MTK_WIFI_ERR_WF_IP_VER = 19,
	MTK_WIFI_ERR_WF_NO_ROM = 20,
	MTK_WIFI_ERR_WF_ROM_IDLE = 21,
	MTK_WIFI_ERR_WF_DRV_OWN = 22,
};

struct mtk_conninfra_result {
	uint32_t mode;
	uint32_t code;
	uint32_t stage;
	uint32_t atf_op;
	uint64_t atf_status;
	uint32_t spm_cfg;
	uint32_t ctl_before;
	uint32_t ctl_after;
	uint32_t bus_en_before[2];
	uint32_t bus_rdy_before[2];
	uint32_t mirror[2];
	uint32_t srclken_rc;
	uint32_t conn_ip_ver;
	uint32_t host_csr_own;
	uint32_t adie_cfg_id;
	uint32_t adie_spi_id;
	uint32_t thermal_raw;
	uint32_t pins_before[4];
	uint8_t  rf_before[5];
	uint8_t  rf_vcn13_sel;
	uint8_t  rf_vcn13_cal;
	uint8_t  rf_vrfio18_cal;
	uint8_t  pmic_coclock;
	uint32_t mmio_writes;
	uint32_t fwpack_found;
	uint32_t fwpack_checked;
	bool     has_mac;
	uint8_t  mac_addr[6];
	bool     rf_owned;
	bool     rf_restored;
	bool     conn_owned;
	bool     conn_restored;
	bool     pins_owned;
	bool     pins_restored;
	bool     atf_touched;
	bool     clock_off_failed;
	bool     ext_ok;
	/* Phase 2 (mtk_wifi=2 RO audit / mtk_wifi=3 active WFSYS bring-up) */
	uint8_t  wf_vcn33_before[4]; /* VOSEL, VOCAL, CON0, MON */
	uint8_t  wf_vcn33_mon;
	uint32_t wf_emi_w0;
	uint32_t wf_emi_date0;
	uint32_t wf_ip_ver;
	uint32_t wf_monflg;
	uint32_t wf_rom_idx;
	uint32_t wf_lpctl;
	uint32_t wf_wfdma_sta;
	uint32_t wf_wfdma_ena;
	uint32_t wf_wfdma_glo;
	bool     wf_emi_preloaded;
	bool     wf_vcn33_owned;
	bool     wf_vcn33_restored;
	bool     wf_force_on;
	bool     wf_top_owned;
	bool     wf_top_restored;
	bool     wf_ok;
};

#ifdef MTK_CONNINFRA_HOST_TEST
struct mtk_conninfra_host_ops {
	void *ctx;
	int  (*mmio_rd32)(void *ctx, uint64_t pa, uint32_t *val);
	int  (*mmio_wr32)(void *ctx, uint64_t pa, uint32_t val);
	int  (*pmif_init)(void *ctx);
	int  (*pmif_rd8)(void *ctx, uint8_t sid, uint16_t reg, uint8_t *val);
	int  (*pmif_wr8_verified)(void *ctx, uint8_t sid, uint16_t reg, uint8_t val);
	int  (*smc_call)(void *ctx, uint32_t fid, uint32_t op, uint32_t a, uint32_t b, uint64_t out[4]);
	void (*delay_us)(void *ctx, uint32_t us);
	bool (*fwpack_find)(void *ctx, const char *name, uint64_t *size_out);
	const uint8_t *(*fwpack_read)(void *ctx, const char *name, uint64_t *size_out);
	int  (*emi_rd32)(void *ctx, uint32_t rel_off, uint32_t *val);
	int  (*emi_wr32)(void *ctx, uint32_t rel_off, uint32_t val);
	bool (*get_mac)(void *ctx, uint8_t mac[6]);
	void (*log_line)(void *ctx, const char *line);
};

void mtk_conninfra_host_set_ops(const struct mtk_conninfra_host_ops *ops);
void mtk_conninfra_host_reset_state(void);
int  mtk_conninfra_run_probe(uint32_t mode, struct mtk_conninfra_result *out);
void mtk_conninfra_run_quiesce(void);
#endif /* MTK_CONNINFRA_HOST_TEST */

#ifdef KERNEL
void hakios_mtk_wifi_init(void);
void hakios_mtk_wifi_quiesce(void);
const struct mtk_conninfra_result *hakios_mtk_wifi_result(void);
#endif /* KERNEL */

#endif /* _HAKIOS_MTK_CONNINFRA_H_ */
