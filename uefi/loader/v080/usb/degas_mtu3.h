#ifndef DEGAS_MTU3_H
#define DEGAS_MTU3_H

/*
 * Bare-metal PIO-only USB2 HS/FS gadget driver for MediaTek MT6897 SSUSB / MTU3
 * (usb0@11201000: MAC 0x11201000, IPPC 0x11203e00).
 *
 * ZERO QMU DMA, ZERO IOMMU, ZERO IRQs (100% polled PIO via U3D_FIFO0 & U3D_FIFO1).
 * Register offsets and state machines verified against Linux mainline:
 *   - drivers/usb/mtu3/mtu3_hw_regs.h
 *   - drivers/usb/mtu3/mtu3_core.c
 *   - drivers/usb/mtu3/mtu3_gadget_ep0.c
 *   - drivers/input/touchscreen/degas-ft3683.c (MT6897 TOPCKGEN & PERICFG_AO USB gates)
 */

#ifndef EFI_SUCCESS
#define EFI_SUCCESS            0ULL
#define EFI_INVALID_PARAMETER  (EFI_ERROR_BIT | 2ULL)
#define EFI_NOT_READY          (EFI_ERROR_BIT | 6ULL)
#define EFI_DEVICE_ERROR       (EFI_ERROR_BIT | 7ULL)
#endif

#define MT6897_TOPCKGEN_BASE         0x10000000ULL
#define MT6897_PERICFG_AO_BASE       0x11036000ULL
#define MT6897_MTU3_MAC_BASE         0x11201000ULL
#define MT6897_MTU3_IPPC_BASE        0x11203e00ULL

/* MT6897 USB clock gates (verified in linux-degas-01 degas-ft3683.c:356-370) */
#define TOPCK_USB_TOP_STA            0x0080u
#define TOPCK_USB_TOP_SET            0x0084u
#define TOPCK_USB_TOP_CLR            0x0088u
#define TOPCK_USB_TOP_BIT            (1u << 23)

#define PERIAO_SSUSB_FRMCNT_STA      0x0014u
#define PERIAO_SSUSB_FRMCNT_SET      0x002cu
#define PERIAO_SSUSB_FRMCNT_CLR      0x0030u
#define PERIAO_SSUSB_FRMCNT_BIT      (1u << 4)

/* MTU3 MAC registers (relative to MT6897_MTU3_MAC_BASE = 0x11201000) */
#define MTU3_LV1ISR                  0x0000u
#define MTU3_LV1IER                  0x0004u
#define MTU3_LV1IESR                 0x0008u
#define MTU3_LV1IECR                 0x000cu
#define MTU3_EPISR                   0x0080u
#define MTU3_EPIER                   0x0084u
#define MTU3_EPIESR                  0x0088u
#define MTU3_EPIECR                  0x008cu

#define MTU3_EP0CSR                  0x0100u
#define MTU3_RXCOUNT0                0x0108u
#define MTU3_TX1CSR0                 0x0110u
#define MTU3_TX1CSR1                 0x0114u
#define MTU3_TX1CSR2                 0x0118u
#define MTU3_RX1CSR0                 0x0210u
#define MTU3_RX1CSR1                 0x0214u
#define MTU3_RX1CSR2                 0x0218u
#define MTU3_RX1CSR3                 0x021cu
#define MTU3_FIFO0                   0x0300u
#define MTU3_FIFO1                   0x0310u

#define MTU3_TXQCSR1                 0x0510u
#define MTU3_RXQCSR1                 0x0610u
#define MTU3_QIECR0                  0x070cu
#define MTU3_QIECR1                  0x071cu
#define MTU3_CAP_EP0FFSZ             0x0c04u
#define MTU3_CAP_EPNTXFFSZ           0x0c08u
#define MTU3_CAP_EPNRXFFSZ           0x0c0cu
#define MTU3_CAP_EPINFO              0x0c10u
#define MTU3_MISC_CTRL               0x0c84u

#define MTU3_DEVICE_CONF             0x0800u
#define MTU3_EP_RST                  0x0804u
#define MTU3_DEV_LINK_INTR_ENABLE    0x0850u
#define MTU3_DEV_LINK_INTR           0x0854u

#define MTU3_USB3_CONFIG             0x141cu
#define MTU3_LTSSM_INTR_ENABLE       0x153cu
#define MTU3_LTSSM_INTR              0x1540u

#define MTU3_POWER_MANAGEMENT        0x2404u
#define MTU3_DEVICE_CONTROL          0x240cu
#define MTU3_USB2_TEST_MODE          0x2414u
#define MTU3_COMMON_USB_INTR_ENABLE  0x2418u
#define MTU3_COMMON_USB_INTR         0x241cu
#define MTU3_LINK_RESET_INFO         0x2424u

/* MTU3 IPPC registers (relative to MT6897_MTU3_IPPC_BASE = 0x11203e00) */
#define IPPC_PW_CTRL0                0x0000u
#define IPPC_PW_CTRL1                0x0004u
#define IPPC_PW_CTRL2                0x0008u
#define IPPC_PW_STS1                 0x0010u
#define IPPC_PW_STS2                 0x0014u
#define IPPC_OTG_STS                 0x0018u
#define IPPC_DEV_CAP                 0x0028u
#define IPPC_U3_CTRL_0P              0x0030u
#define IPPC_U2_CTRL_0P              0x0050u
#define IPPC_DEV_RST_CTRL            0x0098u
#define IPPC_HW_ID                   0x00a0u
#define IPPC_HW_SUB_ID               0x00a4u

/* Bit definitions (exact Linux mainline mtu3_hw_regs.h) */
#define MTU3_EP0ISR                  (1u << 0)
#define MTU3_SETUPENDISR             (1u << 16)

#define MTU3_EP0_SENDSTALL           (1u << 25)
#define MTU3_EP0_FIFOFULL            (1u << 23)
#define MTU3_EP0_SENTSTALL           (1u << 22)
#define MTU3_EP0_DPHTX               (1u << 20)
#define MTU3_EP0_DATAEND             (1u << 19)
#define MTU3_EP0_TXPKTRDY            (1u << 18)
#define MTU3_EP0_SETUPPKTRDY         (1u << 17)
#define MTU3_EP0_RXPKTRDY            (1u << 16)
#define MTU3_EP0_MAXPKTSZ_MSK        0x3ffu
#define MTU3_EP0_W1C_BITS            (~(MTU3_EP0_RXPKTRDY | MTU3_EP0_SETUPPKTRDY | MTU3_EP0_SENTSTALL))

#define MTU3_TX_DMAREQEN             (1u << 29)
#define MTU3_TX_FIFOFULL             (1u << 25)
#define MTU3_TX_FIFOEMPTY            (1u << 24)
#define MTU3_TX_SENTSTALL            (1u << 22)
#define MTU3_TX_SENDSTALL            (1u << 21)
#define MTU3_TX_FLUSHFIFO            (1u << 20)
#define MTU3_TX_TXPKTRDY             (1u << 16)
#define MTU3_TX_MAXPKTSZ_MSK         0x7ffu
#define MTU3_TX_W1C_BITS             (~MTU3_TX_SENTSTALL)

#define MTU3_RX_DMAREQEN             (1u << 29)
#define MTU3_RX_SENTSTALL            (1u << 22)
#define MTU3_RX_SENDSTALL            (1u << 21)
#define MTU3_RX_RXPKTRDY             (1u << 16)
#define MTU3_RX_MAXPKTSZ_MSK         0x7ffu
#define MTU3_RX_W1C_BITS             (~(MTU3_RX_SENTSTALL | MTU3_RX_RXPKTRDY))

#define MTU3_TYPE_BULK               0u /* Linux mtu3_hw_regs.h: BULK=0, INT=1, ISO=2 */
#define MTU3_EP_TYPE(t)              (((t) & 3u) << 4)
#define MTU3_FIFOSEGSIZE(s)          (((s) & 0xfu) << 16)
#define MTU3_FIFOADDR(a)             ((a) & 0x1fffu)

#define MTU3_QMU_ACTIVE              (1u << 15)
#define MTU3_QMU_STOP                (1u << 2)

#define MTU3_VBUS_FRC_EN             (1u << 0)
#define MTU3_VBUS_ON                 (1u << 1)

#define MTU3_DEV_ADDR_MSK            (0x7fu << 24)
#define MTU3_DEV_ADDR(a)             (((uint32_t)(a) & 0x7fu) << 24)
#define MTU3_DEV_SPEED_MSK           0x7u
#define MTU3_SPEED_FULL              1u
#define MTU3_SPEED_HIGH              3u

#define MTU3_EP0_RST                 (1u << 0)
#define MTU3_EP1_OUT_RST             (1u << 1)
#define MTU3_EP1_IN_RST              (1u << 17)

#define MTU3_USB3_EN                 (1u << 0)

#define MTU3_PM_LPM_HRWE             (1u << 10)
#define MTU3_PM_SOFT_CONN            (1u << 6)
#define MTU3_PM_HS_ENABLE            (1u << 5)
#define MTU3_PM_SUSPENDM_EN          (1u << 0)

#define MTU3_INTR_DISCONN            (1u << 5)
#define MTU3_INTR_RESET              (1u << 2)
#define MTU3_INTR_SUSPEND            (1u << 0)

#define MTU3_WTCHRP_MSK              (0xfu << 16)

#define IPPC_SW_RST                  (1u << 0)
#define IPPC_DEV_PDN                 (1u << 0)
#define IPPC_STS1_SYSPLL             (1u << 0)
#define IPPC_STS1_REF_RST_B          (1u << 8)
#define IPPC_STS1_SYS125_RST_B       (1u << 10)
#define IPPC_STS2_U2_MAC_RST_B       (1u << 0)
#define IPPC_U3_PORT_DIS             (1u << 0)
#define IPPC_U3_PORT_PDN             (1u << 1)
#define IPPC_U2_PORT_DIS             (1u << 0)
#define IPPC_U2_PORT_PDN             (1u << 1)
#define IPPC_U2_PORT_HOST            (1u << 2)
#define IPPC_U2_PORT_OTG_SEL         (1u << 7)
#define IPPC_U2_PORT_VBUSVALID       (1u << 9)
#define IPPC_U2_PORT_FORCE_IDDIG     (1u << 11)
#define IPPC_U2_PORT_RG_IDDIG        (1u << 12)
#define IPPC_U2_PORT_HOST_SEL        (IPPC_U2_PORT_VBUSVALID | IPPC_U2_PORT_HOST)
#define MTU3_DEV_SPEED_CHG_INTR      (1u << 0)
#define IPPC_DEV_SW_RST              (1u << 0)

#define MTU3_EP0_MAXP                64u
#define MTU3_BULK_HS_MAXP            512u
#define MTU3_BULK_FS_MAXP            64u

/* MMIO & stall hooks (real hardware vs MTU3_HOST_TEST mock) */
#ifdef MTU3_HOST_TEST
extern uint32_t mtu3_test_rd32(uint64_t pa);
extern void mtu3_test_wr32(uint64_t pa, uint32_t val);
extern void mtu3_test_wr16(uint64_t pa, uint16_t val);
extern void mtu3_test_wr8(uint64_t pa, uint8_t val);
extern void mtu3_test_stall_us(uint32_t us);
static inline uint32_t mtu3_pa_rd32(uint64_t pa) { return mtu3_test_rd32(pa); }
static inline void mtu3_pa_wr32(uint64_t pa, uint32_t v) { mtu3_test_wr32(pa, v); }
static inline void mtu3_pa_wr16(uint64_t pa, uint16_t v) { mtu3_test_wr16(pa, v); }
static inline void mtu3_pa_wr8(uint64_t pa, uint8_t v) { mtu3_test_wr8(pa, v); }
static inline void mtu3_stall_us(uint32_t us) { mtu3_test_stall_us(us); }
static inline void mtu3_wdt_kick(void) {}
#else
static inline uint32_t mtu3_pa_rd32(uint64_t pa) {
	uint32_t v = *(volatile uint32_t *)(uintptr_t)pa;
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}
static inline void mtu3_pa_wr32(uint64_t pa, uint32_t v) {
	*(volatile uint32_t *)(uintptr_t)pa = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline void mtu3_pa_wr16(uint64_t pa, uint16_t v) {
	*(volatile uint16_t *)(uintptr_t)pa = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline void mtu3_pa_wr8(uint64_t pa, uint8_t v) {
	*(volatile uint8_t *)(uintptr_t)pa = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline void mtu3_stall_us(uint32_t us) {
	if (BS != NULL && BS->stall != NULL) {
		BS->stall((uint64_t)us);
	}
}
static inline void mtu3_wdt_kick(void) {
#if !DEGAS_QEMU_TEST
	*(volatile uint32_t *)(uintptr_t)0x1c00a008ULL = 0x1971u;
#endif
}
#endif

static inline uint32_t mtu3_mac_rd(uint32_t off) { return mtu3_pa_rd32(MT6897_MTU3_MAC_BASE + off); }
static inline void mtu3_mac_wr(uint32_t off, uint32_t v) { mtu3_pa_wr32(MT6897_MTU3_MAC_BASE + off, v); }
static inline uint32_t mtu3_ippc_rd(uint32_t off) { return mtu3_pa_rd32(MT6897_MTU3_IPPC_BASE + off); }
static inline void mtu3_ippc_wr(uint32_t off, uint32_t v) { mtu3_pa_wr32(MT6897_MTU3_IPPC_BASE + off, v); }

enum {
	MTU3_EP0_ST_SETUP = 0,
	MTU3_EP0_ST_TX = 1,
	MTU3_EP0_ST_TX_END = 2
};

struct degas_mtu3_state {
	int started;
	int u3_capable;
	int separate_fifo;
	int gen2cp;
	uint32_t hw_id;
	uint32_t trunk_vers;
	uint32_t pw_sts1;
	uint32_t pw_sts2;
	uint32_t init_u2_ctrl;
	uint32_t init_misc_ctrl;
	uint32_t init_pm;
	uint32_t init_dev_conf;
	uint32_t init_otg_sts;
	uint32_t init_devctl;
	uint32_t bus_resets;
	int ep0_state;
	uint16_t ep0_wlength;
	const uint8_t *ep0_ptr;
	uint32_t ep0_left;
	int ep0_zlp;
};

static struct degas_mtu3_state mtu3_st;

/* Forward declarations into degas_usb.h */
static void usb_bus_reset(void);
static void usb_setup(const uint8_t *setup);

/* Exact Linux mtu3_gadget_ep0.c FIFO read/write semantics */
static void
mtu3_fifo_write(uint32_t fifo_off, const uint8_t *src, uint32_t len)
{
	uint64_t pa = MT6897_MTU3_MAC_BASE + fifo_off;
	uint32_t idx = 0;

	while (idx + 4u <= len) {
		uint32_t w;
		memcpy(&w, src + idx, 4);
		mtu3_pa_wr32(pa, w);
		idx += 4u;
	}
	if (len & 2u) {
		uint16_t h;
		memcpy(&h, src + idx, 2);
		mtu3_pa_wr16(pa, h);
		idx += 2u;
	}
	if (len & 1u) {
		mtu3_pa_wr8(pa, src[idx]);
	}
}

static void
mtu3_fifo_read(uint32_t fifo_off, uint8_t *dst, uint32_t len)
{
	uint64_t pa = MT6897_MTU3_MAC_BASE + fifo_off;
	uint32_t idx = 0;

	while (idx + 4u <= len) {
		uint32_t w = mtu3_pa_rd32(pa);
		memcpy(dst + idx, &w, 4);
		idx += 4u;
	}
	if (len & 3u) {
		uint32_t w = mtu3_pa_rd32(pa);
		memcpy(dst + idx, &w, len & 3u);
	}
}

static void
mtu3_fifo_discard(uint32_t fifo_off, uint32_t len)
{
	uint64_t pa = MT6897_MTU3_MAC_BASE + fifo_off;
	while (len > 0) {
		(void)mtu3_pa_rd32(pa);
		len = len > 4u ? len - 4u : 0u;
	}
}

static void
mtu3_ep_reset_bits(uint32_t bits)
{
	uint32_t v = mtu3_mac_rd(MTU3_EP_RST);
	mtu3_mac_wr(MTU3_EP_RST, v | bits);
	mtu3_mac_wr(MTU3_EP_RST, v & ~bits);
}

static int
mtu3_high(void)
{
	return (mtu3_mac_rd(MTU3_DEVICE_CONF) & MTU3_DEV_SPEED_MSK) == MTU3_SPEED_HIGH;
}

static void
mtu3_address(uint8_t addr)
{
	uint32_t conf = mtu3_mac_rd(MTU3_DEVICE_CONF);
	conf = (conf & ~MTU3_DEV_ADDR_MSK) | MTU3_DEV_ADDR(addr);
	mtu3_mac_wr(MTU3_DEVICE_CONF, conf);
}

static void
mtu3_ep0_tx_next(void)
{
	uint32_t n = mtu3_st.ep0_left < MTU3_EP0_MAXP ? mtu3_st.ep0_left : MTU3_EP0_MAXP;
	if (n > 0) {
		mtu3_fifo_write(MTU3_FIFO0, mtu3_st.ep0_ptr, n);
		mtu3_st.ep0_ptr += n;
		mtu3_st.ep0_left -= n;
	}
	if (n < MTU3_EP0_MAXP || (mtu3_st.ep0_left == 0 && !mtu3_st.ep0_zlp)) {
		mtu3_st.ep0_state = MTU3_EP0_ST_TX_END;
	} else {
		mtu3_st.ep0_state = MTU3_EP0_ST_TX;
	}
	uint32_t csr = mtu3_mac_rd(MTU3_EP0CSR) & MTU3_EP0_W1C_BITS;
	mtu3_mac_wr(MTU3_EP0CSR, csr | MTU3_EP0_TXPKTRDY);
}

static void
mtu3_answer(const uint8_t *data, uint32_t size, uint32_t asked)
{
	uint32_t send_len = size < asked ? size : asked;
	mtu3_st.ep0_ptr = data;
	mtu3_st.ep0_left = send_len;
	mtu3_st.ep0_zlp = (send_len < asked && (send_len % MTU3_EP0_MAXP) == 0);
	mtu3_ep0_tx_next();
}

static void
mtu3_accept(void)
{
	uint32_t csr = mtu3_mac_rd(MTU3_EP0CSR) & MTU3_EP0_W1C_BITS;
	mtu3_mac_wr(MTU3_EP0CSR, csr | MTU3_EP0_SETUPPKTRDY | MTU3_EP0_DATAEND);
	mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
}

static void
mtu3_refuse(void)
{
	uint32_t csr = mtu3_mac_rd(MTU3_EP0CSR) & MTU3_EP0_W1C_BITS;
	uint32_t pktrdy = (mtu3_st.ep0_wlength == 0) ? MTU3_EP0_SETUPPKTRDY : 0u;
	mtu3_mac_wr(MTU3_EP0CSR, csr | MTU3_EP0_SENDSTALL | pktrdy);
	mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
}

static void
mtu3_bulk_on(void)
{
	usb_packet = mtu3_high() ? MTU3_BULK_HS_MAXP : MTU3_BULK_FS_MAXP;
	uint32_t seg = 9u; /* Linux mtu3_core.c: MTU3_EP_FIFO_UNIT=512 -> ilog2(512)=9 */
	uint32_t tx_addr = mtu3_st.separate_fifo ? 0u : MTU3_EP0_MAXP;
	uint32_t rx_addr = mtu3_st.separate_fifo ? 0u : (MTU3_EP0_MAXP + MTU3_BULK_HS_MAXP);

	/* Pure PIO: TX_DMAREQEN=0, RX_DMAREQEN=0 */
	mtu3_mac_wr(MTU3_TX1CSR0, usb_packet & MTU3_TX_MAXPKTSZ_MSK);
	mtu3_mac_wr(MTU3_TX1CSR1, MTU3_EP_TYPE(MTU3_TYPE_BULK));
	mtu3_mac_wr(MTU3_TX1CSR2, MTU3_FIFOADDR(tx_addr >> 4) | MTU3_FIFOSEGSIZE(seg));

	mtu3_mac_wr(MTU3_RX1CSR0, usb_packet & MTU3_RX_MAXPKTSZ_MSK);
	mtu3_mac_wr(MTU3_RX1CSR1, MTU3_EP_TYPE(MTU3_TYPE_BULK));
	mtu3_mac_wr(MTU3_RX1CSR2, MTU3_FIFOADDR(rx_addr >> 4) | MTU3_FIFOSEGSIZE(seg));

	mtu3_ep_reset_bits(MTU3_EP1_IN_RST | MTU3_EP1_OUT_RST);
}

static void
mtu3_hold(uint8_t endpoint, int held)
{
	if (endpoint & 0x80u) {
		uint32_t csr = mtu3_mac_rd(MTU3_TX1CSR0) & MTU3_TX_W1C_BITS;
		if (held) {
			csr |= MTU3_TX_SENDSTALL;
		} else {
			csr = (csr & ~MTU3_TX_SENDSTALL) | MTU3_TX_SENTSTALL;
		}
		mtu3_mac_wr(MTU3_TX1CSR0, csr);
		if (!held) {
			mtu3_ep_reset_bits(MTU3_EP1_IN_RST);
		}
	} else {
		uint32_t csr = mtu3_mac_rd(MTU3_RX1CSR0) & MTU3_RX_W1C_BITS;
		if (held) {
			csr |= MTU3_RX_SENDSTALL;
		} else {
			csr = (csr & ~MTU3_RX_SENDSTALL) | MTU3_RX_SENTSTALL;
		}
		mtu3_mac_wr(MTU3_RX1CSR0, csr);
		if (!held) {
			mtu3_ep_reset_bits(MTU3_EP1_OUT_RST);
		}
	}
}

static int
mtu3_held(uint8_t endpoint)
{
	if (endpoint & 0x80u) {
		return (mtu3_mac_rd(MTU3_TX1CSR0) & MTU3_TX_SENDSTALL) != 0;
	}
	return (mtu3_mac_rd(MTU3_RX1CSR0) & MTU3_RX_SENDSTALL) != 0;
}

static void
mtu3_ep0_poll(void)
{
	uint32_t episr = mtu3_mac_rd(MTU3_EPISR);
	if (episr & (MTU3_EP0ISR | MTU3_SETUPENDISR)) {
		mtu3_mac_wr(MTU3_EPISR, episr & (MTU3_EP0ISR | MTU3_SETUPENDISR));
		if (episr & MTU3_SETUPENDISR) {
			mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
		}
	}

	uint32_t csr = mtu3_mac_rd(MTU3_EP0CSR);
	if (csr & MTU3_EP0_SENTSTALL) {
		mtu3_mac_wr(MTU3_EP0CSR, ((csr & MTU3_EP0_W1C_BITS) & ~MTU3_EP0_SENDSTALL) | MTU3_EP0_SENTSTALL);
		mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
		csr = mtu3_mac_rd(MTU3_EP0CSR);
	}

	if (mtu3_st.ep0_state == MTU3_EP0_ST_TX) {
		if (!(csr & MTU3_EP0_TXPKTRDY) && !(csr & MTU3_EP0_FIFOFULL)) {
			mtu3_ep0_tx_next();
		}
		return;
	}
	if (mtu3_st.ep0_state == MTU3_EP0_ST_TX_END) {
		if (!(csr & MTU3_EP0_TXPKTRDY)) {
			mtu3_mac_wr(MTU3_EP0CSR, (csr & MTU3_EP0_W1C_BITS) | MTU3_EP0_DATAEND);
			mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
		}
		return;
	}

	/* MTU3_EP0_ST_SETUP */
	if (csr & MTU3_EP0_SETUPPKTRDY) {
		uint32_t len = mtu3_mac_rd(MTU3_RXCOUNT0);
		if (len != 8u) {
			if (len > 0 && len <= 64u) {
				mtu3_fifo_discard(MTU3_FIFO0, len);
			}
			mtu3_mac_wr(MTU3_EP0CSR, (csr & MTU3_EP0_W1C_BITS) | MTU3_EP0_SENDSTALL | MTU3_EP0_SETUPPKTRDY);
			return;
		}
		uint8_t setup[8];
		mtu3_fifo_read(MTU3_FIFO0, setup, 8u);
		mtu3_st.ep0_wlength = (uint16_t)((uint16_t)setup[6] | ((uint16_t)setup[7] << 8));
		if (mtu3_st.ep0_wlength > 0) {
			if (setup[0] & 0x80u) {
				/* Control IN: clear SETUPPKTRDY and set DPHTX before data stage */
				mtu3_mac_wr(MTU3_EP0CSR, (csr & MTU3_EP0_W1C_BITS) | MTU3_EP0_SETUPPKTRDY | MTU3_EP0_DPHTX);
				mtu3_st.ep0_state = MTU3_EP0_ST_TX;
			} else {
				/* Control OUT with data stage: not used by ADB/fastboot -> STALL */
				mtu3_mac_wr(MTU3_EP0CSR, (csr & MTU3_EP0_W1C_BITS) | MTU3_EP0_SETUPPKTRDY | MTU3_EP0_SENDSTALL);
				mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
				return;
			}
		}
		usb_setup(setup);
	}
}

static void
mtu3_bulk_poll(void)
{
	if (!usb_configured || (!usb_in.on && !usb_out.on)) {
		return;
	}
	if (usb_in.on) {
		uint32_t csr = mtu3_mac_rd(MTU3_TX1CSR0);
		if (csr & MTU3_TX_SENTSTALL) {
			mtu3_mac_wr(MTU3_TX1CSR0, (csr & MTU3_TX_W1C_BITS) | MTU3_TX_SENTSTALL);
			csr = mtu3_mac_rd(MTU3_TX1CSR0);
		}
		/*
		 * On MT6897 MTU3 silicon, TX_TXPKTRDY can read 0 while the previous 512B
		 * packet is still queued in TX1 FIFO awaiting a host IN token. Require BOTH
		 * TX_FIFOEMPTY=1 and TX_FIFOFULL=0 before loading the next packet or
		 * completing the transfer so we never overwrite unsent FIFO bytes.
		 */
		if (!(csr & MTU3_TX_TXPKTRDY) && (csr & MTU3_TX_FIFOEMPTY) && !(csr & MTU3_TX_FIFOFULL)) {
			if (usb_in.last) {
				usb_in.on = 0;
			} else {
				uint64_t left = usb_in.size - usb_in.done;
				uint32_t n = left < usb_packet ? (uint32_t)left : usb_packet;
				if (n > 0) {
					mtu3_fifo_write(MTU3_FIFO1, usb_in.at + usb_in.done, n);
				}
				mtu3_mac_wr(MTU3_TX1CSR0, (csr & MTU3_TX_W1C_BITS) | MTU3_TX_TXPKTRDY);
				usb_in.done += n;
				usb_in.last = (usb_in.done == usb_in.size);
			}
		}
	}
	if (usb_out.on) {
		uint32_t csr = mtu3_mac_rd(MTU3_RX1CSR0);
		if (csr & MTU3_RX_SENTSTALL) {
			mtu3_mac_wr(MTU3_RX1CSR0, (csr & MTU3_RX_W1C_BITS) | MTU3_RX_SENTSTALL);
			csr = mtu3_mac_rd(MTU3_RX1CSR0);
		}
		if (csr & MTU3_RX_RXPKTRDY) {
			uint32_t n = (mtu3_mac_rd(MTU3_RX1CSR3) >> 16) & 0xFFFFu;
			uint64_t room = usb_out.size - usb_out.done;
			uint32_t take = (uint64_t)n <= room ? n : (uint32_t)room;
			if (take > 0) {
				mtu3_fifo_read(MTU3_FIFO1, usb_out.at + usb_out.done, take);
			}
			if (n > take) {
				mtu3_fifo_discard(MTU3_FIFO1, n - take);
			}
			/* W1C RX_RXPKTRDY */
			mtu3_mac_wr(MTU3_RX1CSR0, (csr & MTU3_RX_W1C_BITS) | MTU3_RX_RXPKTRDY);
			usb_out.done += take;
			if (n < usb_packet || usb_out.done == usb_out.size) {
				usb_out.on = 0;
			}
		}
	}
}

static void
mtu3_poll(void)
{
	if (!mtu3_st.started) {
		return;
	}
	uint32_t bus = mtu3_mac_rd(MTU3_COMMON_USB_INTR);
	if (bus) {
		mtu3_mac_wr(MTU3_COMMON_USB_INTR, bus); /* W1C */
	}
	uint32_t lnk = mtu3_mac_rd(MTU3_DEV_LINK_INTR);
	if (lnk) {
		mtu3_mac_wr(MTU3_DEV_LINK_INTR, lnk);
	}
	if (bus & (MTU3_INTR_RESET | MTU3_INTR_DISCONN)) {
		mtu3_st.bus_resets++;
		mtu3_address(0);
		mtu3_ep_reset_bits(MTU3_EP0_RST | MTU3_EP1_IN_RST | MTU3_EP1_OUT_RST);
		uint32_t csr0 = mtu3_mac_rd(MTU3_EP0CSR) & MTU3_EP0_W1C_BITS;
		mtu3_mac_wr(MTU3_EP0CSR, (csr0 & ~MTU3_EP0_MAXPKTSZ_MSK) | MTU3_EP0_MAXP);
		mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
		usb_bus_reset();
	}
	mtu3_ep0_poll();
	mtu3_bulk_poll();
}

static void
mtu3_end(struct usb_way *way)
{
	(void)way;
}

static void
mtu3_off(void)
{
	if (!mtu3_st.started) {
		return;
	}
	uint32_t pm = mtu3_mac_rd(MTU3_POWER_MANAGEMENT);
	mtu3_mac_wr(MTU3_POWER_MANAGEMENT, pm & ~(MTU3_PM_SOFT_CONN | MTU3_PM_SUSPENDM_EN));
	mtu3_mac_wr(MTU3_MISC_CTRL, mtu3_mac_rd(MTU3_MISC_CTRL) & ~(MTU3_VBUS_FRC_EN | MTU3_VBUS_ON));
	mtu3_ippc_wr(IPPC_U2_CTRL_0P, mtu3_ippc_rd(IPPC_U2_CTRL_0P) &
	    ~(IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG));
	mtu3_mac_wr(MTU3_LV1IECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_EPIECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR0, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR1, 0xffffffffu);
	mtu3_mac_wr(MTU3_COMMON_USB_INTR_ENABLE, 0u);
	mtu3_mac_wr(MTU3_DEV_LINK_INTR_ENABLE, 0u);
	mtu3_ep_reset_bits(MTU3_EP0_RST | MTU3_EP1_IN_RST | MTU3_EP1_OUT_RST);
	mtu3_st.started = 0;
}

static efi_status
mtu3_start(void)
{
	memset(&mtu3_st, 0, sizeof(mtu3_st));

	/* 1. Ensure MT6897 TOPCKGEN sys_ck and PERICFG_AO frmcnt_ck are ungated */
	if (mtu3_pa_rd32(MT6897_TOPCKGEN_BASE + TOPCK_USB_TOP_STA) & TOPCK_USB_TOP_BIT) {
		mtu3_pa_wr32(MT6897_TOPCKGEN_BASE + TOPCK_USB_TOP_CLR, TOPCK_USB_TOP_BIT);
	}
	if (mtu3_pa_rd32(MT6897_PERICFG_AO_BASE + PERIAO_SSUSB_FRMCNT_STA) & PERIAO_SSUSB_FRMCNT_BIT) {
		mtu3_pa_wr32(MT6897_PERICFG_AO_BASE + PERIAO_SSUSB_FRMCNT_CLR, PERIAO_SSUSB_FRMCNT_BIT);
	}
	mtu3_stall_us(50);

	/* 2. Power on IPPC device domain & USB2 port, keep USB3 disabled for clean HS/FS PIO */
	mtu3_ippc_wr(IPPC_PW_CTRL0, mtu3_ippc_rd(IPPC_PW_CTRL0) & ~IPPC_SW_RST);
	mtu3_ippc_wr(IPPC_PW_CTRL2, mtu3_ippc_rd(IPPC_PW_CTRL2) & ~IPPC_DEV_PDN);

	uint32_t dev_cap = mtu3_ippc_rd(IPPC_DEV_CAP);
	mtu3_st.u3_capable = (dev_cap & 0xffu) != 0;
	mtu3_st.separate_fifo = mtu3_st.u3_capable;
	mtu3_st.hw_id = mtu3_ippc_rd(IPPC_HW_ID);
	mtu3_st.trunk_vers = (mtu3_ippc_rd(IPPC_HW_SUB_ID) >> 16) & 0xffffu;
	mtu3_st.gen2cp = (mtu3_st.trunk_vers >= 0x1003u);

	if (mtu3_st.u3_capable) {
		mtu3_ippc_wr(IPPC_U3_CTRL_0P, mtu3_ippc_rd(IPPC_U3_CTRL_0P) | IPPC_U3_PORT_DIS | IPPC_U3_PORT_PDN);
	}
	/* Force peripheral role & disable OTG comparator (degas mediatek,force-vbus) */
	uint32_t u2c = mtu3_ippc_rd(IPPC_U2_CTRL_0P);
	u2c &= ~(IPPC_U2_PORT_DIS | IPPC_U2_PORT_PDN | IPPC_U2_PORT_HOST_SEL | IPPC_U2_PORT_OTG_SEL);
	u2c |= IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG;
	mtu3_ippc_wr(IPPC_U2_CTRL_0P, u2c);

	/* 3. Bounded wait (20 ms) for SSUSB PLL & U2 MAC clocks */
	uint32_t want1 = IPPC_STS1_SYSPLL | IPPC_STS1_REF_RST_B | IPPC_STS1_SYS125_RST_B;
	int clk_ok = 0;
	for (unsigned i = 0; i < 200; i++) {
		mtu3_st.pw_sts1 = mtu3_ippc_rd(IPPC_PW_STS1);
		mtu3_st.pw_sts2 = mtu3_ippc_rd(IPPC_PW_STS2);
		if ((mtu3_st.pw_sts1 & want1) == want1 && (mtu3_st.pw_sts2 & IPPC_STS2_U2_MAC_RST_B)) {
			clk_ok = 1;
			break;
		}
		mtu3_stall_us(100);
	}
	if (!clk_ok) {
		return EFI_DEVICE_ERROR;
	}

	/* 4. Mask all interrupts & stop any leftover LK QMU queues (slots 1..4) */
	mtu3_mac_wr(MTU3_LV1IECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_EPIECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR0, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR1, 0xffffffffu);
	mtu3_mac_wr(MTU3_COMMON_USB_INTR_ENABLE, 0u);
	mtu3_mac_wr(MTU3_DEV_LINK_INTR_ENABLE, 0u);
	mtu3_mac_wr(MTU3_LTSSM_INTR_ENABLE, 0u);

	for (unsigned q = 0; q < 4; q++) {
		if (mtu3_mac_rd(MTU3_TXQCSR1 + q * 0x10u) & MTU3_QMU_ACTIVE) {
			mtu3_mac_wr(MTU3_TXQCSR1 + q * 0x10u, MTU3_QMU_STOP);
		}
		if (mtu3_mac_rd(MTU3_RXQCSR1 + q * 0x10u) & MTU3_QMU_ACTIVE) {
			mtu3_mac_wr(MTU3_RXQCSR1 + q * 0x10u, MTU3_QMU_STOP);
		}
	}

	/* 5. Clean bus disconnect (200 ms) so host drops any stale LK fastboot state */
	mtu3_mac_wr(MTU3_POWER_MANAGEMENT,
	    mtu3_mac_rd(MTU3_POWER_MANAGEMENT) & ~(MTU3_PM_SOFT_CONN | MTU3_PM_SUSPENDM_EN));
	mtu3_mac_wr(MTU3_USB3_CONFIG, mtu3_mac_rd(MTU3_USB3_CONFIG) & ~MTU3_USB3_EN);
	for (unsigned i = 0; i < 20; i++) {
		mtu3_wdt_kick();
		mtu3_stall_us(10000);
	}

	/* 6. Soft-reset MTU3 device MAC */
	mtu3_ippc_wr(IPPC_DEV_RST_CTRL, mtu3_ippc_rd(IPPC_DEV_RST_CTRL) | IPPC_DEV_SW_RST);
	mtu3_stall_us(10);
	mtu3_ippc_wr(IPPC_DEV_RST_CTRL, mtu3_ippc_rd(IPPC_DEV_RST_CTRL) & ~IPPC_DEV_SW_RST);
	mtu3_stall_us(10);

	/* 7. Re-mask IRQs, clear pending status, configure USB2 HS device mode */
	mtu3_mac_wr(MTU3_LV1IECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_EPIECR, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR0, 0xffffffffu);
	mtu3_mac_wr(MTU3_QIECR1, 0xffffffffu);
	mtu3_mac_wr(MTU3_EPISR, 0xffffffffu);
	mtu3_mac_wr(MTU3_COMMON_USB_INTR, 0xffffffffu);
	mtu3_mac_wr(MTU3_DEV_LINK_INTR, 0xffffffffu);

	mtu3_mac_wr(MTU3_DEVICE_CONF, 0u);
	/* degas board cannot sense hardware VBUS in MTU3 (linux-degas-01 mtu3_force_vbus) */
	mtu3_ippc_wr(IPPC_U2_CTRL_0P,
	    (mtu3_ippc_rd(IPPC_U2_CTRL_0P) & ~IPPC_U2_PORT_OTG_SEL) |
	    IPPC_U2_PORT_FORCE_IDDIG | IPPC_U2_PORT_RG_IDDIG);
	mtu3_mac_wr(MTU3_MISC_CTRL, mtu3_mac_rd(MTU3_MISC_CTRL) | MTU3_VBUS_FRC_EN | MTU3_VBUS_ON);
	mtu3_mac_wr(MTU3_USB3_CONFIG, mtu3_mac_rd(MTU3_USB3_CONFIG) & ~MTU3_USB3_EN);
	mtu3_mac_wr(MTU3_LINK_RESET_INFO, mtu3_mac_rd(MTU3_LINK_RESET_INFO) & ~MTU3_WTCHRP_MSK);

	uint32_t csr0 = mtu3_mac_rd(MTU3_EP0CSR) & MTU3_EP0_W1C_BITS;
	mtu3_mac_wr(MTU3_EP0CSR, (csr0 & ~MTU3_EP0_MAXPKTSZ_MSK) | MTU3_EP0_MAXP);

	/* Enable status bit latching (LV1IECR stays masked -> no CPU IRQ) */
	mtu3_mac_wr(MTU3_EPIESR, MTU3_EP0ISR | MTU3_SETUPENDISR);
	mtu3_mac_wr(MTU3_COMMON_USB_INTR_ENABLE, MTU3_INTR_RESET | MTU3_INTR_DISCONN | MTU3_INTR_SUSPEND);
	mtu3_mac_wr(MTU3_DEV_LINK_INTR_ENABLE, MTU3_DEV_SPEED_CHG_INTR);

	/* Enable HS + soft-connect D+ pullup */
	mtu3_mac_wr(MTU3_POWER_MANAGEMENT,
	    (mtu3_mac_rd(MTU3_POWER_MANAGEMENT) | MTU3_PM_HS_ENABLE | MTU3_PM_LPM_HRWE |
	     MTU3_PM_SOFT_CONN | MTU3_PM_SUSPENDM_EN));
	mtu3_stall_us(100);

	mtu3_st.init_u2_ctrl = mtu3_ippc_rd(IPPC_U2_CTRL_0P);
	mtu3_st.init_misc_ctrl = mtu3_mac_rd(MTU3_MISC_CTRL);
	mtu3_st.init_pm = mtu3_mac_rd(MTU3_POWER_MANAGEMENT);
	mtu3_st.init_dev_conf = mtu3_mac_rd(MTU3_DEVICE_CONF);
	mtu3_st.init_otg_sts = mtu3_ippc_rd(IPPC_OTG_STS);
	mtu3_st.init_devctl = mtu3_mac_rd(MTU3_DEVICE_CONTROL);

	mtu3_st.ep0_state = MTU3_EP0_ST_SETUP;
	mtu3_st.started = 1;
	return EFI_SUCCESS;
}

#endif /* DEGAS_MTU3_H */
