#ifndef DEGAS_USB_H
#define DEGAS_USB_H

/*
 * USB2 Device Core + MSFT100 WinUSB descriptors + polled bulk transfer engine
 * Adapted from upstream xnu-uefi OpenDuet/Usb.h, wired directly to degas_mtu3.h.
 */

enum {
	DEGAS_USB_EVENT_NONE = 0,
	DEGAS_USB_EVENT_STATE = 1,
	DEGAS_USB_EVENT_TRANSFER = 2
};
enum {
	DEGAS_USB_XFER_OK = 1,
	DEGAS_USB_XFER_CANCELLED = 2
};
enum {
	DEGAS_USB_STATE_CONNECTED = 0,
	DEGAS_USB_STATE_DISCONNECTED = 1
};

struct usb_way {
	uint8_t *at;
	uint64_t size;
	uint64_t done;
	int on;
	int last;
	uint32_t failed;
};

struct degas_usb_descriptors {
	const uint8_t *device;
	const uint8_t *configuration;
	const uint8_t *qualifier;
	uint8_t string_count;
	const uint8_t *const *strings;
};

static struct usb_way usb_in, usb_out;
static int usb_configured, usb_told, usb_started;
static uint32_t usb_packet = 512u;
static const struct degas_usb_descriptors *usb_set;
static uint8_t usb_text[256];

#include "degas_mtu3.h"

/* WinUSB / MSFT100 OS descriptors so Windows recognizes UEFI ADB without manual INF */
#define MSFT_VENDOR_CODE 0x20u
static const uint8_t msft_os_str[18] = {
	18, 3, 'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0, MSFT_VENDOR_CODE, 0
};
static const uint8_t msft_compat_id[40] = {
	40, 0, 0, 0, 0, 1, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0,
	0, 1, 'W', 'I', 'N', 'U', 'S', 'B', 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};
static const uint8_t msft_ext_props[142] = {
	142, 0, 0, 0, 0, 1, 5, 0, 1, 0,
	132, 0, 0, 0, 1, 0, 0, 0, 40, 0,
	'D',0,'e',0,'v',0,'i',0,'c',0,'e',0,'I',0,'n',0,'t',0,'e',0,
	'r',0,'f',0,'a',0,'c',0,'e',0,'G',0,'U',0,'I',0,'D',0,0,0,
	78, 0, 0, 0,
	'{',0,'F',0,'7',0,'2',0,'F',0,'E',0,'0',0,'D',0,'4',0,'-',0,
	'C',0,'B',0,'C',0,'B',0,'-',0,'4',0,'0',0,'7',0,'D',0,'-',0,
	'8',0,'8',0,'1',0,'4',0,'-',0,'9',0,'E',0,'D',0,'6',0,'7',0,
	'3',0,'D',0,'0',0,'C',0,'3',0,'B',0,'7',0,'}',0,0,0
};

static void
usb_cancel(struct usb_way *way)
{
	if (way->on) {
		mtu3_end(way);
		way->on = 0;
		way->failed = DEGAS_USB_XFER_CANCELLED;
	}
}

static void
usb_cancel_all(void)
{
	usb_cancel(&usb_in);
	usb_cancel(&usb_out);
}

static void
usb_bus_reset(void)
{
	usb_cancel_all();
	usb_configured = 0;
	usb_packet = mtu3_high() ? 512u : 64u;
}

static uint32_t
usb_build_config(uint8_t *out, int high, uint8_t desc_type)
{
	const uint8_t *src = usb_set->configuration;
	uint32_t total = (uint32_t)src[2] | ((uint32_t)src[3] << 8);
	if (total > sizeof(usb_text)) {
		total = sizeof(usb_text);
	}
	memcpy(out, src, total);
	out[1] = desc_type;
	uint16_t maxp = high ? 512u : 64u;
	for (uint32_t pos = 0; pos + 2u <= total && out[pos] >= 2u; pos += out[pos]) {
		if (out[pos + 1] == 5u && pos + 6u <= total) {
			out[pos + 4] = (uint8_t)(maxp & 0xffu);
			out[pos + 5] = (uint8_t)(maxp >> 8);
		}
	}
	return total;
}

static void
usb_descriptor(uint8_t type, uint8_t index, uint32_t asked)
{
	int high = mtu3_high();
	switch (type) {
	case 1: /* DEVICE */
		mtu3_answer(usb_set->device, usb_set->device[0], asked);
		return;
	case 2: /* CONFIGURATION */
		mtu3_answer(usb_text, usb_build_config(usb_text, high, 2), asked);
		return;
	case 3: /* STRING */
		if (index == 0xeeu) {
			mtu3_answer(msft_os_str, sizeof(msft_os_str), asked);
			return;
		}
		if (index < usb_set->string_count) {
			mtu3_answer(usb_set->strings[index], usb_set->strings[index][0], asked);
			return;
		}
		break;
	case 6: /* DEVICE_QUALIFIER */
		if (usb_set->qualifier != NULL) {
			mtu3_answer(usb_set->qualifier, usb_set->qualifier[0], asked);
			return;
		}
		break;
	case 7: /* OTHER_SPEED_CONFIGURATION */
		mtu3_answer(usb_text, usb_build_config(usb_text, !high, 7), asked);
		return;
	default:
		break;
	}
	mtu3_refuse();
}

static void
usb_setup(const uint8_t *s)
{
	uint32_t value = (uint32_t)s[2] | ((uint32_t)s[3] << 8);
	uint32_t index = (uint32_t)s[4] | ((uint32_t)s[5] << 8);
	uint32_t asked = (uint32_t)s[6] | ((uint32_t)s[7] << 8);

	/* MSFT100 WinUSB vendor requests */
	if ((s[0] & 0x60u) == 0x40u && (s[0] & 0x80u) && s[1] == MSFT_VENDOR_CODE) {
		if (index == 4u) {
			mtu3_answer(msft_compat_id, sizeof(msft_compat_id), asked);
		} else if (index == 5u) {
			mtu3_answer(msft_ext_props, sizeof(msft_ext_props), asked);
		} else {
			mtu3_refuse();
		}
		return;
	}
	if ((s[0] & 0x60u) != 0) {
		mtu3_refuse();
		return;
	}
	switch (s[1]) {
	case 0: /* GET_STATUS */
		usb_text[0] = 0;
		usb_text[1] = 0;
		if ((s[0] & 0x1fu) == 2u && (index & 0x7fu) == 1u) {
			usb_text[0] = mtu3_held((uint8_t)index) ? 1u : 0u;
		}
		mtu3_answer(usb_text, 2u, asked);
		return;
	case 1: /* CLEAR_FEATURE */
	case 3: /* SET_FEATURE */
		if ((s[0] & 0x1fu) == 2u && value == 0) {
			if ((index & 0x7fu) == 1u) {
				mtu3_hold((uint8_t)index, s[1] == 3u);
			}
			mtu3_accept();
			return;
		}
		break;
	case 5: /* SET_ADDRESS */
		mtu3_address((uint8_t)(value & 0x7fu));
		mtu3_accept();
		return;
	case 6: /* GET_DESCRIPTOR */
		usb_descriptor((uint8_t)(value >> 8), (uint8_t)value, asked);
		return;
	case 8: /* GET_CONFIGURATION */
		usb_text[0] = usb_configured ? 1u : 0u;
		mtu3_answer(usb_text, 1u, asked);
		return;
	case 9: /* SET_CONFIGURATION */
		if (value > 1u) {
			break;
		}
		usb_cancel_all();
		if (value == 1u) {
			mtu3_bulk_on();
		}
		usb_configured = (int)value;
		usb_told = 0;
		mtu3_accept();
		return;
	case 10: /* GET_INTERFACE */
		usb_text[0] = 0;
		mtu3_answer(usb_text, 1u, asked);
		return;
	case 11: /* SET_INTERFACE */
		if (value == 0 && index == 0) {
			usb_cancel_all();
			mtu3_bulk_on();
			usb_told = 0;
			mtu3_accept();
			return;
		}
		break;
	default:
		break;
	}
	mtu3_refuse();
}

static efi_status
degas_usb_start(const struct degas_usb_descriptors *desc)
{
	if (desc == NULL || desc->device == NULL || desc->configuration == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (usb_started) {
		usb_cancel_all();
		mtu3_off();
		usb_started = 0;
	}
	usb_set = desc;
	usb_configured = 0;
	usb_told = 1;
	memset(&usb_in, 0, sizeof(usb_in));
	memset(&usb_out, 0, sizeof(usb_out));
	efi_status st = mtu3_start();
	usb_started = (st == EFI_SUCCESS);
	return st;
}

static void
degas_usb_stop(void)
{
	if (usb_started) {
		usb_cancel_all();
		mtu3_off();
		usb_configured = 0;
		memset(&usb_in, 0, sizeof(usb_in));
		memset(&usb_out, 0, sizeof(usb_out));
		usb_started = 0;
	}
}

static efi_status
degas_usb_queue(uint8_t ep, uint64_t size, void *buf)
{
	struct usb_way *way = (ep == 0x81u) ? &usb_in : (ep == 0x01u) ? &usb_out : NULL;
	if (way == NULL || buf == NULL || size == 0) {
		return EFI_INVALID_PARAMETER;
	}
	if (!usb_started || !usb_configured || usb_told != 2 || way->on || way->size != 0) {
		return EFI_NOT_READY;
	}
	way->at = (uint8_t *)buf;
	way->size = size;
	way->done = 0;
	way->last = 0;
	way->failed = 0;
	way->on = 1;
	return EFI_SUCCESS;
}

/* Poll controller and return next event: 0=none, 1=state, 2=transfer */
static uint32_t
degas_usb_poll_event(uint32_t *out_state, uint8_t *out_ep, uint32_t *out_status, uint64_t *out_bytes)
{
	if (!usb_started) {
		return DEGAS_USB_EVENT_NONE;
	}
	mtu3_poll();

	if (usb_told != 1 + usb_configured) {
		usb_told = 1 + usb_configured;
		usb_cancel_all();
		usb_in.size = usb_out.size = usb_in.failed = usb_out.failed = 0;
		if (out_state) {
			*out_state = usb_configured ? DEGAS_USB_STATE_CONNECTED : DEGAS_USB_STATE_DISCONNECTED;
		}
		return DEGAS_USB_EVENT_STATE;
	}

	struct usb_way *done = (!usb_in.on && usb_in.size != 0) ? &usb_in :
	    (!usb_out.on && usb_out.size != 0) ? &usb_out : NULL;
	if (done != NULL) {
		if (out_ep) *out_ep = (done == &usb_in) ? 0x81u : 0x01u;
		if (out_status) *out_status = done->failed ? done->failed : DEGAS_USB_XFER_OK;
		if (out_bytes) *out_bytes = done->done;
		done->size = 0;
		done->failed = 0;
		return DEGAS_USB_EVENT_TRANSFER;
	}
	return DEGAS_USB_EVENT_NONE;
}

#endif /* DEGAS_USB_H */
