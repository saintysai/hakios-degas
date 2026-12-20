#define MTK_CONNINFRA_HOST_TEST 1

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bsd/dev/board/mtk_conninfra.c"

struct mock_hw {
	/* SPM & bus */
	uint32_t spm_cfg;
	uint32_t conn_ctl;
	uint32_t bus_en[2];
	uint32_t bus_rdy[2];
	uint32_t mirror[2];
	uint32_t srclken_rc;
	uint32_t pins[4];
	uint32_t conn_ip_reads;
	uint32_t conn_ip_ready_after;
	uint32_t conn_ip_val;
	uint32_t host_csr_own;

	/* PMIC SID 4 regs (sparse 0x2000 bytes) */
	int      pmif_init_rc;
	uint8_t  pmic[0x2000];
	uint32_t pmic_writes;
	uint32_t pmic_write_fail_at;

	/* MMIO fault injection */
	uint32_t mmio_writes;
	uint32_t mmio_write_fail_at;
	bool     stall_ack_on;
	bool     stall_ack_off;
	bool     stall_prot_clr;
	bool     stall_prot_set;

	/* SMC mock */
	uint32_t smc_count;
	uint32_t smc_ops[32];
	uint32_t smc_fail_op;
	uint64_t smc_fail_status;
	uint32_t adie_op13_id;
	uint32_t adie_op20_id;
	bool     clock_on_seen;
	bool     clock_off_seen;

	/* Delays */
	uint32_t delay_calls;
	uint32_t delay_180_count;
	uint32_t delay_50_count;
	uint32_t delay_1000_count;

	/* FirmwarePack & MAC */
	bool     have_fwpack;
	bool     have_mac;

	/* Phase 2: MT6368 SID5 + WFSYS MMIO + ROM EMI mock */
	uint8_t  pmic_s5[0x2000];
	uint32_t pmic_s5_writes;
	uint32_t rgu_wfsys_on;
	uint32_t rgu_wf_cpu_rst;
	uint32_t rgu_wf_sw_rst;
	uint32_t cfg_on_pwrctl1;
	uint32_t cfg_on_c2w_slp;
	uint32_t cfg_on_c2w_rdy;
	uint32_t clkgen_coex[2];
	uint32_t host_wf_force_on;
	uint32_t host_wfsys_pwr;
	uint32_t host_mon_en;
	uint32_t host_mon_sel;
	uint32_t host_mon_out;
	uint32_t host_irq_stat;
	uint32_t wf_ip_ver;
	uint32_t wf_rom_idx;
	uint32_t wf_slpprot_rdy;
	uint32_t wf_ls_ctl;
	uint32_t wf_bus_remap;
	uint32_t wf_remap0;
	uint32_t wf_remapC;
	uint32_t wf_wfdma[3];
	uint32_t wf_emi_w0;
	uint32_t wf_emi_date0;
	uint32_t emi_writes;
	bool     have_wf_rom_blob;
	bool     wf_vcn33_mon_fail;
	bool     wf_stall_pwr;
	bool     wf_stall_slp;
	bool     wf_stall_rom_idle;
	bool     wf_stall_drv_own;
	bool     wf_cpu_released;

	/* Safety violation counters */
	uint32_t forbidden_writes;
	char     last_log[256];
};

static void
mock_init_cold(struct mock_hw *m)
{
	memset(m, 0, sizeof(*m));
	m->spm_cfg = 0x00000001u;
	m->conn_ctl = 0x02000012u;
	m->bus_en[0] = 0x00000010u; /* cold LK: owned bits 25,26 clear, unrelated bit 4 set */
	m->bus_en[1] = 0x00000000u;
	m->bus_rdy[0] = 0x06000000u;
	m->bus_rdy[1] = 0x00000003u;
	m->mirror[0] = 0x02000000u;
	m->mirror[1] = 0x00000001u;
	m->srclken_rc = 0x00000001u;
	/* Exact real degas observed initial pinmux + unrelated bits preserved */
	m->pins[0] = 0x80808080u;
	m->pins[1] = 0x11111000u;
	m->pins[2] = 0x00008009u;
	m->pins[3] = 0x000003ffu;
	m->conn_ip_ready_after = 5u; /* 5 DEADFEED then 0x02050400 on 6th read */
	m->conn_ip_val = MTK_CONN_EXPECTED_IP_VER;
	m->host_csr_own = 0x00000004u;

	/* Exact real degas observed cold MT6363 SID4 snapshot */
	m->pmic[MTK_PMIC_REG_VRFIO18_SEL]   = 0xac; /* upper nibble 0xa unrelated, low nibble 0xc */
	m->pmic[MTK_PMIC_REG_VRFIO18_OPCFG] = 0x85; /* bit7=1, low bits unrelated */
	m->pmic[MTK_PMIC_REG_VRFIO18_EN]    = 0x40; /* bits 0..1=0, bit6 unrelated */
	m->pmic[MTK_PMIC_REG_VCN13_OPCFG]   = 0x83;
	m->pmic[MTK_PMIC_REG_VCN13_EN]      = 0x20;
	m->pmic[MTK_PMIC_REG_VCN13_SEL]     = 0x04;
	m->pmic[MTK_PMIC_REG_VCN13_CAL]     = 0x05;
	m->pmic[MTK_PMIC_REG_VRFIO18_CAL]   = 0x02;
	m->pmic[MTK_PMIC_REG_COCLOCK]       = 0x01;
	m->pmic[0x001eu]                    = 0x55; /* key status - must never be written */

	m->smc_fail_op = 0xffffffffu;
	m->adie_op13_id = MTK_CONN_EXPECTED_ADIE_ID;
	m->adie_op20_id = MTK_CONN_EXPECTED_ADIE_ID;
	m->have_fwpack = true;
	m->have_mac = true;

	/* Cold MT6368 SID5 VCN33_2 + WFSYS defaults */
	m->pmic_s5[MTK_PMIC_REG_VCN33_2_VOSEL] = 0x54; /* upper nibble 0x5 preserved, low 0x4 */
	m->pmic_s5[MTK_PMIC_REG_VCN33_2_VOCAL] = 0x02;
	m->pmic_s5[MTK_PMIC_REG_VCN33_2_CON0]  = 0x20; /* bits 0..1=0 */
	m->pmic_s5[MTK_PMIC_REG_VCN33_2_MON]   = 0x00;
	m->cfg_on_pwrctl1 = (1u << 16);
	m->cfg_on_c2w_slp = 1u;
	m->cfg_on_c2w_rdy = (1u << 29) | (1u << 31);
	m->wf_slpprot_rdy = (1u << 23) | (1u << 21);
	m->wf_ip_ver = 0x02050400u;
	m->wf_rom_idx = 0x00000007u;
	m->wf_wfdma[0] = 0x00000001u;
	m->wf_wfdma[1] = 0x00000000u;
	m->wf_wfdma[2] = 0x00000050u;
	m->wf_emi_w0 = 0x20261220u;    /* LK preloaded by default */
	m->wf_emi_date0 = 0x32303236u;
	m->have_wf_rom_blob = true;
}

static int
mock_mmio_rd32(void *ctx, uint64_t pa, uint32_t *val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (pa == MTK_CONN_CFG_PA) { *val = m->spm_cfg; return 0; }
	if (pa == MTK_CONN_CTL_PA) { *val = m->conn_ctl; return 0; }
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_EN0_OFF) { *val = m->bus_en[0]; return 0; }
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_EN1_OFF) { *val = m->bus_en[1]; return 0; }
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY0_OFF) { *val = m->bus_rdy[0]; return 0; }
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_RDY1_OFF) { *val = m->bus_rdy[1]; return 0; }
	if (pa == MTK_CONN_MIRROR0_PA) { *val = m->mirror[0]; return 0; }
	if (pa == MTK_CONN_MIRROR1_PA) { *val = m->mirror[1]; return 0; }
	if (pa == MTK_CONN_SRCLKEN_RC_CFG_PA) { *val = m->srclken_rc; return 0; }
	for (unsigned i = 0; i < 4u; i++) {
		if (pa == k_pin_pa[i]) { *val = m->pins[i]; return 0; }
	}
	if (pa == MTK_CONN_INFRA_VER_PA) {
		m->conn_ip_reads++;
		*val = (m->conn_ip_reads <= m->conn_ip_ready_after) ? 0xdeadfeedu : m->conn_ip_val;
		return 0;
	}
	if (pa == MTK_CONN_HOST_OWN_PA) { *val = m->host_csr_own; return 0; }
	if (pa == MTK_CONN_RGU_WFSYS_ON_PA) { *val = m->rgu_wfsys_on; return 0; }
	if (pa == MTK_CONN_RGU_WF_CPU_RST_PA) { *val = m->rgu_wf_cpu_rst; return 0; }
	if (pa == MTK_CONN_RGU_WF_SW_RST_PA) { *val = m->rgu_wf_sw_rst; return 0; }
	if (pa == MTK_CONN_CFG_ON_PWRCTL1_PA) { *val = m->cfg_on_pwrctl1; return 0; }
	if (pa == MTK_CONN_CFG_ON_C2W_SLP_PA) { *val = m->cfg_on_c2w_slp; return 0; }
	if (pa == MTK_CONN_CFG_ON_C2W_RDY_PA) { *val = m->cfg_on_c2w_rdy; return 0; }
	if (pa == MTK_CONN_HOST_WF_FORCE_ON_PA) { *val = m->host_wf_force_on; return 0; }
	if (pa == MTK_CONN_HOST_WFSYS_PWR_PA) { *val = m->host_wfsys_pwr; return 0; }
	if (pa == MTK_CONN_HOST_MON_EN_PA) { *val = m->host_mon_en; return 0; }
	if (pa == MTK_CONN_HOST_MON_SEL_PA) { *val = m->host_mon_sel; return 0; }
	if (pa == MTK_CONN_HOST_MON_OUT_PA) { *val = m->host_mon_out; return 0; }
	if (pa == MTK_WF_TOP_CFG_IP_VER_PA) { *val = m->wf_ip_ver; return 0; }
	if (pa == MTK_WF_TOP_CFG_ON_ROM_IDX_PA) { *val = m->wf_rom_idx; return 0; }
	if (pa == MTK_WF_TOP_SLPPROT_RDY_PA) { *val = m->wf_slpprot_rdy; return 0; }
	if (pa == MTK_WF_MCU_CONFG_LS_CTL_PA) { *val = m->wf_ls_ctl; return 0; }
	if (pa == MTK_WF_AP2WF_REMAP1_0_PA) { *val = m->wf_remap0; return 0; }
	if (pa == MTK_WF_AP2WF_REMAP1_C_PA) { *val = m->wf_remapC; return 0; }
	if (pa == MTK_WF_WFDMA0_INT_STA_PA) { *val = m->wf_wfdma[0]; return 0; }
	if (pa == MTK_WF_WFDMA0_INT_ENA_PA) { *val = m->wf_wfdma[1]; return 0; }
	if (pa == MTK_WF_WFDMA0_GLO_CFG_PA) { *val = m->wf_wfdma[2]; return 0; }
	m->forbidden_writes++;
	return -1;
}

static int
mock_mmio_wr32(void *ctx, uint64_t pa, uint32_t val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	m->mmio_writes++;
	if (m->mmio_write_fail_at != 0u && m->mmio_writes == m->mmio_write_fail_at) {
		return -1;
	}
	if (pa == MTK_CONN_CTL_PA) {
		uint32_t prev = m->conn_ctl;
		m->conn_ctl = val;
		/* Model ACK bits 30 & 31 tracking PWR_ON (bit2) & PWR_ON_2ND (bit3) */
		if ((val & (1u << 2)) && !m->stall_ack_on) {
			m->conn_ctl |= (1u << 30);
		} else if (!(val & (1u << 2)) && !m->stall_ack_off) {
			m->conn_ctl &= ~(1u << 30);
		}
		if ((val & (1u << 3)) && !m->stall_ack_on) {
			m->conn_ctl |= (1u << 31);
		} else if (!(val & (1u << 3)) && !m->stall_ack_off) {
			m->conn_ctl &= ~(1u << 31);
		}
		(void)prev;
		return 0;
	}
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_SET0_OFF) {
		if (!m->stall_prot_set) {
			m->bus_en[0] |= val;
			m->bus_rdy[0] |= val;
			if (val & (1u << 25)) m->mirror[0] |= (1u << 25);
		}
		return 0;
	}
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_CLR0_OFF) {
		if (!m->stall_prot_clr) {
			m->bus_en[0] &= ~val;
			if (val & (1u << 25)) m->mirror[0] &= ~(1u << 25);
		}
		return 0;
	}
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_SET1_OFF) {
		if (!m->stall_prot_set) {
			m->bus_en[1] |= val;
			m->bus_rdy[1] |= val;
			if (val & 1u) m->mirror[1] |= 1u;
		}
		return 0;
	}
	if (pa == MTK_CONN_BUS_PA + MTK_CONN_BUS_CLR1_OFF) {
		if (!m->stall_prot_clr) {
			m->bus_en[1] &= ~val;
			if (val & 1u) m->mirror[1] &= ~1u;
		}
		return 0;
	}
	for (unsigned i = 0; i < 4u; i++) {
		if (pa == k_pin_pa[i]) {
			if (((m->pins[i] ^ val) & ~k_pin_mask[i]) != 0u) {
				m->forbidden_writes++;
				return -1;
			}
			m->pins[i] = val;
			return 0;
		}
	}
	if (pa == MTK_CONN_HOST_WF_FORCE_ON_PA) { m->host_wf_force_on = val; return 0; }
	if (pa == MTK_CONN_CLKGEN_COEX0_PA) { m->clkgen_coex[0] = val; return 0; }
	if (pa == MTK_CONN_CLKGEN_COEX1_PA) { m->clkgen_coex[1] = val; return 0; }
	if (pa == MTK_CONN_RGU_WF_CPU_RST_PA) {
		m->rgu_wf_cpu_rst = val;
		if (val & 1u) {
			m->wf_cpu_released = true;
			if (!m->wf_stall_rom_idle) {
				m->host_mon_out = MTK_WF_MCU_ROM_DONE_EXPECT;
			}
		} else {
			m->host_mon_out = 0u;
		}
		return 0;
	}
	if (pa == MTK_CONN_CFG_ON_C2W_SLP_PA) {
		m->cfg_on_c2w_slp = val;
		if ((val & 1u) == 0u && !m->wf_stall_slp) {
			m->cfg_on_c2w_rdy = 0u;
			m->wf_slpprot_rdy = 0u;
		} else if (val & 1u) {
			m->cfg_on_c2w_rdy = (1u << 29) | (1u << 31);
			m->wf_slpprot_rdy = (1u << 23) | (1u << 21);
		}
		return 0;
	}
	if (pa == MTK_CONN_RGU_WFSYS_ON_PA) {
		assert((val & 0xffff0000u) == MTK_WF_RGU_KEY);
		m->rgu_wfsys_on = val;
		if ((val & (1u << 7)) && !m->wf_stall_pwr) {
			m->host_wfsys_pwr |= (1u << 30);
		} else if (!(val & (1u << 7))) {
			m->host_wfsys_pwr &= ~(1u << 30);
		}
		return 0;
	}
	if (pa == MTK_CONN_RGU_WF_SW_RST_PA) { m->rgu_wf_sw_rst = val; return 0; }
	if (pa == MTK_WF_MCU_CONFG_LS_CTL_PA) { m->wf_ls_ctl = val; return 0; }
	if (pa == MTK_WF_MCU_BUS_REMAP_PA) { m->wf_bus_remap = val; return 0; }
	if (pa == MTK_WF_AP2WF_REMAP1_0_PA) { m->wf_remap0 = val; return 0; }
	if (pa == MTK_WF_AP2WF_REMAP1_C_PA) { m->wf_remapC = val; return 0; }
	if (pa == MTK_CONN_HOST_MON_EN_PA) { m->host_mon_en = val; return 0; }
	if (pa == MTK_CONN_HOST_MON_SEL_PA) { m->host_mon_sel = val; return 0; }
	if (pa == MTK_CONN_HOST_LPCTL_PA) {
		if ((val & (1u << 1)) && !m->wf_stall_drv_own) {
			m->host_csr_own &= ~(1u << 2);
		}
		return 0;
	}
	if (pa == MTK_CONN_HOST_IRQ_STAT_PA) { m->host_irq_stat = val; return 0; }
	m->forbidden_writes++;
	return -1;
}

static int
mock_pmif_init(void *ctx)
{
	return ((struct mock_hw *)ctx)->pmif_init_rc;
}

static int
mock_pmif_rd8(void *ctx, uint8_t sid, uint16_t reg, uint8_t *val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (sid == MTK_CONN_PMIC_SID_MT6363 && reg < sizeof(m->pmic)) {
		*val = m->pmic[reg];
		return 0;
	}
	if (sid == MTK_CONN_PMIC_SID_MT6368 && reg < sizeof(m->pmic_s5)) {
		*val = m->pmic_s5[reg];
		return 0;
	}
	m->forbidden_writes++;
	return -1;
}

static int
mock_pmif_wr8_verified(void *ctx, uint8_t sid, uint16_t reg, uint8_t val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (sid == MTK_CONN_PMIC_SID_MT6368 && reg < sizeof(m->pmic_s5)) {
		if (reg != MTK_PMIC_REG_VCN33_2_VOSEL && reg != MTK_PMIC_REG_VCN33_2_CON0) {
			m->forbidden_writes++;
			return -1;
		}
		m->pmic_s5_writes++;
		m->pmic_s5[reg] = val;
		if (reg == MTK_PMIC_REG_VCN33_2_CON0) {
			m->pmic_s5[MTK_PMIC_REG_VCN33_2_MON] = ((val & 1u) && !m->wf_vcn33_mon_fail) ? 0x01u : 0x00u;
		}
		return 0;
	}
	if (sid != MTK_CONN_PMIC_SID_MT6363 || reg >= sizeof(m->pmic)) {
		m->forbidden_writes++;
		return -1;
	}
	/* Forbidden calibration & key status guard */
	if (reg == MTK_PMIC_REG_VCN13_SEL || reg == MTK_PMIC_REG_VCN13_CAL ||
	    reg == MTK_PMIC_REG_VRFIO18_CAL || reg == 0x001eu) {
		m->forbidden_writes++;
		return -1;
	}
	m->pmic_writes++;
	if (m->pmic_write_fail_at != 0u && m->pmic_writes == m->pmic_write_fail_at) {
		return -1;
	}
	m->pmic[reg] = val;
	return 0;
}

static int
mock_smc_call(void *ctx, uint32_t fid, uint32_t op, uint32_t a, uint32_t b, uint64_t out[4])
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	assert(fid == MTK_SIP_KERNEL_CONNSYS_CONTROL);
	if (m->smc_count < 32u) {
		m->smc_ops[m->smc_count++] = op;
	}
	out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0;
	if (op == m->smc_fail_op) {
		out[0] = m->smc_fail_status;
		return 0;
	}
	if (op == MTK_CONNSYS_OP_INIT_ATF_DATA) {
		assert(a == 0u && b == 1u);
		out[0] = 0xffffffffu; /* exact stock degas ATF quirk */
		return 0;
	}
	if (op == MTK_CONNSYS_OP_ADIE_TOP_CK_EN) {
		if (a == 1u) m->clock_on_seen = true;
		if (a == 0u) m->clock_off_seen = true;
		out[0] = 0xffffffffu; /* exact stock degas ATF quirk */
		return 0;
	}
	if (op == MTK_CONNSYS_OP_ADIE_CFG) {
		out[0] = 0;
		out[1] = m->adie_op13_id;
		return 0;
	}
	if (op == MTK_CONNSYS_OP_SPI_READ) {
		assert(a == 5u && b == 0x2cu);
		out[0] = 0;
		out[1] = m->adie_op20_id;
		return 0;
	}
	if (op == MTK_CONNSYS_OP_THERMAL_QUERY) {
		out[0] = 0;
		return 0;
	}
	return 0;
}

static void
mock_delay_us(void *ctx, uint32_t us)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	m->delay_calls++;
	if (us == 180u) m->delay_180_count++;
	if (us == 50u) m->delay_50_count++;
	if (us == 1000u) m->delay_1000_count++;
}

static bool
mock_fwpack_find(void *ctx, const char *name, uint64_t *size_out)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (!m->have_fwpack) return false;
	if (strcmp(name, "wifi.cfg") == 0) { *size_out = 1024; return true; }
	if (strcmp(name, "conninfra.cfg") == 0) { *size_out = 512; return true; }
	if (strcmp(name, "soc7_0_ram_mcu_1_1_hdr.bin") == 0) { *size_out = 147124; return true; }
	return false;
}

static bool
mock_get_mac(void *ctx, uint8_t mac[6])
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (!m->have_mac) return false;
	mac[0] = 0x02; mac[1] = 0x68; mac[2] = 0x97; mac[3] = 0xde; mac[4] = 0x9a; mac[5] = 0x01;
	return true;
}

static void
mock_log_line(void *ctx, const char *line)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	snprintf(m->last_log, sizeof(m->last_log), "%s", line);
}

static const uint8_t k_fake_wf_rom[64] = {
	0x77, 0x66, 0x37, 0x30, 0x11, 0x22, 0x33, 0x44,
	0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc,
};

static const uint8_t *
mock_fwpack_read(void *ctx, const char *name, uint64_t *size_out)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (!m->have_wf_rom_blob) return NULL;
	if (strcmp(name, "soc7_0_ram_wmmcu_1b_t_1_hdr.bin") == 0) {
		*size_out = sizeof(k_fake_wf_rom);
		return k_fake_wf_rom;
	}
	return NULL;
}

static int
mock_emi_rd32(void *ctx, uint32_t rel_off, uint32_t *val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	if (rel_off == 0u) { *val = m->wf_emi_w0; return 0; }
	if (rel_off == MTK_WF_DATE_REL_OFS) { *val = m->wf_emi_date0; return 0; }
	*val = 0u;
	return 0;
}

static int
mock_emi_wr32(void *ctx, uint32_t rel_off, uint32_t val)
{
	struct mock_hw *m = (struct mock_hw *)ctx;
	m->emi_writes++;
	if (rel_off == 0u) { m->wf_emi_w0 = val; }
	if (rel_off == MTK_WF_DATE_REL_OFS) { m->wf_emi_date0 = val; }
	return 0;
}

static void
bind_mock(struct mock_hw *m, struct mtk_conninfra_host_ops *ops)
{
	memset(ops, 0, sizeof(*ops));
	ops->ctx = m;
	ops->mmio_rd32 = mock_mmio_rd32;
	ops->mmio_wr32 = mock_mmio_wr32;
	ops->pmif_init = mock_pmif_init;
	ops->pmif_rd8 = mock_pmif_rd8;
	ops->pmif_wr8_verified = mock_pmif_wr8_verified;
	ops->smc_call = mock_smc_call;
	ops->delay_us = mock_delay_us;
	ops->fwpack_find = mock_fwpack_find;
	ops->fwpack_read = mock_fwpack_read;
	ops->emi_rd32 = mock_emi_rd32;
	ops->emi_wr32 = mock_emi_wr32;
	ops->get_mac = mock_get_mac;
	ops->log_line = mock_log_line;
	mtk_conninfra_host_reset_state();
	mtk_conninfra_host_set_ops(ops);
}

int
main(void)
{
	struct mock_hw m;
	struct mtk_conninfra_host_ops ops;
	struct mtk_conninfra_result r;

	/* 1. Disabled mode=0 -> zero hardware touches */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(0, &r) == 0);
	assert(r.code == MTK_WIFI_DISABLED && m.mmio_writes == 0 && m.pmic_writes == 0 && m.smc_count == 0);

	/* 2. QEMU absent (all zeros & all FFs) -> safe abort, zero writes */
	mock_init_cold(&m);
	m.spm_cfg = 0; m.conn_ctl = 0;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) == 0);
	assert(r.code == MTK_WIFI_ERR_QEMU_ABSENT && m.mmio_writes == 0 && m.pmic_writes == 0 && m.smc_count == 0);
	assert(r.fwpack_found == 3u && r.has_mac);

	mock_init_cold(&m);
	m.spm_cfg = 0xffffffffu; m.conn_ctl = 0xffffffffu;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) == 0);
	assert(r.code == MTK_WIFI_ERR_QEMU_ABSENT && m.mmio_writes == 0 && m.pmic_writes == 0 && m.smc_count == 0);

	/* 3. PMIF unavailable -> safe abort, zero writes */
	mock_init_cold(&m);
	m.pmif_init_rc = -1;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) == 0);
	assert(r.code == MTK_WIFI_ERR_PMIF_INIT && m.mmio_writes == 0 && m.pmic_writes == 0 && m.smc_count == 0);

	/* 4. Refusal checks: SPM locked, inherited CONN ON, partial bus-prot, bad RF baseline */
	mock_init_cold(&m); m.spm_cfg = 0x10u;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0 && r.code == MTK_WIFI_ERR_SPM_LOCKED && m.mmio_writes == 0);

	mock_init_cold(&m); m.conn_ctl = MTK_CONN_CTL_STATE_ON;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0 && r.code == MTK_WIFI_ERR_UNEXPECTED_STATE && m.mmio_writes == 0);

	mock_init_cold(&m); m.bus_en[0] = (1u << 25);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0 && r.code == MTK_WIFI_ERR_UNEXPECTED_STATE && m.mmio_writes == 0);

	mock_init_cold(&m); m.pmic[MTK_PMIC_REG_VRFIO18_EN] = 0x01;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0 && r.code == MTK_WIFI_ERR_RF_BASELINE && m.pmic_writes == 0 && m.smc_count == 0);

	mock_init_cold(&m); m.pmic[MTK_PMIC_REG_VCN13_CAL] = 0x07;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0 && r.code == MTK_WIFI_ERR_RF_BASELINE && m.pmic_writes == 0 && m.smc_count == 0);

	/* 5. Happy path Phase 1 (mode=1, cold LK baseline, delayed IP on sample 6) */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) == 0);
	assert(r.code == MTK_WIFI_OK);
	assert(r.conn_ip_ver == MTK_CONN_EXPECTED_IP_VER);
	assert(r.host_csr_own == 0x00000004u);
	assert(r.adie_cfg_id == MTK_CONN_EXPECTED_ADIE_ID);
	assert(r.adie_spi_id == MTK_CONN_EXPECTED_ADIE_ID);
	assert(r.conn_owned && r.conn_restored && r.pins_owned && r.pins_restored && r.rf_owned && r.rf_restored);
	assert(!r.clock_off_failed && m.clock_on_seen && m.clock_off_seen);
	assert(m.forbidden_writes == 0);
	assert(m.delay_180_count == 2u && m.delay_50_count == 1u && m.delay_1000_count == 5u);
	/* Verify exact SMC call order for Phase 1 */
	assert(m.smc_count == 9u);
	assert(m.smc_ops[0] == 0u && m.smc_ops[1] == 10u && m.smc_ops[2] == 70u &&
	       m.smc_ops[3] == 11u && m.smc_ops[4] == 12u && m.smc_ops[5] == 13u &&
	       m.smc_ops[6] == 90u && m.smc_ops[7] == 20u && m.smc_ops[8] == 90u);
	/* Verify exact restoration of all pins, PMIC regs (including unrelated bits), CONN_CTL, and bus-prot */
	assert(m.pins[0] == 0x80808080u && m.pins[1] == 0x11111000u &&
	       m.pins[2] == 0x00008009u && m.pins[3] == 0x000003ffu);
	assert(m.pmic[MTK_PMIC_REG_VRFIO18_SEL] == 0xac &&
	       m.pmic[MTK_PMIC_REG_VRFIO18_OPCFG] == 0x85 &&
	       m.pmic[MTK_PMIC_REG_VRFIO18_EN] == 0x40 &&
	       m.pmic[MTK_PMIC_REG_VCN13_OPCFG] == 0x83 &&
	       m.pmic[MTK_PMIC_REG_VCN13_EN] == 0x20 &&
	       m.pmic[0x001eu] == 0x55);
	assert((m.conn_ctl & MTK_CONN_CTL_STATE_MASK) == MTK_CONN_CTL_STATE_OFF);
	assert((m.bus_en[0] & MTK_CONN_BUS_I_MASK) == MTK_CONN_BUS_I_MASK);
	assert((m.bus_en[1] & MTK_CONN_BUS_C_MASK) == MTK_CONN_BUS_C_MASK);

	/* 6. Warm re-probe (starting from Linux protected OFF state) */
	assert(mtk_conninfra_run_probe(1, &r) == 0);
	assert(r.code == MTK_WIFI_OK && r.conn_restored && r.pins_restored && r.rf_restored);

	/* 7. Happy path Phase 1B (mode=2 extended OP14..19 + OP25 thermal) */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(2, &r) == 0);
	assert(r.code == MTK_WIFI_OK && r.ext_ok && r.conn_restored && r.pins_restored && r.rf_restored);
	assert(m.smc_count == 16u && m.smc_ops[9] == 14u && m.smc_ops[10] == 15u &&
	       m.smc_ops[11] == 16u && m.smc_ops[12] == 17u && m.smc_ops[13] == 18u &&
	       m.smc_ops[14] == 25u && m.smc_ops[15] == 19u);

	/* 8. Fault injection: OP20 SPI read mismatch -> clock-off STILL runs + full restore */
	mock_init_cold(&m);
	m.adie_op20_id = 0x66370000u;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_ADIE_ID && m.clock_on_seen && m.clock_off_seen);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0);
	assert(m.pmic[MTK_PMIC_REG_VRFIO18_SEL] == 0xac && m.pmic[MTK_PMIC_REG_VRFIO18_EN] == 0x40);

	/* 9. Fault injection: OP13 returns error -> full restore */
	mock_init_cold(&m);
	m.smc_fail_op = MTK_CONNSYS_OP_ADIE_CFG;
	m.smc_fail_status = 0xdead0001u;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_ATF_CALL && r.atf_op == MTK_CONNSYS_OP_ADIE_CFG);
	assert(r.conn_restored && r.pins_restored && r.rf_restored);

	/* 10. Fault injection: IP version mismatch -> full restore */
	mock_init_cold(&m);
	m.conn_ip_val = 0xdeadfeedu;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_IP_MISMATCH && r.conn_restored && r.pins_restored && r.rf_restored);

	/* 11. Fault injection: RF write failure on 2nd write -> reverse RF restore, zero CONN touches */
	mock_init_cold(&m);
	m.pmic_write_fail_at = 2u;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_RF_PREPARE && !r.conn_owned && r.rf_restored);
	assert(m.pmic[MTK_PMIC_REG_VRFIO18_SEL] == 0xac && m.pmic[MTK_PMIC_REG_VRFIO18_EN] == 0x40);

	/* 12. Fault injection: CONN power-off restore failure -> RF MUST NOT be disabled while CONN is not OFF */
	mock_init_cold(&m);
	m.stall_ack_off = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(1, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_RESTORE_FAIL && !r.conn_restored && !r.rf_restored);
	assert((m.pmic[MTK_PMIC_REG_VRFIO18_EN] & 1u) == 1u);
	assert((m.pmic[MTK_PMIC_REG_VCN13_EN] & 1u) == 1u);

	/* 13. Quiesce when idle -> safe no-op */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	mtk_conninfra_run_quiesce();
	assert(m.mmio_writes == 0 && m.pmic_writes == 0 && m.smc_count == 0);

	/* 14. Phase 2 mode=2 RO audit: reads MT6368 VCN33_2 + EMI, ZERO SID5/WFSYS writes */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(2, &r) == 0);
	assert(r.code == MTK_WIFI_OK && r.ext_ok && r.wf_emi_preloaded && r.wf_emi_w0 == 0x20261220u);
	assert(r.wf_vcn33_before[0] == 0x54 && r.wf_vcn33_before[2] == 0x20);
	assert(m.pmic_s5_writes == 0u && m.emi_writes == 0u && !r.wf_top_owned && !r.wf_vcn33_owned);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	/* 15. Phase 2 mode=3 happy path (LK-preloaded ROM EMI) + full reverse unwind */
	mock_init_cold(&m);
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) == 0);
	assert(r.code == MTK_WIFI_OK && r.wf_ok && r.wf_ip_ver == 0x02050400u && r.wf_monflg == MTK_WF_MCU_ROM_DONE_EXPECT);
	assert(r.wf_wfdma_glo == 0x00000050u && m.wf_cpu_released && m.emi_writes == 0u);
	assert(r.wf_top_restored && r.wf_vcn33_restored && r.conn_restored && r.pins_restored && r.rf_restored);
	assert((m.rgu_wfsys_on & (1u << 7)) == 0u && (m.rgu_wf_cpu_rst & 1u) == 0u && (m.cfg_on_c2w_slp & 1u) == 1u);
	assert(m.pmic_s5[MTK_PMIC_REG_VCN33_2_VOSEL] == 0x54 && m.pmic_s5[MTK_PMIC_REG_VCN33_2_CON0] == 0x20);
	assert(m.forbidden_writes == 0u);

	/* 16. Phase 2 mode=3 happy path with empty EMI -> stages fwpack ROM + clears coredump + unwind */
	mock_init_cold(&m);
	m.wf_emi_w0 = 0u;
	m.wf_emi_date0 = 0u;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) == 0);
	assert(r.code == MTK_WIFI_OK && r.wf_ok && !r.wf_emi_preloaded && m.emi_writes > 24000u && r.wf_emi_w0 == 0x30376677u);
	assert(r.wf_top_restored && r.wf_vcn33_restored && r.conn_restored && r.pins_restored && r.rf_restored);
	assert(m.forbidden_writes == 0u);

	/* 17. Phase 2 fault injection: VCN33_2_MON fails -> full restore */
	mock_init_cold(&m);
	m.wf_vcn33_mon_fail = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_VCN33 && !r.wf_top_owned && r.wf_vcn33_restored);
	assert(m.pmic_s5[MTK_PMIC_REG_VCN33_2_VOSEL] == 0x54 && m.pmic_s5[MTK_PMIC_REG_VCN33_2_CON0] == 0x20);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	/* 18. Phase 2 fault injection: WFSYS_RGU_OFF timeout -> full reverse unwind */
	mock_init_cold(&m);
	m.wf_stall_pwr = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_PWR_TIMEOUT && r.wf_top_restored && r.wf_vcn33_restored);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	/* 19. Phase 2 fault injection: WFSYS sleep protect timeout -> full reverse unwind */
	mock_init_cold(&m);
	m.wf_stall_slp = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_SLP_TIMEOUT && r.wf_top_restored && r.wf_vcn33_restored);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	/* 20. Phase 2 fault injection: empty EMI & no fwpack ROM -> abort BEFORE WF CPU release + unwind */
	mock_init_cold(&m);
	m.wf_emi_w0 = 0u;
	m.have_wf_rom_blob = false;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_NO_ROM && !m.wf_cpu_released && r.wf_top_restored && r.wf_vcn33_restored);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	/* 21. Phase 2 fault injection: WF-M2 0x1D1E timeout & WF-M3 BN0_LPCTL timeout -> full reverse unwind */
	mock_init_cold(&m);
	m.wf_stall_rom_idle = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_ROM_IDLE && r.wf_top_restored && r.wf_vcn33_restored);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	mock_init_cold(&m);
	m.wf_stall_drv_own = true;
	bind_mock(&m, &ops);
	assert(mtk_conninfra_run_probe(3, &r) != 0);
	assert(r.code == MTK_WIFI_ERR_WF_DRV_OWN && r.wf_top_restored && r.wf_vcn33_restored);
	assert(r.conn_restored && r.pins_restored && r.rf_restored && m.forbidden_writes == 0u);

	printf("ALL 21 test_mtk_conninfra ASSERTION SUITES PASSED (0 forbidden writes)!\n");
	return 0;
}
