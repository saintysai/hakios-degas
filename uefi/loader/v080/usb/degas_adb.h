#ifndef DEGAS_ADB_H
#define DEGAS_ADB_H

/*
 * Native UEFI ADB server for HakiOS-degas (MT6897 / Xiaomi 14T).
 * Speaks stock Android Debug Bridge wire protocol (CNXN, OPEN, OKAY, WRTE, CLSE)
 * plus sync: (STAT, SEND, DATA, DONE, QUIT) for adb push into RAM.
 * Storage access is STRICTLY READ-ONLY.
 */

#define ADB_CNXN            0x4e584e43u
#define ADB_OPEN            0x4e45504fu
#define ADB_OKAY            0x59414b4fu
#define ADB_CLSE            0x45534c43u
#define ADB_WRTE            0x45545257u

#define ADB_VERSION         0x01000000u
#define ADB_MAXDATA         (256u * 1024u)
#define ADB_STREAMS         4u
#define ADB_OUT_CHUNK       4096u

#define SYNC_STAT           0x54415453u
#define SYNC_SEND           0x444e4553u
#define SYNC_DATA           0x41544144u
#define SYNC_DONE           0x454e4f44u
#define SYNC_OKAY           0x59414b4fu
#define SYNC_FAIL           0x4c494146u
#define SYNC_QUIT           0x54495551u
#define SYNC_DIR_MODE       0040755u

/* ADB USB2 descriptors (Google recovery VID 18d1:d001, class ff/42/01) */
static const uint8_t degas_adb_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0, 0, 0, 64,
	0xd1, 0x18, 0x01, 0xd0, 0x00, 0x01,
	1, 2, 3, 1
};
static const uint8_t degas_adb_cfg_desc[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 0xfa,
	9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 4,
	7, 5, 0x81, 2, 0x00, 0x02, 0,
	7, 5, 0x01, 2, 0x00, 0x02, 0,
};
static const uint8_t degas_adb_qual_desc[10] = {
	10, 6, 0x00, 0x02, 0, 0, 0, 64, 1, 0
};
static const uint8_t degas_adb_str0[4] = { 4, 3, 0x09, 0x04 };
static const uint8_t degas_adb_str_mfr[14] = { 14, 3, 'H',0,'a',0,'k',0,'i',0,'O',0,'S',0 };
static const uint8_t degas_adb_str_prod[22] = { 22, 3, 'd',0,'e',0,'g',0,'a',0,'s',0,'-',0,'U',0,'E',0,'F',0,'I',0 };
static const uint8_t degas_adb_str_ser[22] = { 22, 3, 'D',0,'E',0,'G',0,'A',0,'S',0,'U',0,'E',0,'F',0,'I',0,'1',0 };
static const uint8_t degas_adb_str_ifc[8] = { 8, 3, 'a',0,'d',0,'b',0 };
static const uint8_t *const degas_adb_strings[5] = {
	degas_adb_str0, degas_adb_str_mfr, degas_adb_str_prod, degas_adb_str_ser, degas_adb_str_ifc
};
static const struct degas_usb_descriptors degas_adb_usb_desc = {
	.device = degas_adb_dev_desc,
	.configuration = degas_adb_cfg_desc,
	.qualifier = degas_adb_qual_desc,
	.string_count = 5,
	.strings = degas_adb_strings,
};

struct adb_hdr {
	uint32_t command;
	uint32_t arg0;
	uint32_t arg1;
	uint32_t data_length;
	uint32_t data_crc32;
	uint32_t magic;
};

struct degas_adb_env {
	const char *(*get_log)(uint32_t *out_len);
	const uint8_t *(*get_fdt)(uint32_t *out_len);
	void (*print_memmap)(void (*emit)(const char *s, uint32_t len));
	void (*reboot)(const char *mode);
	int (*check_start_key)(void);
	void (*status_ui)(const char *msg);
	uint8_t *push_buf;
	uint64_t push_cap;
	uint64_t pushed_size;
	uint8_t *fs_work;
	uint64_t fs_work_size;
	const char *slot;
	uint32_t fb_w, fb_h;
	uint64_t ram_win_base, ram_win_size;
	uint64_t ramoops_base, ramoops_size;
	const uint8_t *ramoops_ptr;
	uint64_t persist_base, persist_size;
	const uint8_t *persist_ptr;
	char extra_boot_args[256];
	int start_requested;
};

struct degas_adb_stream {
	uint32_t theirs;
	int shell;
	int sync;
	int todo;
	int waiting;
	char line[256];
	uint32_t typed;
	uint8_t input[128];
	uint32_t heard;
};

struct degas_adb_push {
	uint32_t hdr[2];
	uint32_t hdr_got;
	uint32_t left;
	uint32_t name_len;
	char name[256];
	int sending;
	int failed;
	int over;
	uint64_t got;
	uint8_t reply[256];
	uint32_t reply_len;
};

static struct degas_adb_env *adb_env;
static struct degas_adb_stream adb_streams[ADB_STREAMS];
static struct degas_adb_stream *adb_cur;
static struct degas_adb_push adb_push;
static int adb_connected;
static int adb_online;
static uint32_t adb_peer_maxdata = 4096u;
static uint8_t adb_rx_buf[ADB_MAXDATA + 512u] __attribute__((aligned(64)));
static uint8_t adb_tx_scratch[ADB_OUT_CHUNK] __attribute__((aligned(64)));
static char adb_out_buf[ADB_OUT_CHUNK];
static uint32_t adb_out_len;
static uint8_t adb_io_chunk[65536u] __attribute__((aligned(4096)));

static int adb_str_eq(const char *a, const char *b) {
	while (*a && *b && *a == *b) { a++; b++; }
	return *a == 0 && *b == 0;
}
static int adb_starts_with(const char *s, const char *p) {
	while (*p) {
		if (*s++ != *p++) return 0;
	}
	return 1;
}
static uint32_t adb_strlen(const char *s) {
	uint32_t n = 0;
	while (s[n]) n++;
	return n;
}

static int
adb_parse_hex(const char **pp, uint64_t *out)
{
	const char *p = *pp;
	while (*p == ' ') p++;
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
	uint64_t v = 0;
	int any = 0;
	while (*p) {
		char c = *p;
		unsigned d;
		if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
		else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
		else break;
		v = (v << 4) | d;
		any = 1;
		p++;
	}
	if (!any || (*p != 0 && *p != ' ')) return 0;
	while (*p == ' ') p++;
	*pp = p;
	*out = v;
	return 1;
}

/* Synchronous bulk TX/RX over degas_usb.h */
static int64_t
adb_usb_wait_ep(uint8_t ep)
{
	for (;;) {
		mtu3_wdt_kick();
		uint32_t st = 0, xst = 0;
		uint8_t xep = 0;
		uint64_t bytes = 0;
		uint32_t ev = degas_usb_poll_event(&st, &xep, &xst, &bytes);
		if (ev == DEGAS_USB_EVENT_STATE) {
			adb_connected = (st == DEGAS_USB_STATE_CONNECTED);
			if (adb_env && adb_env->status_ui) {
				adb_env->status_ui(adb_connected
				    ? (mtu3_high() ? "UEFI ADB: USB connected (High-Speed 512B)"
				                   : "UEFI ADB: USB connected (Full-Speed 64B)")
				    : "UEFI ADB: USB disconnected");
			}
			if (!adb_connected) {
				adb_online = 0;
				return -1;
			}
			if (ep == 0xffu) return 0;
		} else if (ev == DEGAS_USB_EVENT_TRANSFER) {
			if (xep == ep) {
				return (xst == DEGAS_USB_XFER_OK) ? (int64_t)bytes : -1;
			}
		} else {
			if ((ep == 0xffu || ep == 0x01u) && adb_env && adb_env->check_start_key && adb_env->check_start_key()) {
				adb_env->start_requested = 1;
				return -2;
			}
			mtu3_stall_us(10);
		}
	}
}

static int64_t
adb_usb_tx(const void *data, uint64_t len)
{
	if (!adb_connected || len == 0) return len == 0 ? 0 : -1;
	if (EFI_ERROR(degas_usb_queue(0x81u, len, (void *)(uintptr_t)data))) return -1;
	return adb_usb_wait_ep(0x81u);
}

static int64_t
adb_usb_rx(void *buf, uint64_t len)
{
	if (!adb_connected || len == 0) return -1;
	if (EFI_ERROR(degas_usb_queue(0x01u, len, buf))) return -1;
	return adb_usb_wait_ep(0x01u);
}

static int
adb_send(uint32_t cmd, uint32_t arg0, uint32_t arg1, const void *data, uint32_t len)
{
	struct adb_hdr h;
	h.command = cmd;
	h.arg0 = arg0;
	h.arg1 = arg1;
	h.data_length = len;
	h.data_crc32 = 0;
	h.magic = cmd ^ 0xffffffffu;
	const uint8_t *p = (const uint8_t *)data;
	for (uint32_t i = 0; i < len; i++) {
		h.data_crc32 += p[i];
	}
	if (adb_usb_tx(&h, sizeof(h)) != (int64_t)sizeof(h)) return 0;
	if (len > 0 && adb_usb_tx(data, len) != (int64_t)len) return 0;
	return 1;
}

static uint32_t
adb_sid(const struct degas_adb_stream *s)
{
	return (uint32_t)(s - adb_streams) + 1u;
}

static struct degas_adb_stream *
adb_find_stream(uint32_t ours, uint32_t theirs)
{
	if (ours < 1u || ours > ADB_STREAMS) return NULL;
	struct degas_adb_stream *s = &adb_streams[ours - 1u];
	return (s->theirs != 0 && s->theirs == theirs) ? s : NULL;
}

static void
adb_push_forget(void)
{
	if (adb_push.sending && adb_env && adb_env->push_buf && adb_env->push_cap >= 4) {
		memset(adb_env->push_buf, 0, 4);
		adb_env->pushed_size = 0;
	}
	adb_push.sending = 0;
}

static void
adb_close(struct degas_adb_stream *s)
{
	uint32_t theirs = s->theirs;
	s->theirs = 0;
	if (s->sync) {
		adb_push_forget();
		s->sync = 0;
	}
	if (theirs != 0 && adb_online) {
		adb_send(ADB_CLSE, adb_sid(s), theirs, NULL, 0);
	}
}

static void
adb_offline(void)
{
	adb_online = 0;
	adb_push_forget();
	memset(adb_streams, 0, sizeof(adb_streams));
}

static void
adb_push_reply(const void *data, uint32_t len)
{
	if (len <= sizeof(adb_push.reply) - adb_push.reply_len) {
		memcpy(adb_push.reply + adb_push.reply_len, data, len);
		adb_push.reply_len += len;
	}
}

static void
adb_push_fail(const char *why)
{
	if (adb_push.failed) return;
	adb_push.failed = 1;
	adb_push_forget();
	uint32_t l = adb_strlen(why);
	uint32_t ans[2] = { SYNC_FAIL, l };
	adb_push_reply(ans, 8);
	adb_push_reply(why, l);
}

static void
adb_push_handle_cmd(void)
{
	uint32_t id = adb_push.hdr[0];
	uint32_t arg = adb_push.hdr[1];
	if (id == SYNC_STAT) {
		uint32_t ans[4] = { SYNC_STAT, SYNC_DIR_MODE, 0, 0 };
		adb_push_reply(ans, sizeof(ans));
		return;
	}
	if (id == SYNC_SEND) {
		adb_push.sending = 1;
		adb_push.failed = 0;
		adb_push.got = 0;
		if (adb_env == NULL || adb_env->push_buf == NULL || adb_env->push_cap < 4096) {
			adb_push_fail("no RAM push buffer available");
			return;
		}
		adb_env->pushed_size = 0;
		memset(adb_env->push_buf, 0, 16);
		return;
	}
	if (id == SYNC_DONE) {
		(void)arg;
		if (!adb_push.failed && adb_push.sending) {
			if (adb_push.got < 64) {
				adb_push_fail("payload too small");
			} else {
				uint32_t magic = 0;
				memcpy(&magic, adb_env->push_buf, 4);
				int valid_xnup = (magic == 0x50554e58u); /* "XNUP" */
				int valid_xnuz = (magic == 0x5a554e58u); /* "XNUZ" */
				int valid_gz   = (adb_env->push_buf[0] == 0x1fu && adb_env->push_buf[1] == 0x8bu);
				if (!valid_xnup && !valid_xnuz && !valid_gz) {
					adb_push_fail("expected XNUP, XNUZ, or gzip payload");
				} else {
					adb_env->pushed_size = adb_push.got;
					adb_push.sending = 0;
					uint32_t ok[2] = { SYNC_OKAY, 0 };
					adb_push_reply(ok, 8);
				}
			}
		}
		adb_push.sending = 0;
		return;
	}
	if (id == SYNC_QUIT) {
		adb_push.over = 1;
		return;
	}
	adb_push_fail("read-only UEFI sync: only push of XNUP/XNUZ/gz to /ram/ is supported");
}

static void
adb_push_take(const uint8_t *data, uint32_t len)
{
	while (len > 0) {
		if (adb_push.left > 0) {
			uint32_t n = len < adb_push.left ? len : adb_push.left;
			if (adb_push.hdr[0] == SYNC_DATA) {
				if (adb_push.sending && !adb_push.failed) {
					if (adb_push.got + n > adb_env->push_cap) {
						adb_push_fail("payload exceeds RAM buffer");
					} else {
						memcpy(adb_env->push_buf + adb_push.got, data, n);
						adb_push.got += n;
					}
				}
			} else if (adb_push.hdr[0] == SYNC_STAT || adb_push.hdr[0] == SYNC_SEND) {
				for (uint32_t i = 0; i < n && adb_push.name_len + 1 < sizeof(adb_push.name); i++) {
					adb_push.name[adb_push.name_len++] = (char)data[i];
				}
				adb_push.name[adb_push.name_len] = 0;
			}
			data += n;
			len -= n;
			adb_push.left -= n;
			if (adb_push.left == 0 && (adb_push.hdr[0] == SYNC_STAT || adb_push.hdr[0] == SYNC_SEND)) {
				adb_push_handle_cmd();
			}
			continue;
		}
		uint32_t need = 8u - adb_push.hdr_got;
		uint32_t take = len < need ? len : need;
		memcpy((uint8_t *)adb_push.hdr + adb_push.hdr_got, data, take);
		adb_push.hdr_got += take;
		data += take;
		len -= take;
		if (adb_push.hdr_got == 8u) {
			adb_push.hdr_got = 0;
			uint32_t id = adb_push.hdr[0];
			uint32_t arg = adb_push.hdr[1];
			if (id == SYNC_DATA) {
				adb_push.left = arg;
			} else if (id == SYNC_STAT || id == SYNC_SEND) {
				adb_push.name_len = 0;
				adb_push.name[0] = 0;
				adb_push.left = arg;
				if (arg == 0) adb_push_handle_cmd();
			} else {
				adb_push_handle_cmd();
			}
		}
	}
}

static void
adb_open(uint32_t theirs, const uint8_t *data, uint32_t len)
{
	char name[256];
	uint32_t n = len < sizeof(name) - 1 ? len : (uint32_t)sizeof(name) - 1;
	memcpy(name, data, n);
	name[n] = 0;
	while (n > 0 && name[n - 1] == 0) n--;

	struct degas_adb_stream *s = NULL;
	for (unsigned i = 0; i < ADB_STREAMS; i++) {
		if (adb_streams[i].theirs == 0) { s = &adb_streams[i]; break; }
	}
	const char *cmd = NULL;
	int sync = 0;
	if (adb_starts_with(name, "shell:")) {
		cmd = name + 6;
	} else if (adb_starts_with(name, "exec:")) {
		cmd = name + 5;
	} else if (adb_starts_with(name, "reboot:")) {
		name[6] = ' ';
		cmd = name;
	} else if (adb_str_eq(name, "sync:")) {
		sync = 1;
		cmd = "";
		for (unsigned i = 0; i < ADB_STREAMS; i++) {
			if (adb_streams[i].sync && adb_streams[i].theirs != 0) {
				adb_close(&adb_streams[i]);
			}
		}
	}
	if (cmd == NULL || theirs == 0 || s == NULL) {
		adb_send(ADB_CLSE, 0, theirs, NULL, 0);
		return;
	}
	memset(s, 0, sizeof(*s));
	s->theirs = theirs;
	s->sync = sync;
	s->shell = !sync && *cmd == 0;
	s->todo = !sync;
	if (sync) {
		memset(&adb_push, 0, sizeof(adb_push));
	}
	uint32_t clen = adb_strlen(cmd);
	if (clen >= sizeof(s->line)) clen = sizeof(s->line) - 1;
	memcpy(s->line, cmd, clen);
	s->line[clen] = 0;
	adb_send(ADB_OKAY, adb_sid(s), theirs, NULL, 0);
}

/* Receive and dispatch one ADB packet from host */
static int
adb_recv_one(void)
{
	int64_t n = adb_usb_rx(adb_rx_buf, sizeof(struct adb_hdr));
	if (n == 0) return 1; /* ZLP */
	if (n < 0) return 0;
	if (n != (int64_t)sizeof(struct adb_hdr)) return 1;

	struct adb_hdr h;
	memcpy(&h, adb_rx_buf, sizeof(h));
	if (h.magic != (h.command ^ 0xffffffffu) || h.data_length > ADB_MAXDATA) {
		return 0;
	}
	uint32_t got = 0;
	while (got < h.data_length) {
		int64_t k = adb_usb_rx(adb_rx_buf + got, h.data_length - got);
		if (k < 0) return 0;
		got += (uint32_t)k;
	}

	if (h.command == ADB_CNXN) {
		static const char banner[] =
			"device::ro.product.name=degas;ro.product.model=Xiaomi 14T;ro.product.device=degas;features=";
		adb_offline();
		adb_online = 1;
		adb_peer_maxdata = h.arg1 < ADB_MAXDATA ? h.arg1 : ADB_MAXDATA;
		if (adb_peer_maxdata < 4096u) adb_peer_maxdata = 4096u;
		adb_send(ADB_CNXN, ADB_VERSION, ADB_MAXDATA, banner, sizeof(banner) - 1);
		if (adb_env && adb_env->status_ui) {
			adb_env->status_ui("UEFI ADB: Host connected (degas MT6897 PIO HS)");
		}
		return 1;
	}
	if (!adb_online) return 1;

	if (h.command == ADB_OPEN) {
		adb_open(h.arg0, adb_rx_buf, h.data_length);
	} else if (h.command == ADB_OKAY) {
		struct degas_adb_stream *s = adb_find_stream(h.arg1, h.arg0);
		if (s != NULL) s->waiting = 0;
	} else if (h.command == ADB_CLSE) {
		struct degas_adb_stream *s = adb_find_stream(h.arg1, h.arg0);
		if (s != NULL) {
			s->theirs = 0;
			if (s->sync) { adb_push_forget(); s->sync = 0; }
		}
	} else if (h.command == ADB_WRTE) {
		struct degas_adb_stream *s = adb_find_stream(h.arg1, h.arg0);
		if (s == NULL) {
			adb_send(ADB_CLSE, 0, h.arg0, NULL, 0);
		} else {
			adb_send(ADB_OKAY, h.arg1, h.arg0, NULL, 0);
			if (s->sync) {
				adb_push_take(adb_rx_buf, h.data_length);
			} else if (s->shell) {
				uint32_t room = (uint32_t)sizeof(s->input) - s->heard;
				uint32_t take = h.data_length < room ? h.data_length : room;
				memcpy(s->input + s->heard, adb_rx_buf, take);
				s->heard += take;
			}
		}
	}
	return 1;
}

static void
adb_write_raw(const void *data, uint64_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	while (len > 0 && adb_cur != NULL && adb_cur->theirs != 0 && adb_online) {
		while (adb_cur->theirs != 0 && adb_cur->waiting && adb_online) {
			if (!adb_recv_one()) return;
		}
		if (adb_cur->theirs == 0 || !adb_online) return;
		uint32_t chunk = adb_peer_maxdata < ADB_OUT_CHUNK ? adb_peer_maxdata : ADB_OUT_CHUNK;
		if (len < chunk) chunk = (uint32_t)len;
		memcpy(adb_tx_scratch, p, chunk);
		adb_cur->waiting = 1;
		if (!adb_send(ADB_WRTE, adb_sid(adb_cur), adb_cur->theirs, adb_tx_scratch, chunk)) {
			adb_online = 0;
			return;
		}
		p += chunk;
		len -= chunk;
	}
}

static void
adb_flush(void)
{
	if (adb_out_len > 0) {
		uint32_t n = adb_out_len;
		adb_out_len = 0;
		adb_write_raw(adb_out_buf, n);
	}
}

static void
adb_emit(const char *s, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		if (adb_out_len >= sizeof(adb_out_buf)) {
			adb_flush();
		}
		adb_out_buf[adb_out_len++] = s[i];
	}
}

static void
adb_puts(const char *s)
{
	adb_emit(s, adb_strlen(s));
}

static void
adb_put_hex(uint64_t v, unsigned min_digits)
{
	char tmp[20];
	unsigned n = 0;
	do {
		tmp[n++] = "0123456789abcdef"[v & 15u];
		v >>= 4;
	} while (v != 0 || n < min_digits);
	while (n > 0) {
		char c = tmp[--n];
		adb_emit(&c, 1);
	}
}

static void
adb_put_dec(uint64_t v)
{
	char tmp[24];
	unsigned n = 0;
	do {
		tmp[n++] = (char)('0' + (v % 10u));
		v /= 10u;
	} while (v != 0);
	while (n > 0) {
		char c = tmp[--n];
		adb_emit(&c, 1);
	}
}

/* Safe MT6897 mapped physical address check for peek */
static int
adb_peek_allowed(uint64_t pa, uint64_t bytes)
{
	static const struct { uint64_t lo, hi; } ok[] = {
		{ 0x0011b000ULL, 0x0011d000ULL },
		{ 0x0c400000ULL, 0x0c640000ULL },
		{ 0x10000000ULL, 0x10001000ULL },
		{ 0x10005000ULL, 0x10006000ULL },
		{ 0x11012000ULL, 0x11013000ULL },
		{ 0x11036000ULL, 0x11037000ULL },
		{ 0x11200000ULL, 0x11204000ULL },
		{ 0x112b0000ULL, 0x112b3000ULL },
		{ 0x14000000ULL, 0x14800000ULL },
		{ 0x1c001000ULL, 0x1c002000ULL },
		{ 0x1c00a000ULL, 0x1c00b000ULL },
		{ 0x1cc04000ULL, 0x1cc05000ULL },
		{ 0x1e800000ULL, 0x1e801000ULL },
		{ 0x1e810000ULL, 0x1e811000ULL },
		{ 0x1e980000ULL, 0x1e984000ULL },
		{ 0x40000000ULL, 0x48170000ULL },
		{ 0x137000000ULL, 0x137100000ULL },
	};
	if (bytes == 0 || pa + bytes < pa) return 0;
	for (unsigned i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		if (pa >= ok[i].lo && pa + bytes <= ok[i].hi) return 1;
	}
	return 0;
}

static int
adb_super_list_cb(void *arg, const char *name, uint64_t size)
{
	(void)arg;
	adb_puts("  super:");
	adb_puts(name);
	adb_puts(" 0x");
	adb_put_hex(size, 1);
	adb_puts(" (");
	adb_put_dec(size >> 20);
	adb_puts(" MiB)\n");
	return 0;
}

static int
adb_fs_ls_cb(void *arg, const char *name, struct fs_node *node)
{
	struct fs *fsp = (struct fs *)arg;
	fs_load(fsp, node);
	char t = (node->type == FS_DIR) ? 'd' : (node->type == FS_LINK) ? 'l' : (node->type == FS_FILE) ? 'f' : '?';
	adb_emit(&t, 1);
	adb_puts(" ");
	adb_put_dec(node->size);
	adb_puts("\t");
	adb_puts(name);
	adb_puts("\n");
	return 0;
}

static void
adb_cmd_partitions(void)
{
	unsigned n = degas_gpt_count();
	if (n == 0) {
		adb_puts("no GPT partitions detected (UFS BlockIO unavailable)\n");
		return;
	}
	adb_puts("GPT partitions (read-only, count=");
	adb_put_dec(n);
	adb_puts("):\n");
	for (unsigned i = 0; i < n; i++) {
		const struct degas_gpt_part *p = degas_gpt_at(i);
		uint64_t sz = (p->last_lba - p->first_lba + 1ULL) * (uint64_t)p->block_size;
		adb_puts("  ");
		adb_puts(p->name);
		adb_puts(" 0x");
		adb_put_hex(sz, 1);
		adb_puts("\n");
	}
	struct vol sup;
	if (degas_gpt_open("super", &sup) && super_is(&sup)) {
		const char *slot = (adb_env && adb_env->slot) ? adb_env->slot : "_b";
		adb_puts("Android super logical partitions (active slot ");
		adb_puts(slot);
		adb_puts("):\n");
		super_list(&sup, slot, degas_super_meta_buf, sizeof(degas_super_meta_buf), adb_super_list_cb, NULL);
	}
}

static void
adb_cmd_read(const char *arg)
{
	char name[44];
	unsigned k = 0;
	while (*arg == ' ') arg++;
	while (*arg && *arg != ' ' && k + 1 < sizeof(name)) name[k++] = *arg++;
	name[k] = 0;
	uint64_t off = 0, len = ~0ULL;
	while (*arg == ' ') arg++;
	if (k == 0 || (*arg && !adb_parse_hex(&arg, &off)) || (*arg && !adb_parse_hex(&arg, &len)) || *arg != 0) {
		adb_puts("usage: read NAME [OFFSET_HEX [LENGTH_HEX]]\n");
		return;
	}
	static struct super_part sp;
	struct vol v;
	char rname[44];
	const char *slot = (adb_env && adb_env->slot) ? adb_env->slot : "_b";
	if (!degas_vol_open(name, slot, &sp, &v, rname, sizeof(rname))) {
		adb_puts("not found: ");
		adb_puts(name);
		adb_puts("\n");
		return;
	}
	if (off >= v.size) {
		adb_puts("offset past end (size=0x");
		adb_put_hex(v.size, 1);
		adb_puts(")\n");
		return;
	}
	if (len > v.size - off) len = v.size - off;
	if (adb_cur->shell) {
		adb_puts("binary stream (0x");
		adb_put_hex(len, 1);
		adb_puts(" bytes): use adb exec-out read ");
		adb_puts(name);
		adb_puts(" > ");
		adb_puts(name);
		adb_puts(".img\n");
		return;
	}
	adb_flush();
	while (len > 0 && adb_cur->theirs != 0 && adb_online) {
		uint64_t want = len < sizeof(adb_io_chunk) ? len : sizeof(adb_io_chunk);
		if (!v.read(v.ctx, off, want, adb_io_chunk)) {
			break;
		}
		adb_write_raw(adb_io_chunk, want);
		off += want;
		len -= want;
	}
}

static void
adb_cmd_fs(int is_cat, const char *arg)
{
	char part[44], path[200];
	unsigned k = 0;
	while (*arg == ' ') arg++;
	while (*arg && *arg != ' ' && k + 1 < sizeof(part)) part[k++] = *arg++;
	part[k] = 0;
	while (*arg == ' ') arg++;
	unsigned m = 0;
	while (*arg && m + 1 < sizeof(path)) path[m++] = *arg++;
	path[m] = 0;
	if (k == 0 || (is_cat && m == 0)) {
		adb_puts(is_cat ? "usage: cat PART PATH\n" : "usage: ls PART [PATH]\n");
		return;
	}
	if (!is_cat && m == 0) { path[0] = '/'; path[1] = 0; }
	if (adb_env == NULL || adb_env->fs_work == NULL || adb_env->fs_work_size < (2ULL << 20)) {
		adb_puts("no EROFS scratch memory\n");
		return;
	}
	static struct super_part sp;
	static struct fs fsp;
	struct vol v;
	char rname[44];
	const char *slot = adb_env->slot ? adb_env->slot : "_b";
	if (!degas_vol_open(part, slot, &sp, &v, rname, sizeof(rname))) {
		adb_puts("partition not found: ");
		adb_puts(part);
		adb_puts("\n");
		return;
	}
	if (fs_mount(&fsp, &v, adb_env->fs_work, adb_env->fs_work_size) != FS_OK) {
		adb_puts("unrecognized filesystem on ");
		adb_puts(rname);
		adb_puts("\n");
		return;
	}
	struct fs_node node;
	int r = fs_lookup(&fsp, path, &node);
	if (r != FS_OK) {
		adb_puts("not found: ");
		adb_puts(path);
		adb_puts(" (on ");
		adb_puts(rname);
		adb_puts(" ");
		adb_puts(fs_kind(&fsp));
		adb_puts(")\n");
		return;
	}
	if (!is_cat) {
		adb_puts("[");
		adb_puts(rname);
		adb_puts(" ");
		adb_puts(fs_kind(&fsp));
		adb_puts("] ");
		adb_puts(path);
		adb_puts("\n");
		fs_list(&fsp, &node, adb_fs_ls_cb, &fsp);
		return;
	}
	adb_flush();
	uint64_t off = 0;
	while (off < node.size && adb_cur->theirs != 0 && adb_online) {
		uint64_t want = node.size - off;
		if (want > sizeof(adb_io_chunk)) want = sizeof(adb_io_chunk);
		int64_t got = fs_read(&fsp, &node, off, want, adb_io_chunk);
		if (got <= 0) break;
		adb_write_raw(adb_io_chunk, (uint64_t)got);
		off += (uint64_t)got;
	}
}

static void
adb_cmd_fwpack(void)
{
	if (degas_fw.packed_files == 0 && adb_env != NULL &&
	    adb_env->fs_work != NULL && adb_env->fs_work_size >= DEGAS_FW_WORK_SIZE + 0x10000ULL) {
		(void)degas_fwpack_collect(adb_env->fs_work, adb_env->fs_work_size, "", NULL, 0);
	}
	if (degas_fw.packed_files == 0) {
		adb_puts("FirmwarePack: 0 files collected yet\n");
		return;
	}
	adb_puts("FirmwarePack (slot=");
	adb_puts(degas_fw.slot ? degas_fw.slot : "?");
	adb_puts(", files=");
	adb_put_dec(degas_fw.packed_files);
	adb_puts(", bytes=");
	adb_put_dec(degas_fw.pack_used);
	adb_puts("):\n");
	for (unsigned i = 0; i < degas_fw.n_found && i < degas_fw.packed_files; i++) {
		adb_puts("  ");
		adb_puts(degas_fw.found[i].vol_name);
		adb_puts(":");
		adb_puts(degas_fw.found[i].name);
		adb_puts(" (");
		adb_put_dec(degas_fw.found[i].node.size);
		adb_puts(" B)\n");
	}
}

static void
adb_cmd_peek(const char *arg)
{
	uint64_t addr = 0, cnt = 1;
	if (!adb_parse_hex(&arg, &addr) || (*arg && !adb_parse_hex(&arg, &cnt)) || *arg != 0 ||
	    (addr & 3ULL) != 0 || cnt == 0 || cnt > 256ULL) {
		adb_puts("usage: peek ADDR_HEX [COUNT_HEX <= 0x100]\n");
		return;
	}
	if (!adb_peek_allowed(addr, cnt * 4ULL)) {
		adb_puts("unmapped address (blocked for safety): 0x");
		adb_put_hex(addr, 8);
		adb_puts("\n");
		return;
	}
	for (uint64_t i = 0; i < cnt; i++) {
		if ((i & 3ULL) == 0) {
			if (i > 0) adb_puts("\n");
			adb_put_hex(addr + i * 4ULL, 8);
			adb_puts(":");
		}
		adb_puts(" ");
		adb_put_hex(mtu3_pa_rd32(addr + i * 4ULL), 8);
	}
	adb_puts("\n");
}

#define ADB_HKLG_MAGIC 0x474c4b48u
#define ADB_HKLG_VER   1u
#define ADB_HKLG_HDR   32u

static inline void
adb_clean_inv_pa(uint64_t pa, uint64_t len)
{
#if defined(__aarch64__) && !defined(MTU3_HOST_TEST)
	uint64_t p = pa & ~63ULL;
	uint64_t e = pa + len;
	while (p < e) {
		__asm__ volatile ("dc civac, %0" :: "r"(p) : "memory");
		p += 64ULL;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	(void)pa;
	(void)len;
#endif
}

static inline uint32_t
adb_mem_rd32(const uint8_t *ptr, uint64_t base, uint32_t off)
{
	if (ptr != NULL) {
		uint32_t v = 0;
		memcpy(&v, ptr + off, 4);
		return v;
	}
	return mtu3_pa_rd32(base + (uint64_t)off);
}

static void
adb_mem_stream_range(const uint8_t *ptr, uint64_t base, uint32_t off, uint32_t len)
{
	if (len == 0) return;
	if (ptr != NULL) {
		adb_write_raw(ptr + off, len);
		return;
	}
	while (len > 0 && adb_cur->theirs != 0 && adb_online) {
		uint32_t n = len > (uint32_t)sizeof(adb_io_chunk) ? (uint32_t)sizeof(adb_io_chunk) : len;
		uint32_t pos = 0;
		while (pos < n) {
			uint32_t aoff = (off + pos) & ~3u;
			uint32_t sub = (off + pos) & 3u;
			uint32_t w = mtu3_pa_rd32(base + (uint64_t)aoff);
			uint8_t b[4];
			memcpy(b, &w, 4);
			uint32_t take = 4u - sub;
			if (take > n - pos) take = n - pos;
			memcpy(adb_io_chunk + pos, b + sub, take);
			pos += take;
		}
		adb_write_raw(adb_io_chunk, n);
		off += n;
		len -= n;
	}
}

static int
adb_hklg_probe(uint64_t *out_base, uint64_t *out_sz, const uint8_t **out_ptr,
    uint32_t *out_seq, uint32_t *out_cap, uint32_t *out_start, uint32_t *out_size, uint64_t *out_total)
{
	uint64_t pbase = (adb_env && adb_env->persist_base != 0) ? adb_env->persist_base : 0x137000000ULL;
	uint64_t psz = (adb_env && adb_env->persist_size >= 64ULL) ? adb_env->persist_size : 0x100000ULL;
	const uint8_t *pptr = adb_env ? adb_env->persist_ptr : NULL;
	if (psz > 0x400000ULL) psz = 0x400000ULL;
	if (out_base) *out_base = pbase;
	if (out_sz) *out_sz = psz;
	if (out_ptr) *out_ptr = pptr;
	if (pptr == NULL) {
		if (!adb_peek_allowed(pbase, psz)) {
			return 0;
		}
		adb_clean_inv_pa(pbase, ADB_HKLG_HDR);
	}
	uint32_t magic = adb_mem_rd32(pptr, pbase, 0);
	uint32_t ver = adb_mem_rd32(pptr, pbase, 4);
	uint32_t seq = adb_mem_rd32(pptr, pbase, 8);
	uint32_t cap = adb_mem_rd32(pptr, pbase, 12);
	uint32_t start = adb_mem_rd32(pptr, pbase, 16);
	uint32_t size = adb_mem_rd32(pptr, pbase, 20);
	uint32_t tlo = adb_mem_rd32(pptr, pbase, 24);
	uint32_t thi = adb_mem_rd32(pptr, pbase, 28);
	uint32_t max_cap = (uint32_t)(psz - ADB_HKLG_HDR);
	if (magic != ADB_HKLG_MAGIC || ver != ADB_HKLG_VER || cap == 0 || cap > max_cap) {
		return 0;
	}
	if (size > cap) size = cap;
	if (start >= cap) start = 0;
	if (out_seq) *out_seq = seq;
	if (out_cap) *out_cap = cap;
	if (out_start) *out_start = start;
	if (out_size) *out_size = size;
	if (out_total) *out_total = ((uint64_t)thi << 32) | (uint64_t)tlo;
	return 1;
}

static void
adb_cmd_ramoops(const char *arg)
{
	while (arg && *arg == ' ') arg++;
	int mode = 0; /* 0=auto (HKLG -> DBGC), 1=ring (HKLG), 2=pstore (DBGC), 3=info */
	if (arg && adb_str_eq(arg, "ring")) mode = 1;
	else if (arg && adb_str_eq(arg, "pstore")) mode = 2;
	else if (arg && adb_str_eq(arg, "info")) mode = 3;

	uint64_t pbase = 0, psz = 0, ptotal = 0;
	const uint8_t *pptr = NULL;
	uint32_t pseq = 0, pcap = 0, pstart = 0, psize = 0;
	int hklg_ok = adb_hklg_probe(&pbase, &psz, &pptr, &pseq, &pcap, &pstart, &psize, &ptotal);

	uint64_t base = (adb_env && adb_env->ramoops_base != 0) ? adb_env->ramoops_base : 0x480af000ULL;
	uint64_t rsz = (adb_env && adb_env->ramoops_size >= 64ULL) ? adb_env->ramoops_size : 0x40000ULL;
	const uint8_t *rptr = adb_env ? adb_env->ramoops_ptr : NULL;
	if (rsz > 0x400000ULL) rsz = 0x400000ULL;
	int dbgc_allowed = (rptr != NULL) || adb_peek_allowed(base, rsz);
	uint32_t sig = dbgc_allowed ? adb_mem_rd32(rptr, base, 0) : 0u;
	uint32_t start = dbgc_allowed ? adb_mem_rd32(rptr, base, 4) : 0u;
	uint32_t size = dbgc_allowed ? adb_mem_rd32(rptr, base, 8) : 0u;
	uint32_t cap = (uint32_t)(rsz - 12ULL);

	if (mode == 3) {
		adb_puts("HKLG ring @0x"); adb_put_hex(pbase, 9);
		if (hklg_ok) {
			adb_puts(": VALID boot_seq="); adb_put_dec(pseq);
			adb_puts(" size="); adb_put_dec(psize);
			adb_puts("/"); adb_put_dec(pcap);
			adb_puts(" total="); adb_put_dec(ptotal);
			adb_puts("\n");
		} else {
			adb_puts(": empty/invalid\n");
		}
		adb_puts("DBGC pstore @0x"); adb_put_hex(base, 8);
		if (dbgc_allowed && sig == 0x43474244u) {
			adb_puts(": VALID size="); adb_put_dec(size > cap ? cap : size);
			adb_puts("/"); adb_put_dec(cap);
			adb_puts("\n");
		} else {
			adb_puts(": no PRZ magic (sig=0x"); adb_put_hex(sig, 8); adb_puts(")\n");
		}
		return;
	}

	if (mode == 1 || (mode == 0 && hklg_ok && psize > 0)) {
		if (!hklg_ok) {
			adb_puts("ramoops ring: no HKLG magic at 0x");
			adb_put_hex(pbase, 9);
			adb_puts("\n");
			return;
		}
		if (psize == 0) {
			adb_puts("ramoops ring: empty (0 bytes)\n");
			return;
		}
		if (pptr == NULL) {
			adb_clean_inv_pa(pbase + ADB_HKLG_HDR, pcap);
		}
		adb_flush();
		if (psize == pcap && pstart > 0) {
			adb_mem_stream_range(pptr, pbase, ADB_HKLG_HDR + pstart, pcap - pstart);
			adb_mem_stream_range(pptr, pbase, ADB_HKLG_HDR, pstart);
		} else {
			adb_mem_stream_range(pptr, pbase, ADB_HKLG_HDR, psize);
		}
		return;
	}

	if (!dbgc_allowed) {
		adb_puts("ramoops address not mapped/allowed: 0x");
		adb_put_hex(base, 8);
		adb_puts("\n");
		return;
	}
	if (sig != 0x43474244u) {
		adb_puts("ramoops: no PRZ magic (sig=0x");
		adb_put_hex(sig, 8);
		adb_puts(") at 0x");
		adb_put_hex(base, 8);
		adb_puts("\n");
		return;
	}
	if (size > cap) size = cap;
	if (start >= cap) start = 0;
	if (size == 0) {
		adb_puts("ramoops: empty (0 bytes)\n");
		return;
	}
	adb_flush();
	if (size == cap && start > 0) {
		adb_mem_stream_range(rptr, base, 12u + start, cap - start);
		adb_mem_stream_range(rptr, base, 12u, start);
	} else {
		adb_mem_stream_range(rptr, base, 12u, size);
	}
}

static void
adb_execute(const char *line)
{
	while (*line == ' ') line++;
	if (*line == 0) return;

	if (adb_str_eq(line, "help") || adb_str_eq(line, "?")) {
		adb_puts(
			"HakiOS-degas UEFI ADB (v0.8.0 port, MT6897 MTU3 PIO, READ-ONLY storage)\n"
			"  help                  this help\n"
			"  info                  board, USB, UFS, RAM & screen summary\n"
			"  log                   UEFI loader log\n"
			"  memory                UEFI memory map\n"
			"  tree                  dump live LK DTB (adb exec-out tree > degas.dtb)\n"
			"  partitions            list GPT & Android super logical partitions\n"
			"  read NAME [OFF [LEN]] raw read-only dump (adb exec-out read NAME > out.img)\n"
			"  ls PART [PATH]        list EROFS/ext4/FAT directory on GPT or super partition\n"
			"  cat PART PATH         read file from EROFS/ext4/FAT (read-only)\n"
			"  fwpack                show collected Android firmware blobs (FWPK)\n"
			"  ramoops [ring|pstore|info] dump HKLG persistent ring or pstore (adb exec-out ramoops > log.txt)\n"
			"  peek ADDR [COUNT]     read-only 32-bit MMIO/RAM inspect (mapped ranges only)\n"
			"  images                show RAM payload pushed via adb push FILE /ram/\n"
			"  drop                  clear pushed RAM payload\n"
			"  start [EXTRA_ARGS]    shutdown USB & boot HakiOS XNU\n"
			"  reboot [bootloader]   reset device\n"
			"  poweroff              power off device\n"
			"  exit                  close shell\n"
		);
	} else if (adb_str_eq(line, "info")) {
		adb_puts("HakiOS-degas UEFI v0.8.0 (Xiaomi 14T / MT6897)\n");
		adb_puts("  USB: MT6897 MTU3 PIO ");
		adb_puts(mtu3_high() ? "High-Speed (512B)" : "Full-Speed (64B)");
		adb_puts(" hw_id=0x"); adb_put_hex(mtu3_st.hw_id, 8);
		adb_puts(" trunk=0x"); adb_put_hex(mtu3_st.trunk_vers, 4);
		adb_puts(" sts1=0x"); adb_put_hex(mtu3_st.pw_sts1, 8);
		adb_puts("\n  UFS GPT: "); adb_put_dec(degas_gpt_count());
		adb_puts(" partitions, slot="); adb_puts((adb_env && adb_env->slot) ? adb_env->slot : "?");
		adb_puts("\n  FWPK: "); adb_put_dec(degas_fw.packed_files);
		adb_puts(" files ("); adb_put_dec(degas_fw.pack_used); adb_puts(" B)");
		if (adb_env) {
			adb_puts("\n  Screen: "); adb_put_dec(adb_env->fb_w);
			adb_puts("x"); adb_put_dec(adb_env->fb_h);
			adb_puts("  RAM win: 0x"); adb_put_hex(adb_env->ram_win_base, 8);
			adb_puts("+0x"); adb_put_hex(adb_env->ram_win_size, 8);
		}
		adb_puts("\n");
	} else if (adb_str_eq(line, "log") || adb_str_eq(line, "dmesg")) {
		uint32_t len = 0;
		const char *log = (adb_env && adb_env->get_log) ? adb_env->get_log(&len) : NULL;
		if (log != NULL && len > 0) {
			adb_flush();
			adb_write_raw(log, len);
		} else {
			adb_puts("(empty log)\n");
		}
	} else if (adb_str_eq(line, "memory")) {
		if (adb_env && adb_env->print_memmap) {
			adb_env->print_memmap(adb_emit);
		} else {
			adb_puts("memory map callback unavailable\n");
		}
	} else if (adb_str_eq(line, "tree")) {
		uint32_t sz = 0;
		const uint8_t *fdt = (adb_env && adb_env->get_fdt) ? adb_env->get_fdt(&sz) : NULL;
		if (fdt == NULL || sz < 40) {
			adb_puts("no live DTB found\n");
		} else if (adb_cur->shell) {
			adb_puts("DTB is "); adb_put_dec(sz);
			adb_puts(" bytes: use adb exec-out tree > degas.dtb\n");
		} else {
			adb_flush();
			adb_write_raw(fdt, sz);
		}
	} else if (adb_str_eq(line, "partitions")) {
		adb_cmd_partitions();
	} else if (adb_starts_with(line, "read ")) {
		adb_cmd_read(line + 5);
	} else if (adb_starts_with(line, "ls ")) {
		adb_cmd_fs(0, line + 3);
	} else if (adb_starts_with(line, "cat ")) {
		adb_cmd_fs(1, line + 4);
	} else if (adb_str_eq(line, "fwpack")) {
		adb_cmd_fwpack();
	} else if (adb_str_eq(line, "ramoops") || adb_starts_with(line, "ramoops ")) {
		adb_cmd_ramoops(adb_starts_with(line, "ramoops ") ? line + 8 : "");
	} else if (adb_starts_with(line, "peek ")) {
		adb_cmd_peek(line + 5);
	} else if (adb_str_eq(line, "images")) {
		if (adb_env && adb_env->pushed_size > 0) {
			adb_puts("pushed RAM payload: "); adb_put_dec(adb_env->pushed_size);
			adb_puts(" bytes (capacity "); adb_put_dec(adb_env->push_cap >> 20); adb_puts(" MiB)\n");
		} else {
			adb_puts("no pushed RAM payload (embedded XNUP payload will boot on 'start')\n");
		}
	} else if (adb_str_eq(line, "drop")) {
		if (adb_env && adb_env->push_buf && adb_env->push_cap >= 4) {
			memset(adb_env->push_buf, 0, 4);
			adb_env->pushed_size = 0;
		}
		adb_puts("dropped pushed RAM payload\n");
	} else if (adb_str_eq(line, "start") || adb_starts_with(line, "start ")) {
		if (adb_env) {
			adb_env->extra_boot_args[0] = 0;
			if (adb_starts_with(line, "start ")) {
				const char *a = line + 6;
				while (*a == ' ') a++;
				uint32_t l = adb_strlen(a);
				if (l >= sizeof(adb_env->extra_boot_args)) l = sizeof(adb_env->extra_boot_args) - 1;
				memcpy(adb_env->extra_boot_args, a, l);
				adb_env->extra_boot_args[l] = 0;
			}
			adb_env->start_requested = 1;
		}
		adb_puts("booting HakiOS XNU...\n");
	} else if (adb_str_eq(line, "reboot") || adb_starts_with(line, "reboot ")) {
		const char *m = adb_starts_with(line, "reboot ") ? line + 7 : "";
		adb_puts("rebooting...\n");
		adb_flush();
		if (adb_env && adb_env->reboot) adb_env->reboot(m);
	} else if (adb_str_eq(line, "poweroff")) {
		adb_puts("powering off...\n");
		adb_flush();
		if (adb_env && adb_env->reboot) adb_env->reboot("off");
	} else {
		adb_puts("unknown command: ");
		adb_puts(line);
		adb_puts(" (type 'help')\n");
	}
}

static void
adb_serve_streams(void)
{
	for (unsigned i = 0; i < ADB_STREAMS; i++) {
		struct degas_adb_stream *s = &adb_streams[i];
		adb_cur = s;
		if (s->theirs == 0) continue;
		if (s->sync) {
			if (adb_push.reply_len > 0) {
				uint8_t rep[sizeof(adb_push.reply)];
				uint32_t n = adb_push.reply_len;
				memcpy(rep, adb_push.reply, n);
				adb_push.reply_len = 0;
				adb_write_raw(rep, n);
			}
			if (adb_push.over && adb_push.reply_len == 0 && s->theirs != 0) {
				adb_close(s);
			}
		} else if (s->todo) {
			s->todo = 0;
			if (s->shell) {
				adb_puts("HakiOS-degas UEFI ADB shell (read-only). Type 'help'.\nUEFI> ");
				adb_flush();
			} else {
				if (!adb_str_eq(s->line, "exit")) {
					adb_execute(s->line);
				}
				adb_flush();
				while (s->theirs != 0 && s->waiting && adb_online) {
					if (!adb_recv_one()) break;
				}
				adb_close(s);
			}
		} else if (s->heard > 0) {
			uint8_t keys[sizeof(s->input)];
			uint32_t n = s->heard;
			memcpy(keys, s->input, n);
			s->heard = 0;
			for (uint32_t k = 0; k < n && s->theirs != 0; k++) {
				uint8_t c = keys[k];
				if (c == 4u && s->typed == 0) {
					adb_flush();
					adb_close(s);
					break;
				} else if (c == 3u) {
					s->typed = 0;
					adb_puts("^C\nUEFI> ");
				} else if (c == '\r' || c == '\n') {
					s->line[s->typed] = 0;
					char cmd[sizeof(s->line)];
					memcpy(cmd, s->line, sizeof(cmd));
					s->typed = 0;
					adb_puts("\n");
					if (adb_str_eq(cmd, "exit")) {
						adb_flush();
						adb_close(s);
						break;
					}
					adb_execute(cmd);
					if (s->theirs != 0) adb_puts("UEFI> ");
				} else if (c == 8u || c == 127u) {
					if (s->typed > 0) {
						s->typed--;
						adb_puts("\b \b");
					}
				} else if (c >= 32u && c < 127u && s->typed + 1 < sizeof(s->line)) {
					s->line[s->typed++] = (char)c;
					char ch = (char)c;
					adb_emit(&ch, 1);
				}
			}
			adb_flush();
		}
	}
}

/* Main UEFI ADB interactive loop; returns when user runs `start` or presses Power key */
static efi_status
degas_adb_run(struct degas_adb_env *env)
{
	adb_env = env;
	adb_connected = 0;
	adb_online = 0;
	adb_out_len = 0;
	memset(adb_streams, 0, sizeof(adb_streams));
	memset(&adb_push, 0, sizeof(adb_push));

	if (env->status_ui) {
		env->status_ui("UEFI ADB: Starting MT6897 MTU3 USB2 PIO gadget...");
	}
	efi_status st = degas_usb_start(&degas_adb_usb_desc);
	if (EFI_ERROR(st)) {
		if (env->status_ui) {
			env->status_ui("UEFI ADB: MTU3 clock/start failed, continuing boot...");
		}
		return st;
	}
	if (env->status_ui) {
		char diag[160];
		uint32_t dp = 0;
		static const char hx[] = "0123456789abcdef";
		const char *lbls[] = { "MTU3 id=", " u2=", " misc=", " pm=", " conf=", " otg=", " ctl=" };
		uint32_t vals[] = {
			mtu3_st.hw_id, mtu3_st.init_u2_ctrl, mtu3_st.init_misc_ctrl,
			mtu3_st.init_pm, mtu3_st.init_dev_conf, mtu3_st.init_otg_sts, mtu3_st.init_devctl
		};
		for (unsigned k = 0; k < 7u; k++) {
			for (const char *q = lbls[k]; *q && dp + 1 < sizeof(diag); q++) diag[dp++] = *q;
			for (int sh = 28; sh >= 0 && dp + 1 < sizeof(diag); sh -= 4) diag[dp++] = hx[(vals[k] >> sh) & 0xfu];
		}
		diag[dp] = 0;
		env->status_ui(diag);
		env->status_ui("UEFI ADB ready (adb devices / adb shell / adb push). Press Power to boot HakiOS.");
	}

	while (!env->start_requested) {
		if (!adb_connected) {
			adb_offline();
			int64_t r = adb_usb_wait_ep(0xffu);
			if (r == -2) break;
			continue;
		}
		if (!adb_recv_one()) {
			continue;
		}
		adb_serve_streams();
	}

	degas_usb_stop();
	return EFI_SUCCESS;
}

#endif /* DEGAS_ADB_H */
