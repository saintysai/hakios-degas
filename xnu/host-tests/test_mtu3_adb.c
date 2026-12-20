#define DEGAS_FS_HOST_TEST 1
#define MTU3_HOST_TEST 1

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

typedef uint64_t efi_status;
#define EFI_ERROR_BIT          (1ULL << 63)
#define EFI_SUCCESS            0ULL
#define EFI_INVALID_PARAMETER  (EFI_ERROR_BIT | 2ULL)
#define EFI_NOT_READY          (EFI_ERROR_BIT | 6ULL)
#define EFI_DEVICE_ERROR       (EFI_ERROR_BIT | 7ULL)
#define EFI_ERROR(s)           (((s) & EFI_ERROR_BIT) != 0)

#include "../loader/v080/fs/volume.h"
#include "../loader/v080/fs/lz4.c"
#include "../loader/v080/fs/super.c"
#include "../loader/v080/fs/slot.c"
#include "../loader/v080/fs/ext4.c"
#include "../loader/v080/fs/erofs.c"
#include "../loader/v080/fs/fsfat.c"
#include "../loader/v080/fs/exfat.c"
#include "../loader/v080/fs/volume.c"
#include "../loader/v080/fs/degas_gpt.h"
#include "../loader/v080/fs/degas_fwpack.h"
#include "../loader/v080/usb/degas_usb.h"
#include "../loader/v080/usb/degas_adb.h"

/* ---------------- Virtual MT6897 MTU3 Hardware + USB2 Host Simulator ---------------- */

struct sim_pkt {
	uint8_t data[512];
	uint32_t len;
};

struct sim_hw {
	/* Clock gates: start GATED (bit=1) to verify mtu3_start() ungates both */
	uint32_t topck_sta;
	uint32_t periao_sta;
	/* IPPC regs */
	uint32_t ippc_pw_ctrl0, ippc_pw_ctrl2;
	uint32_t ippc_u3_ctrl, ippc_u2_ctrl;
	uint32_t ippc_dev_rst;
	uint32_t ippc_dev_cap, ippc_hw_id, ippc_hw_sub_id;
	int dev_rst_pulsed;
	/* MAC regs */
	uint32_t lv1_ier, ep_isr, ep_ier, dev_conf, ep_rst, usb3_cfg, pm, common_ie, common_isr;
	uint32_t txq_csr[4], rxq_csr[4];
	uint32_t ep0_csr, ep0_rxcount;
	uint32_t tx1_csr0, tx1_csr1, tx1_csr2;
	uint32_t rx1_csr0, rx1_csr1, rx1_csr2, rx1_csr3;
	/* EP0 FIFOs */
	uint8_t ep0_rx_fifo[64];
	uint32_t ep0_rx_pos;
	uint8_t ep0_tx_fifo[64];
	uint32_t ep0_tx_len;
	/* Captured EP0 IN transfer */
	uint8_t host_ep0_in[512];
	uint32_t host_ep0_in_len;
	int ep0_dataend_seen;
	int ep0_stall_seen;
	/* Bulk EP1 FIFOs & packet queues */
	uint8_t ep1_tx_fifo[512];
	uint32_t ep1_tx_len;
	uint8_t ep1_rx_fifo[512];
	uint32_t ep1_rx_pos, ep1_rx_len;
	/* Host-side queues for ADB bulk streams */
	uint8_t *host_rx_stream;   /* bytes device sent -> host */
	size_t host_rx_len, host_rx_cap;
	struct sim_pkt *host_tx_pkts;
	size_t host_tx_head, host_tx_tail, host_tx_cap;
	int soft_conn_ever_off;
	uint32_t misc_ctrl;
	uint32_t tx1_drain_delay;
};

static struct sim_hw hw;

static void
sim_host_rx_append(const uint8_t *buf, uint32_t n)
{
	if (hw.host_rx_len + n > hw.host_rx_cap) {
		hw.host_rx_cap = (hw.host_rx_cap ? hw.host_rx_cap * 2 : 65536) + n;
		hw.host_rx_stream = realloc(hw.host_rx_stream, hw.host_rx_cap);
		assert(hw.host_rx_stream != NULL);
	}
	memcpy(hw.host_rx_stream + hw.host_rx_len, buf, n);
	hw.host_rx_len += n;
}

static void
sim_host_tx_append(const void *buf, size_t n)
{
	/* Real USB bulk transfer: split into 512-byte packets, preserving transfer boundaries! */
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;
	do {
		uint32_t pkt = (n - off) > 512u ? 512u : (uint32_t)(n - off);
		if (hw.host_tx_tail >= hw.host_tx_cap) {
			hw.host_tx_cap = hw.host_tx_cap ? hw.host_tx_cap * 2 : 256;
			hw.host_tx_pkts = realloc(hw.host_tx_pkts, hw.host_tx_cap * sizeof(struct sim_pkt));
			assert(hw.host_tx_pkts != NULL);
		}
		if (pkt > 0) memcpy(hw.host_tx_pkts[hw.host_tx_tail].data, p + off, pkt);
		hw.host_tx_pkts[hw.host_tx_tail].len = pkt;
		hw.host_tx_tail++;
		off += pkt;
	} while (off < n);
}

static void
sim_feed_next_rx1_pkt(void)
{
	if (hw.rx1_csr0 & MTU3_RX_RXPKTRDY) return;
	if (hw.host_tx_head < hw.host_tx_tail) {
		struct sim_pkt *pkt = &hw.host_tx_pkts[hw.host_tx_head++];
		if (pkt->len > 0) memcpy(hw.ep1_rx_fifo, pkt->data, pkt->len);
		hw.ep1_rx_pos = 0;
		hw.ep1_rx_len = pkt->len;
		hw.rx1_csr3 = (pkt->len << 16);
		hw.rx1_csr0 |= MTU3_RX_RXPKTRDY;
	}
}

uint32_t
mtu3_test_rd32(uint64_t pa)
{
	if (pa == MT6897_TOPCKGEN_BASE + TOPCK_USB_TOP_STA) return hw.topck_sta;
	if (pa == MT6897_PERICFG_AO_BASE + PERIAO_SSUSB_FRMCNT_STA) return hw.periao_sta;
	if (pa >= MT6897_MTU3_IPPC_BASE && pa < MT6897_MTU3_IPPC_BASE + 0x100) {
		uint32_t off = (uint32_t)(pa - MT6897_MTU3_IPPC_BASE);
		switch (off) {
		case IPPC_PW_CTRL0: return hw.ippc_pw_ctrl0;
		case IPPC_PW_CTRL2: return hw.ippc_pw_ctrl2;
		case IPPC_PW_STS1:
			if (!(hw.topck_sta & TOPCK_USB_TOP_BIT) && !(hw.periao_sta & PERIAO_SSUSB_FRMCNT_BIT) &&
			    !(hw.ippc_pw_ctrl0 & IPPC_SW_RST) && !(hw.ippc_pw_ctrl2 & IPPC_DEV_PDN))
				return IPPC_STS1_SYSPLL | IPPC_STS1_REF_RST_B | IPPC_STS1_SYS125_RST_B;
			return 0;
		case IPPC_PW_STS2:
			if (!(hw.ippc_u2_ctrl & (IPPC_U2_PORT_DIS | IPPC_U2_PORT_PDN)))
				return IPPC_STS2_U2_MAC_RST_B;
			return 0;
		case IPPC_DEV_CAP: return hw.ippc_dev_cap;
		case IPPC_U3_CTRL_0P: return hw.ippc_u3_ctrl;
		case IPPC_U2_CTRL_0P: return hw.ippc_u2_ctrl;
		case IPPC_DEV_RST_CTRL: return hw.ippc_dev_rst;
		case IPPC_HW_ID: return hw.ippc_hw_id;
		case IPPC_HW_SUB_ID: return hw.ippc_hw_sub_id;
		default: return 0;
		}
	}
	if (pa >= MT6897_MTU3_MAC_BASE && pa < MT6897_MTU3_MAC_BASE + 0x2e00) {
		uint32_t off = (uint32_t)(pa - MT6897_MTU3_MAC_BASE);
		if (off == MTU3_FIFO0) {
			uint32_t w = 0;
			uint32_t rem = hw.ep0_rxcount > hw.ep0_rx_pos ? hw.ep0_rxcount - hw.ep0_rx_pos : 0;
			uint32_t take = rem < 4 ? rem : 4;
			if (take) memcpy(&w, hw.ep0_rx_fifo + hw.ep0_rx_pos, take);
			hw.ep0_rx_pos += take;
			return w;
		}
		if (off == MTU3_FIFO1) {
			uint32_t w = 0;
			uint32_t rem = hw.ep1_rx_len > hw.ep1_rx_pos ? hw.ep1_rx_len - hw.ep1_rx_pos : 0;
			uint32_t take = rem < 4 ? rem : 4;
			if (take) memcpy(&w, hw.ep1_rx_fifo + hw.ep1_rx_pos, take);
			hw.ep1_rx_pos += take;
			return w;
		}
		if (off >= MTU3_TXQCSR1 && off < MTU3_TXQCSR1 + 0x40 && ((off - MTU3_TXQCSR1) & 0xf) == 0)
			return hw.txq_csr[(off - MTU3_TXQCSR1) >> 4];
		if (off >= MTU3_RXQCSR1 && off < MTU3_RXQCSR1 + 0x40 && ((off - MTU3_RXQCSR1) & 0xf) == 0)
			return hw.rxq_csr[(off - MTU3_RXQCSR1) >> 4];
		switch (off) {
		case MTU3_EPISR: return hw.ep_isr;
		case MTU3_EP0CSR: return hw.ep0_csr;
		case MTU3_RXCOUNT0: return hw.ep0_rxcount;
		case MTU3_TX1CSR0:
			if (hw.tx1_drain_delay > 0) {
				hw.tx1_drain_delay--;
				if (hw.tx1_drain_delay == 0) {
					sim_host_rx_append(hw.ep1_tx_fifo, hw.ep1_tx_len);
					hw.ep1_tx_len = 0;
					hw.tx1_csr0 &= ~MTU3_TX_FIFOFULL;
					hw.tx1_csr0 |= MTU3_TX_FIFOEMPTY;
				}
			}
			return hw.tx1_csr0;
		case MTU3_TX1CSR1: return hw.tx1_csr1;
		case MTU3_TX1CSR2: return hw.tx1_csr2;
		case MTU3_RX1CSR0:
			sim_feed_next_rx1_pkt();
			return hw.rx1_csr0;
		case MTU3_RX1CSR1: return hw.rx1_csr1;
		case MTU3_RX1CSR2: return hw.rx1_csr2;
		case MTU3_RX1CSR3: return hw.rx1_csr3;
		case MTU3_DEVICE_CONF: return hw.dev_conf;
		case MTU3_MISC_CTRL: return hw.misc_ctrl;
		case MTU3_EP_RST: return hw.ep_rst;
		case MTU3_USB3_CONFIG: return hw.usb3_cfg;
		case MTU3_POWER_MANAGEMENT: return hw.pm;
		case MTU3_COMMON_USB_INTR: return hw.common_isr;
		default: return 0;
		}
	}
	return 0;
}

static void
sim_fifo_push(uint8_t *fifo, uint32_t *len, uint32_t cap, const void *src, uint32_t n)
{
	assert(*len + n <= cap);
	memcpy(fifo + *len, src, n);
	*len += n;
}

void
mtu3_test_wr32(uint64_t pa, uint32_t val)
{
	if (pa == MT6897_TOPCKGEN_BASE + TOPCK_USB_TOP_CLR) { hw.topck_sta &= ~val; return; }
	if (pa == MT6897_PERICFG_AO_BASE + PERIAO_SSUSB_FRMCNT_CLR) { hw.periao_sta &= ~val; return; }
	if (pa >= MT6897_MTU3_IPPC_BASE && pa < MT6897_MTU3_IPPC_BASE + 0x100) {
		uint32_t off = (uint32_t)(pa - MT6897_MTU3_IPPC_BASE);
		switch (off) {
		case IPPC_PW_CTRL0: hw.ippc_pw_ctrl0 = val; break;
		case IPPC_PW_CTRL2: hw.ippc_pw_ctrl2 = val; break;
		case IPPC_U3_CTRL_0P: hw.ippc_u3_ctrl = val; break;
		case IPPC_U2_CTRL_0P: hw.ippc_u2_ctrl = val; break;
		case IPPC_DEV_RST_CTRL:
			if (val & IPPC_DEV_SW_RST) hw.dev_rst_pulsed = 1;
			hw.ippc_dev_rst = val;
			break;
		default: break;
		}
		return;
	}
	if (pa >= MT6897_MTU3_MAC_BASE && pa < MT6897_MTU3_MAC_BASE + 0x2e00) {
		uint32_t off = (uint32_t)(pa - MT6897_MTU3_MAC_BASE);
		if (off == MTU3_FIFO0) { sim_fifo_push(hw.ep0_tx_fifo, &hw.ep0_tx_len, 64, &val, 4); return; }
		if (off == MTU3_FIFO1) {
			assert(hw.tx1_drain_delay == 0); /* Regression guard: NEVER write TX1 FIFO before TX_FIFOEMPTY=1! */
			sim_fifo_push(hw.ep1_tx_fifo, &hw.ep1_tx_len, 512, &val, 4);
			hw.tx1_csr0 &= ~MTU3_TX_FIFOEMPTY;
			return;
		}
		if (off >= MTU3_TXQCSR1 && off < MTU3_TXQCSR1 + 0x40 && ((off - MTU3_TXQCSR1) & 0xf) == 0) {
			if (val & MTU3_QMU_STOP) hw.txq_csr[(off - MTU3_TXQCSR1) >> 4] &= ~MTU3_QMU_ACTIVE;
			return;
		}
		if (off >= MTU3_RXQCSR1 && off < MTU3_RXQCSR1 + 0x40 && ((off - MTU3_RXQCSR1) & 0xf) == 0) {
			if (val & MTU3_QMU_STOP) hw.rxq_csr[(off - MTU3_RXQCSR1) >> 4] &= ~MTU3_QMU_ACTIVE;
			return;
		}
		switch (off) {
		case MTU3_LV1IECR: hw.lv1_ier &= ~val; break;
		case MTU3_EPIECR: hw.ep_ier &= ~val; break;
		case MTU3_EPIESR: hw.ep_ier |= val; break;
		case MTU3_EPISR: hw.ep_isr &= ~val; break;
		case MTU3_COMMON_USB_INTR_ENABLE: hw.common_ie = val; break;
		case MTU3_COMMON_USB_INTR: hw.common_isr &= ~val; break;
		case MTU3_MISC_CTRL: hw.misc_ctrl = val; break;
		case MTU3_DEVICE_CONF:
			/* Preserve HW-reported speed bits [2:0] */
			hw.dev_conf = (val & ~MTU3_DEV_SPEED_MSK) | (hw.dev_conf & MTU3_DEV_SPEED_MSK);
			break;
		case MTU3_EP_RST: hw.ep_rst = val; break;
		case MTU3_USB3_CONFIG: hw.usb3_cfg = val; break;
		case MTU3_POWER_MANAGEMENT:
			hw.pm = val;
			if (!(val & MTU3_PM_SOFT_CONN)) hw.soft_conn_ever_off = 1;
			if ((val & (MTU3_PM_HS_ENABLE | MTU3_PM_SOFT_CONN)) == (MTU3_PM_HS_ENABLE | MTU3_PM_SOFT_CONN)) {
				hw.dev_conf = (hw.dev_conf & ~MTU3_DEV_SPEED_MSK) | MTU3_SPEED_HIGH;
			}
			break;
		case MTU3_EP0CSR: {
			/* W1C bits: SETUPPKTRDY, RXPKTRDY, SENTSTALL */
			uint32_t w1c = val & (MTU3_EP0_SETUPPKTRDY | MTU3_EP0_RXPKTRDY | MTU3_EP0_SENTSTALL);
			hw.ep0_csr &= ~w1c;
			hw.ep0_csr = (hw.ep0_csr & (MTU3_EP0_SETUPPKTRDY | MTU3_EP0_RXPKTRDY | MTU3_EP0_SENTSTALL)) |
			             (val & ~(MTU3_EP0_SETUPPKTRDY | MTU3_EP0_RXPKTRDY | MTU3_EP0_SENTSTALL));
			if (val & MTU3_EP0_SENDSTALL) {
				hw.ep0_stall_seen = 1;
				hw.ep0_csr |= MTU3_EP0_SENTSTALL;
				hw.ep0_tx_len = 0;
			}
			if (val & MTU3_EP0_TXPKTRDY) {
				/* Host immediately clocks out EP0 IN packet */
				assert(hw.host_ep0_in_len + hw.ep0_tx_len <= sizeof(hw.host_ep0_in));
				memcpy(hw.host_ep0_in + hw.host_ep0_in_len, hw.ep0_tx_fifo, hw.ep0_tx_len);
				hw.host_ep0_in_len += hw.ep0_tx_len;
				hw.ep0_tx_len = 0;
				hw.ep0_csr &= ~MTU3_EP0_TXPKTRDY;
			}
			if (val & MTU3_EP0_DATAEND) {
				hw.ep0_dataend_seen = 1;
				hw.ep0_csr &= ~MTU3_EP0_DATAEND;
			}
			break;
		}
		case MTU3_TX1CSR0: {
			assert((val & MTU3_TX_DMAREQEN) == 0); /* Enforce PURE PIO! */
			uint32_t w1c = val & MTU3_TX_SENTSTALL;
			hw.tx1_csr0 &= ~w1c;
			hw.tx1_csr0 = (hw.tx1_csr0 & MTU3_TX_SENTSTALL) | (val & ~MTU3_TX_SENTSTALL);
			if (val & MTU3_TX_TXPKTRDY) {
				/* Real MT6897 hardware: TXPKTRDY clears while packet awaits host IN token! */
				hw.tx1_csr0 &= ~(MTU3_TX_TXPKTRDY | MTU3_TX_FIFOEMPTY);
				hw.tx1_csr0 |= MTU3_TX_FIFOFULL;
				hw.tx1_drain_delay = 3u;
			} else {
				hw.tx1_csr0 &= ~MTU3_TX_FIFOFULL;
				hw.tx1_csr0 |= MTU3_TX_FIFOEMPTY;
			}
			break;
		}
		case MTU3_TX1CSR1: hw.tx1_csr1 = val; break;
		case MTU3_TX1CSR2: hw.tx1_csr2 = val; break;
		case MTU3_RX1CSR0: {
			assert((val & MTU3_RX_DMAREQEN) == 0); /* Enforce PURE PIO! */
			uint32_t w1c = val & (MTU3_RX_RXPKTRDY | MTU3_RX_SENTSTALL);
			hw.rx1_csr0 &= ~w1c;
			hw.rx1_csr0 = (hw.rx1_csr0 & (MTU3_RX_RXPKTRDY | MTU3_RX_SENTSTALL)) |
			              (val & ~(MTU3_RX_RXPKTRDY | MTU3_RX_SENTSTALL));
			if (w1c & MTU3_RX_RXPKTRDY) {
				hw.ep1_rx_pos = hw.ep1_rx_len = 0;
				hw.rx1_csr3 = 0;
			}
			break;
		}
		case MTU3_RX1CSR1: hw.rx1_csr1 = val; break;
		case MTU3_RX1CSR2: hw.rx1_csr2 = val; break;
		default: break;
		}
	}
}

void mtu3_test_wr16(uint64_t pa, uint16_t val) {
	if (pa == MT6897_MTU3_MAC_BASE + MTU3_FIFO0) sim_fifo_push(hw.ep0_tx_fifo, &hw.ep0_tx_len, 64, &val, 2);
	else if (pa == MT6897_MTU3_MAC_BASE + MTU3_FIFO1) sim_fifo_push(hw.ep1_tx_fifo, &hw.ep1_tx_len, 512, &val, 2);
}
void mtu3_test_wr8(uint64_t pa, uint8_t val) {
	if (pa == MT6897_MTU3_MAC_BASE + MTU3_FIFO0) sim_fifo_push(hw.ep0_tx_fifo, &hw.ep0_tx_len, 64, &val, 1);
	else if (pa == MT6897_MTU3_MAC_BASE + MTU3_FIFO1) sim_fifo_push(hw.ep1_tx_fifo, &hw.ep1_tx_len, 512, &val, 1);
}
void mtu3_test_stall_us(uint32_t us) { (void)us; }

/* Host helper: issue a USB2 control SETUP transaction and poll until DATAEND or STALL */
static int sim_saw_connected = 0;
static int
host_ctrl_xfer(uint8_t bmReq, uint8_t bReq, uint16_t wVal, uint16_t wIdx, uint16_t wLen)
{
	uint8_t setup[8] = {
		bmReq, bReq,
		(uint8_t)(wVal & 0xff), (uint8_t)(wVal >> 8),
		(uint8_t)(wIdx & 0xff), (uint8_t)(wIdx >> 8),
		(uint8_t)(wLen & 0xff), (uint8_t)(wLen >> 8),
	};
	memcpy(hw.ep0_rx_fifo, setup, 8);
	hw.ep0_rx_pos = 0;
	hw.ep0_rxcount = 8;
	hw.host_ep0_in_len = 0;
	hw.ep0_dataend_seen = 0;
	hw.ep0_stall_seen = 0;
	hw.ep0_csr |= MTU3_EP0_SETUPPKTRDY;

	for (int iter = 0; iter < 64; iter++) {
		uint32_t st = 0, xst = 0; uint8_t ep = 0; uint64_t bytes = 0;
		if (degas_usb_poll_event(&st, &ep, &xst, &bytes) == DEGAS_USB_EVENT_STATE && st == DEGAS_USB_STATE_CONNECTED) sim_saw_connected = 1;
		if (hw.ep0_dataend_seen) return 1;
		if (hw.ep0_stall_seen) return 0;
	}
	assert(!"EP0 control transfer timed out");
	return 0;
}

/* Host helper: push one ADB message onto host->device bulk stream */
static void
host_adb_queue_msg(uint32_t cmd, uint32_t arg0, uint32_t arg1, const void *data, uint32_t len)
{
	struct adb_hdr h = { cmd, arg0, arg1, len, 0, cmd ^ 0xffffffffu };
	const uint8_t *p = (const uint8_t *)data;
	for (uint32_t i = 0; i < len; i++) h.data_crc32 += p[i];
	sim_host_tx_append(&h, sizeof(h));
	if (len > 0) sim_host_tx_append(data, len);
}

/* Host helper: parse next ADB message from device->host captured stream */
static int
host_adb_pop_msg(size_t *cursor, struct adb_hdr *out_h, uint8_t **out_data)
{
	if (*cursor + sizeof(struct adb_hdr) > hw.host_rx_len) return 0;
	memcpy(out_h, hw.host_rx_stream + *cursor, sizeof(*out_h));
	assert(out_h->magic == (out_h->command ^ 0xffffffffu));
	assert(*cursor + sizeof(struct adb_hdr) + out_h->data_length <= hw.host_rx_len);
	*cursor += sizeof(struct adb_hdr);
	*out_data = hw.host_rx_stream + *cursor;
	uint32_t sum = 0;
	for (uint32_t i = 0; i < out_h->data_length; i++) sum += (*out_data)[i];
	assert(sum == out_h->data_crc32);
	*cursor += out_h->data_length;
	return 1;
}

/* Test env callbacks */
static const char fake_log[] = "DEGAS_UEFI_LOG_LINE_1\nDEGAS_FWPACK_OK\n";
static const char *cb_get_log(uint32_t *len) { *len = sizeof(fake_log) - 1; return fake_log; }
static uint8_t fake_fdt[64];
static const uint8_t *cb_get_fdt(uint32_t *len) { *len = sizeof(fake_fdt); return fake_fdt; }
static void cb_print_memmap(void (*emit)(const char *s, uint32_t len)) {
	static const char mm[] = "0x40000000..0x48170000 Reserved\n0x140000000..0x32d400000 Conventional\n";
	emit(mm, sizeof(mm) - 1);
}
static int reboot_called = 0;
static void cb_reboot(const char *m) { (void)m; reboot_called++; }

struct mem_disk { const uint8_t *data; uint64_t size; uint32_t bs; };
static int mem_disk_read(void *ctx, uint64_t lba, uint64_t bytes, void *buf) {
	const struct mem_disk *d = (const struct mem_disk *)ctx;
	uint64_t off = lba * (uint64_t)d->bs;
	if (off > d->size || bytes > d->size - off) return 0;
	memcpy(buf, d->data + off, (size_t)bytes);
	return 1;
}

/* Collect all WRTE payloads on a single non-interactive command stream */
static void
run_adb_one_cmd(uint32_t local_id, const char *service, uint8_t **out_buf, size_t *out_len)
{
	/* Queue OPEN + enough OKAY replies for up to 32 WRTE chunks */
	size_t rx_cur = hw.host_rx_len;
	host_adb_queue_msg(ADB_OPEN, local_id, 0, service, (uint32_t)strlen(service) + 1);
	assert(adb_recv_one() == 1);
	/* First reply is OKAY(remote_id, local_id) */
	struct adb_hdr h; uint8_t *d = NULL;
	assert(host_adb_pop_msg(&rx_cur, &h, &d));
	assert(h.command == ADB_OKAY && h.arg1 == local_id);
	uint32_t remote_id = h.arg0;

	/* Pre-queue 64 OKAYs so streaming commands (like 40KB cat) flow smoothly in single-threaded sim */
	for (int i = 0; i < 64; i++) {
		host_adb_queue_msg(ADB_OKAY, local_id, remote_id, NULL, 0);
	}
	adb_serve_streams();

	/* Collect all WRTE chunks until CLSE */
	uint8_t *acc = NULL; size_t acc_len = 0, acc_cap = 0;
	int got_clse = 0;
	while (host_adb_pop_msg(&rx_cur, &h, &d)) {
		if (h.command == ADB_WRTE) {
			assert(h.arg0 == remote_id && h.arg1 == local_id);
			if (acc_len + h.data_length + 1 > acc_cap) {
				acc_cap = (acc_cap ? acc_cap * 2 : 4096) + h.data_length + 1;
				acc = realloc(acc, acc_cap);
			}
			memcpy(acc + acc_len, d, h.data_length);
			acc_len += h.data_length;
			acc[acc_len] = 0;
		} else if (h.command == ADB_CLSE) {
			got_clse = 1;
		}
	}
	assert(got_clse == 1);
	/* Discard unused pre-queued OKAYs */
	hw.host_tx_head = hw.host_tx_tail;
	hw.rx1_csr0 &= ~MTU3_RX_RXPKTRDY;
	hw.ep1_rx_pos = hw.ep1_rx_len = 0;
	*out_buf = acc;
	*out_len = acc_len;
}

int
main(int argc, char **argv)
{
	assert(argc >= 2);
	FILE *f = fopen(argv[1], "rb");
	assert(f != NULL);
	fseeko(f, 0, SEEK_END);
	uint64_t dsz = (uint64_t)ftello(f);
	fseeko(f, 0, SEEK_SET);
	uint8_t *dimg = malloc((size_t)dsz);
	assert(dimg != NULL && fread(dimg, 1, (size_t)dsz, f) == (size_t)dsz);
	fclose(f);

	struct mem_disk md = { dimg, dsz, 4096u };
	assert(degas_gpt_scan_device(mem_disk_read, &md, 4096u, dsz / 4096u - 1ULL) == 97u);

	/* Collect FirmwarePack from dual-boot super (slot _b -> vendor_a + odm_a) */
	uint8_t *fw_room = calloc(1, 16ULL << 20);
	uint64_t fw_sz = degas_fwpack_collect(fw_room, 16ULL << 20, "", NULL, 0);
	assert(fw_sz >= 4096ULL && degas_fw.packed_files == 4u);

	/* Prepare fake FDT blob with big-endian magic 0xd00dfeed & total_size=64 */
	memset(fake_fdt, 0, sizeof(fake_fdt));
	fake_fdt[0] = 0xd0; fake_fdt[1] = 0x0d; fake_fdt[2] = 0xfe; fake_fdt[3] = 0xed;
	fake_fdt[7] = 64;

	/* Initialize simulated MT6897 MTU3 hardware in realistic LK handoff state */
	memset(&hw, 0, sizeof(hw));
	hw.topck_sta = TOPCK_USB_TOP_BIT;             /* gated! */
	hw.periao_sta = PERIAO_SSUSB_FRMCNT_BIT;      /* gated! */
	hw.ippc_pw_ctrl0 = IPPC_SW_RST;
	hw.ippc_pw_ctrl2 = IPPC_DEV_PDN;
	hw.ippc_u2_ctrl = IPPC_U2_PORT_PDN | IPPC_U2_PORT_HOST_SEL | IPPC_U2_PORT_OTG_SEL;
	hw.ippc_dev_cap = 0x00000101u;                /* u3_capable=1 -> separate_fifo=1 */
	hw.ippc_hw_id = 0x00006897u;
	hw.ippc_hw_sub_id = 0x10040000u;              /* trunk_vers=0x1004 -> gen2cp=1 */
	hw.txq_csr[0] = MTU3_QMU_ACTIVE;              /* leftover LK QMU active */
	hw.rxq_csr[0] = MTU3_QMU_ACTIVE;
	hw.pm = MTU3_PM_SOFT_CONN;                    /* LK left soft-connect on */

	/* 1. Start USB gadget -> verify clocks ungated, QMU stopped, U3 disabled, HS enabled, soft-conn toggled */
	assert(degas_usb_start(&degas_adb_usb_desc) == EFI_SUCCESS);
	assert((hw.topck_sta & TOPCK_USB_TOP_BIT) == 0);
	assert((hw.periao_sta & PERIAO_SSUSB_FRMCNT_BIT) == 0);
	assert((hw.txq_csr[0] & MTU3_QMU_ACTIVE) == 0 && (hw.rxq_csr[0] & MTU3_QMU_ACTIVE) == 0);
	assert(hw.dev_rst_pulsed == 1);
	assert(hw.soft_conn_ever_off == 1);
	assert((hw.ippc_u3_ctrl & (IPPC_U3_PORT_DIS | IPPC_U3_PORT_PDN)) == (IPPC_U3_PORT_DIS | IPPC_U3_PORT_PDN));
	assert((hw.usb3_cfg & MTU3_USB3_EN) == 0);
	assert((hw.pm & (MTU3_PM_HS_ENABLE | MTU3_PM_SOFT_CONN)) == (MTU3_PM_HS_ENABLE | MTU3_PM_SOFT_CONN));
	assert((hw.misc_ctrl & (MTU3_VBUS_FRC_EN | MTU3_VBUS_ON)) == (MTU3_VBUS_FRC_EN | MTU3_VBUS_ON));
	assert((hw.ippc_u2_ctrl & IPPC_U2_PORT_OTG_SEL) == 0);
	assert((hw.ippc_u2_ctrl & (IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG)) == (IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG));
	assert(mtu3_high() == 1);
	printf("PASS [1/5] MT6897 MTU3 clocks, IPPC, QMU stop, HS PIO bringup\n");

	/* 2. Full USB2 HS Enumeration */
	hw.common_isr = MTU3_INTR_RESET;
	uint32_t ev_st = 0, ev_xst = 0; uint8_t ev_ep = 0; uint64_t ev_b = 0;
	(void)degas_usb_poll_event(&ev_st, &ev_ep, &ev_xst, &ev_b);

	assert(host_ctrl_xfer(0x80, 6, 0x0100, 0, 18) == 1 && hw.host_ep0_in_len == 18);
	assert(hw.host_ep0_in[8] == 0xd1 && hw.host_ep0_in[9] == 0x18); /* VID 18d1 */
	assert(host_ctrl_xfer(0x00, 5, 11, 0, 0) == 1);                /* SET_ADDRESS(11) */
	assert(((hw.dev_conf & MTU3_DEV_ADDR_MSK) >> 24) == 11u);
	assert(host_ctrl_xfer(0x80, 6, 0x0200, 0, 32) == 1 && hw.host_ep0_in_len == 32);
	assert(hw.host_ep0_in[14] == 0xff && hw.host_ep0_in[15] == 0x42 && hw.host_ep0_in[16] == 0x01); /* ADB class */
	assert(hw.host_ep0_in[22] == 0x00 && hw.host_ep0_in[23] == 0x02); /* HS 512 B EP1 IN */
	assert(host_ctrl_xfer(0x80, 6, 0x03ee, 0, 18) == 1 && memcmp(hw.host_ep0_in + 2, "M\0S\0F\0T\0", 8) == 0);
	assert(host_ctrl_xfer(0xc0, MSFT_VENDOR_CODE, 0, 4, 40) == 1 && memcmp(hw.host_ep0_in + 18, "WINUSB", 6) == 0);
	assert(host_ctrl_xfer(0xc0, MSFT_VENDOR_CODE, 0, 5, 142) == 1 && hw.host_ep0_in_len == 142); /* Multi-packet EP0 IN (>64B)! */
	assert(host_ctrl_xfer(0x00, 9, 1, 0, 0) == 1);                 /* SET_CONFIGURATION(1) */
	assert((hw.tx1_csr0 & MTU3_TX_MAXPKTSZ_MSK) == 512u && (hw.tx1_csr0 & MTU3_TX_DMAREQEN) == 0);
	assert((hw.rx1_csr0 & MTU3_RX_MAXPKTSZ_MSK) == 512u && (hw.rx1_csr0 & MTU3_RX_DMAREQEN) == 0);
	assert(hw.tx1_csr1 == 0u && hw.rx1_csr1 == 0u); /* TYPE_BULK == 0 */
	assert(((hw.tx1_csr2 >> 16) & 0xfu) == 9u && ((hw.rx1_csr2 >> 16) & 0xfu) == 9u);
	/* Test EP1 HALT / GET_STATUS / CLEAR_HALT */
	assert(host_ctrl_xfer(0x02, 3, 0, 0x81, 0) == 1);
	assert(host_ctrl_xfer(0x82, 0, 0, 0x81, 2) == 1 && hw.host_ep0_in[0] == 1);
	assert(host_ctrl_xfer(0x02, 1, 0, 0x81, 0) == 1);
	assert(host_ctrl_xfer(0x82, 0, 0, 0x81, 2) == 1 && hw.host_ep0_in[0] == 0);
	/* Unsupported request -> STALL */
	assert(host_ctrl_xfer(0x80, 6, 0x9900, 0, 16) == 0);
	/* Verify CONNECTED state event fired on SET_CONFIGURATION(1) */
	assert(sim_saw_connected == 1 && usb_configured == 1 && usb_told == 2);
	printf("PASS [2/5] USB2 HS enumeration, multi-packet EP0 IN (142B), MSFT100 WinUSB, EP1 PIO & STALL\n");

	/* 3. ADB CNXN handshake + all UEFI commands */
	uint8_t *push_ram = calloc(1, 2ULL << 20);
	uint8_t *fs_work = calloc(1, 2ULL << 20);
	struct degas_adb_env env;
	memset(&env, 0, sizeof(env));
	env.get_log = cb_get_log;
	env.get_fdt = cb_get_fdt;
	env.print_memmap = cb_print_memmap;
	env.reboot = cb_reboot;
	env.push_buf = push_ram;
	env.push_cap = 2ULL << 20;
	env.fs_work = fs_work;
	env.fs_work_size = 2ULL << 20;
	env.slot = degas_detect_slot("");
	env.fb_w = 1220; env.fb_h = 2712;
	env.ram_win_base = 0x1c0000000ULL; env.ram_win_size = 0x16d400000ULL;

	adb_env = &env;
	adb_connected = 1;
	adb_online = 0;

	size_t rx_cur = hw.host_rx_len;
	host_adb_queue_msg(ADB_CNXN, ADB_VERSION, ADB_MAXDATA, "host::", 6);
	assert(adb_recv_one() == 1);
	struct adb_hdr ch; uint8_t *cd = NULL;
	assert(host_adb_pop_msg(&rx_cur, &ch, &cd));
	assert(ch.command == ADB_CNXN && strstr((char *)cd, "ro.product.device=degas") != NULL);

	uint8_t *out = NULL; size_t olen = 0;
	run_adb_one_cmd(10, "shell:help", &out, &olen);
	assert(strstr((char *)out, "MT6897 MTU3 PIO") != NULL); free(out);

	run_adb_one_cmd(11, "shell:info", &out, &olen);
	assert(strstr((char *)out, "High-Speed (512B)") != NULL && strstr((char *)out, "hw_id=0x00006897") != NULL); free(out);

	run_adb_one_cmd(12, "shell:partitions", &out, &olen);
	assert(strstr((char *)out, "count=97") != NULL && strstr((char *)out, "super:vendor_a") != NULL); free(out);

	run_adb_one_cmd(13, "shell:fwpack", &out, &olen);
	assert(strstr((char *)out, "mali_csffw.bin") != NULL && strstr((char *)out, "focaltech_ts_fw_degas.bin") != NULL); free(out);

	run_adb_one_cmd(14, "shell:ls vendor /firmware", &out, &olen);
	assert(strstr((char *)out, "mali_csffw.bin") != NULL && strstr((char *)out, "wifi.cfg") != NULL); free(out);

	run_adb_one_cmd(15, "exec:cat odm /firmware/focaltech_ts_fw_degas.bin", &out, &olen);
	assert(olen == 40010u && memcmp(out, "FT3683", 6) == 0 && memcmp(out + 40006, "END!", 4) == 0); free(out);

	run_adb_one_cmd(16, "exec:read misc 0 1000", &out, &olen);
	assert(olen == 4096u && memcmp(out + 2048 + 4, "BCAB", 4) == 0); free(out);

	run_adb_one_cmd(17, "exec:tree", &out, &olen);
	assert(olen == 64u && out[0] == 0xd0 && out[1] == 0x0d && out[2] == 0xfe && out[3] == 0xed); free(out);

	run_adb_one_cmd(18, "shell:peek 11203ea0 2", &out, &olen);
	assert(strstr((char *)out, "00006897 10040000") != NULL); free(out);

	run_adb_one_cmd(19, "shell:peek dead0000 1", &out, &olen);
	assert(strstr((char *)out, "blocked for safety") != NULL); free(out);

	run_adb_one_cmd(20, "shell:log", &out, &olen);
	assert(olen == sizeof(fake_log) - 1 && memcmp(out, fake_log, olen) == 0); free(out);

	run_adb_one_cmd(21, "shell:memory", &out, &olen);
	assert(strstr((char *)out, "0x140000000..0x32d400000") != NULL); free(out);
	printf("PASS [3/5] ADB CNXN + 12 UEFI commands (partitions, super EROFS/ext4 ls/cat, read, fwpack, tree, peek)\n");

	/* 4. ADB sync: push of a 100 KiB XNUP payload in two chunks */
	rx_cur = hw.host_rx_len;
	host_adb_queue_msg(ADB_OPEN, 30, 0, "sync:", 5);
	assert(adb_recv_one() == 1);
	assert(host_adb_pop_msg(&rx_cur, &ch, &cd) && ch.command == ADB_OKAY);
	uint32_t sync_rid = ch.arg0;

	/* Build sync stream: STAT "/ram/" + SEND "/ram/payload.bin,33188" + DATA(64K) + DATA(36K) + DONE + QUIT */
	uint8_t *xnup = malloc(100000);
	memset(xnup, 0x5a, 100000);
	memcpy(xnup, "XNUP", 4);
	uint32_t xnup_body = 100000 - 16;
	memcpy(xnup + 4, &xnup_body, 4);

	uint8_t sbuf[128];
	uint32_t sh[2];
	sh[0] = SYNC_STAT; sh[1] = 5; memcpy(sbuf, sh, 8); memcpy(sbuf + 8, "/ram/", 5);
	host_adb_queue_msg(ADB_WRTE, 30, sync_rid, sbuf, 13);
	assert(adb_recv_one() == 1);
	adb_serve_streams();
	host_adb_queue_msg(ADB_OKAY, 30, sync_rid, NULL, 0);
	assert(adb_recv_one() == 1);

	const char *spath = "/ram/payload.bin,33188";
	sh[0] = SYNC_SEND; sh[1] = (uint32_t)strlen(spath);
	memcpy(sbuf, sh, 8); memcpy(sbuf + 8, spath, sh[1]);
	host_adb_queue_msg(ADB_WRTE, 30, sync_rid, sbuf, 8 + sh[1]);
	assert(adb_recv_one() == 1);

	uint8_t *chunk1 = malloc(8 + 65536);
	sh[0] = SYNC_DATA; sh[1] = 65536; memcpy(chunk1, sh, 8); memcpy(chunk1 + 8, xnup, 65536);
	host_adb_queue_msg(ADB_WRTE, 30, sync_rid, chunk1, 8 + 65536);
	assert(adb_recv_one() == 1);
	free(chunk1);

	uint8_t *chunk2 = malloc(8 + 34464 + 16);
	sh[0] = SYNC_DATA; sh[1] = 34464; memcpy(chunk2, sh, 8); memcpy(chunk2 + 8, xnup + 65536, 34464);
	sh[0] = SYNC_DONE; sh[1] = 1700000000u; memcpy(chunk2 + 8 + 34464, sh, 8);
	sh[0] = SYNC_QUIT; sh[1] = 0; memcpy(chunk2 + 8 + 34464 + 8, sh, 8);
	host_adb_queue_msg(ADB_WRTE, 30, sync_rid, chunk2, 8 + 34464 + 16);
	assert(adb_recv_one() == 1);
	free(chunk2);

	host_adb_queue_msg(ADB_OKAY, 30, sync_rid, NULL, 0);
	adb_serve_streams();
	assert(env.pushed_size == 100000ULL && memcmp(push_ram, xnup, 100000) == 0);
	free(xnup);

	hw.host_tx_head = hw.host_tx_tail;
	hw.rx1_csr0 &= ~MTU3_RX_RXPKTRDY;
	hw.ep1_rx_pos = hw.ep1_rx_len = 0;
	run_adb_one_cmd(31, "shell:images", &out, &olen);
	assert(strstr((char *)out, "100000 bytes") != NULL); free(out);
	printf("PASS [4/5] ADB sync: push 100KB XNUP into RAM verified byte-for-byte\n");

	/* 4b. ramoops command (wrapped PRZ ring + linear + bad magic) */
	{
		uint8_t rbuf[128];
		memset(rbuf, 0, sizeof(rbuf));
		uint32_t cap = (uint32_t)(sizeof(rbuf) - 12);
		/* Wrapped ring: tail [start..cap) + head [0..start) */
		uint32_t hdr[3] = { 0x43474244u, 20u, cap };
		memcpy(rbuf, hdr, 12);
		for (uint32_t i = 0; i < cap; i++) rbuf[12 + i] = (uint8_t)((i < 20u) ? ("B"[0]) : ("A"[0]));
		memcpy(rbuf + 12 + 20, "OLD_PART_", 9);
		memcpy(rbuf + 12 + 0, "NEW_PART_", 9);
		env.ramoops_base = 0x480af000ULL;
		env.ramoops_size = sizeof(rbuf);
		env.ramoops_ptr = rbuf;
		run_adb_one_cmd(35, "exec:ramoops", &out, &olen);
		assert(olen == cap);
		assert(memcmp(out, "OLD_PART_", 9) == 0);
		assert(memcmp(out + (cap - 20u), "NEW_PART_", 9) == 0);
		free(out);
		/* Bad magic */
		hdr[0] = 0xdeadbeefu; memcpy(rbuf, hdr, 12);
		run_adb_one_cmd(36, "shell:ramoops", &out, &olen);
		assert(strstr((char *)out, "no PRZ magic") != NULL);
		free(out);
		env.ramoops_ptr = NULL;
		printf("PASS [4b/5] ADB exec:ramoops wrapped PRZ ring & bad-magic guard verified\n");
	}

	/* 4c. Run 10C persistent HKLG ring: ramoops prefers HKLG, supports ring/pstore/info, falls back to DBGC */
	{
		uint8_t rbuf[128], pbuf[256];
		memset(rbuf, 0, sizeof(rbuf));
		memset(pbuf, 0, sizeof(pbuf));
		uint32_t dhdr[3] = { 0x43474244u, 11u, 11u };
		memcpy(rbuf, dhdr, 12);
		memcpy(rbuf + 12, "PSTORE_DBGC", 11);

		uint32_t hcap = (uint32_t)(sizeof(pbuf) - 32);
		uint32_t hhdr[8] = {
			0x474c4b48u, /* HKLG */
			1u,          /* version */
			7u,          /* boot_seq */
			hcap,        /* cap */
			16u,         /* start (wrapped) */
			hcap,        /* size == cap */
			(uint32_t)(hcap + 16u), /* total_lo */
			0u           /* total_hi */
		};
		memcpy(pbuf, hhdr, 32);
		memset(pbuf + 32, 'X', hcap);
		memcpy(pbuf + 32 + 16u, "HKLG_OLD_", 9);
		memcpy(pbuf + 32 + 0u,  "HKLG_NEW_", 9);

		env.ramoops_base = 0x480af000ULL;
		env.ramoops_size = sizeof(rbuf);
		env.ramoops_ptr  = rbuf;
		env.persist_base = 0x137000000ULL;
		env.persist_size = sizeof(pbuf);
		env.persist_ptr  = pbuf;

		run_adb_one_cmd(37, "exec:ramoops", &out, &olen);
		assert(olen == hcap);
		assert(memcmp(out, "HKLG_OLD_", 9) == 0);
		assert(memcmp(out + (hcap - 16u), "HKLG_NEW_", 9) == 0);
		free(out);

		run_adb_one_cmd(38, "exec:ramoops ring", &out, &olen);
		assert(olen == hcap && memcmp(out, "HKLG_OLD_", 9) == 0);
		free(out);

		run_adb_one_cmd(39, "exec:ramoops pstore", &out, &olen);
		assert(olen == 11 && memcmp(out, "PSTORE_DBGC", 11) == 0);
		free(out);

		run_adb_one_cmd(40, "shell:ramoops info", &out, &olen);
		assert(strstr((char *)out, "HKLG") != NULL);
		assert(strstr((char *)out, "seq=7") != NULL || strstr((char *)out, "boot_seq=7") != NULL);
		assert(strstr((char *)out, "DBGC") != NULL || strstr((char *)out, "pstore") != NULL);
		free(out);

		hhdr[0] = 0x0u;
		memcpy(pbuf, hhdr, 32);
		run_adb_one_cmd(41, "exec:ramoops", &out, &olen);
		assert(olen == 11 && memcmp(out, "PSTORE_DBGC", 11) == 0);
		free(out);

		env.ramoops_ptr = NULL;
		env.persist_ptr = NULL;
		printf("PASS [4c/5] Run 10C HKLG persist-log (wrapped ring, ring/pstore/info, DBGC fallback) verified\n");
	}

	/* 5. start command & clean USB shutdown */
	run_adb_one_cmd(32, "shell:start -v debug=0x144", &out, &olen);
	assert(strstr((char *)out, "booting HakiOS XNU") != NULL); free(out);
	assert(env.start_requested == 1);
	assert(strcmp(env.extra_boot_args, "-v debug=0x144") == 0);

	degas_usb_stop();
	assert((hw.misc_ctrl & (MTU3_VBUS_FRC_EN | MTU3_VBUS_ON)) == 0);
	assert((hw.ippc_u2_ctrl & (IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG)) == 0);
	assert((hw.pm & (MTU3_PM_SOFT_CONN | MTU3_PM_SUSPENDM_EN)) == 0);
	assert(hw.common_ie == 0);
	printf("PASS [5/5] ADB start + clean MTU3 shutdown (SOFT_CONN=0, IRQs masked)\n");
	printf("ALL 5/5 MT6897 MTU3 PIO + UEFI ADB + DUAL-BOOT SUPER/FWPK SUITES PASSED!\n");

	free(hw.host_rx_stream);
	free(hw.host_tx_pkts);
	free(push_ram);
	free(fs_work);
	free(fw_room);
	free(dimg);
	return 0;
}
