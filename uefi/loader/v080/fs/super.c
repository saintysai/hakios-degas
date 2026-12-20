/* Part of the loader (included by loader.c, or by tests/fs on a computer): Android's dynamic partitions in "super". */
/*
 * Adapted for HakiOS-degas dual-boot:
 * When the active slot is _b (HakiOS) while Android (ColorOS/HyperOS) lives in _a,
 * vendor_b/odm_b/system_b exist in lp_metadata with 0 extents (0 bytes). For unsuffixed
 * lookups ("vendor", "odm", "system"), super_find() prefers a non-empty match in the
 * active slot first, then exact unsuffixed name, then falls back to the opposite slot
 * (checking both metadata copies) before accepting an empty partition.
 */
#define SUPER_GEOMETRY_MAGIC    0x616c4467u     /* "gDla" */
#define SUPER_HEADER_MAGIC      0x414c5030u     /* "0PLA" */
#define SUPER_MAX_EXTENTS       64
#define SUPER_MAX_DEVICES       4

/* A logical partition: its extents, each on one of the devices */
struct super_part {
	char name[40];
	unsigned extents;
	struct {
		uint64_t at;            /* the logical partition's byte where this extent starts */
		uint64_t length;        /* bytes */
		uint64_t target;        /* the device's byte; ~0: zeros */
		unsigned device;
	} e[SUPER_MAX_EXTENTS];
	struct vol device[SUPER_MAX_DEVICES];
	struct vol vol;                 /* the partition as one volume: super_vol */
};

/* the volume a super_part is: each read split at its extents */
FS_API int
super_read(void *ctx, uint64_t off, uint64_t len, void *buf)
{
	struct super_part *p = ctx;
	uint8_t *out = buf;

	while (len) {
		unsigned i;
		for (i = 0; i < p->extents; i++) {
			if (off >= p->e[i].at && off - p->e[i].at < p->e[i].length)
				break;
		}
		if (i == p->extents)
			return 0;
		uint64_t in = off - p->e[i].at, n = p->e[i].length - in;
		if (n > len)
			n = len;
		if (p->e[i].target == ~0ull) {
			memset(out, 0, n);
		} else {
			struct vol *d = &p->device[p->e[i].device];
			if (!d->read || !d->read(d->ctx, p->e[i].target + in, n, out))
				return 0;
		}
		out += n;
		off += n;
		len -= n;
	}
	return 1;
}

/* The phone's super on SUPER (a volume over the whole partition): does it have dynamic partitions? */
FS_API int
super_is(const struct vol *super)
{
	uint8_t g[8];
	return super->size > 12288 && super->read(super->ctx, 4096, 8, g) && fs_le32(g) == SUPER_GEOMETRY_MAGIC;
}

FS_API int
super_has_slot_suffix(const char *name)
{
	unsigned len = 0;
	while (name[len])
		len++;
	return len >= 2 && name[len - 2] == '_' && (name[len - 1] == 'a' || name[len - 1] == 'b');
}

FS_API int
super_find_in_copy(const struct vol *super, const char *want,
		   int (*open)(const char *name, struct vol *out),
		   uint8_t *buf, uint32_t max, unsigned copy, int require_nonempty,
		   struct super_part *p)
{
	if (!super->read(super->ctx, 12288 + (uint64_t)copy * max, max, buf) || fs_le32(buf) != SUPER_HEADER_MAGIC)
		return FS_BAD;
	uint32_t header = fs_le32(buf + 8), tables = fs_le32(buf + 44);
	if (header < 128 || (uint64_t)header + tables > max)
		return FS_BAD;
	const uint8_t *t = buf + header;

	uint32_t p_at = fs_le32(buf + 80), p_n = fs_le32(buf + 84), p_size = fs_le32(buf + 88);
	uint32_t x_at = fs_le32(buf + 92), x_n = fs_le32(buf + 96), x_size = fs_le32(buf + 100);
	uint32_t d_at = fs_le32(buf + 116), d_n = fs_le32(buf + 120), d_size = fs_le32(buf + 124);
	if ((uint64_t)p_at + (uint64_t)p_n * p_size > tables || (uint64_t)x_at + (uint64_t)x_n * x_size > tables ||
	    (uint64_t)d_at + (uint64_t)d_n * d_size > tables || p_size < 52 || x_size < 24 || (d_n && d_size < 64))
		return FS_BAD;

	for (uint32_t i = 0; i < p_n; i++) {
		const uint8_t *e = t + p_at + (uint64_t)i * p_size;
		unsigned j = 0;
		while (j < 36 && e[j] && e[j] == (uint8_t)want[j])
			j++;
		if (j > 36 || (j < 36 && e[j]) || want[j])
			continue;

		uint32_t first = fs_le32(e + 40), n = fs_le32(e + 44);
		if (n > SUPER_MAX_EXTENTS || (uint64_t)first + n > x_n)
			return FS_UNSUPPORTED;
		if (require_nonempty && n == 0)
			return FS_NOT_FOUND;

		memset(p, 0, sizeof(*p));
		unsigned k = 0;
		while (want[k] && k < 36) {
			p->name[k] = want[k];
			k++;
		}
		p->name[k] = 0;
		p->device[0] = *super;
		uint64_t at = 0;
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *xe = t + x_at + (uint64_t)(first + x) * x_size;
			uint64_t sectors = fs_le64(xe);
			uint32_t type = fs_le32(xe + 8), source = fs_le32(xe + 20);
			p->e[x].at = at;
			p->e[x].length = sectors * 512;
			p->e[x].target = type == 1 ? ~0ull : fs_le64(xe + 12) * 512;
			p->e[x].device = source;
			if (type > 1 || source >= SUPER_MAX_DEVICES || (source && source >= d_n))
				return FS_UNSUPPORTED;
			if (type == 0 && source && !p->device[source].read) {
				const uint8_t *d = t + d_at + (uint64_t)source * d_size;
				char dev[40];
				unsigned m = 0;
				while (m < 36 && d[24 + m]) {
					dev[m] = (char)d[24 + m];
					m++;
				}
				dev[m] = 0;
				if (!open || !open(dev, &p->device[source]))
					return FS_NOT_FOUND;
			}
			at += sectors * 512;
		}
		if (require_nonempty && at == 0)
			return FS_NOT_FOUND;
		p->extents = n;
		p->vol.read = super_read;
		p->vol.ctx = p;
		p->vol.size = at;
		return FS_OK;
	}
	return FS_NOT_FOUND;
}

FS_API void
super_make_name(char *out, const char *base, const char *suffix)
{
	unsigned k = 0;
	for (const char *c = base; *c && k < 36; c++)
		out[k++] = *c;
	for (const char *c = suffix ? suffix : ""; *c && k < 36; c++)
		out[k++] = *c;
	out[k] = 0;
}

/*
 * NAME (and NAME with SLOT, "_a", "_b" or "") in SUPER, into P.
 * For unsuffixed names on dual-boot A/B phones where active slot has 0-byte placeholders,
 * falls back to the opposite slot (_b <-> _a) and other metadata copy before accepting empty.
 */
FS_API int
super_find(const struct vol *super, const char *name, const char *slot,
	   int (*open)(const char *name, struct vol *out), uint8_t *buf, uint64_t buf_size, struct super_part *p)
{
	uint8_t g[64];

	memset(p, 0, sizeof(*p));
	if (!super->read(super->ctx, 4096, sizeof(g), g) || fs_le32(g) != SUPER_GEOMETRY_MAGIC)
		return FS_BAD;
	uint32_t max = fs_le32(g + 40), slots = fs_le32(g + 44);
	if (max < 4096 || max > buf_size || slots == 0)
		return max > buf_size ? FS_UNSUPPORTED : FS_BAD;

	unsigned copy0 = slot && slot[0] == '_' && slot[1] == 'b' && slots > 1 ? 1 : 0;
	unsigned copy1 = slots > 1 ? (copy0 ^ 1u) : copy0;
	int explicit_slot = super_has_slot_suffix(name);
	const char *alt_slot = "";
	if (!explicit_slot && slot && slot[0] == '_') {
		if (slot[1] == 'b')
			alt_slot = "_a";
		else if (slot[1] == 'a')
			alt_slot = "_b";
	}

	char want[40];
	int r;

	/* Pass 1: prefer non-empty matches in priority order */
	if (!explicit_slot && slot && slot[0]) {
		super_make_name(want, name, slot);
		r = super_find_in_copy(super, want, open, buf, max, copy0, 1, p);
		if (r == FS_OK || r == FS_UNSUPPORTED)
			return r;
	}
	super_make_name(want, name, "");
	r = super_find_in_copy(super, want, open, buf, max, copy0, 1, p);
	if (r == FS_OK || r == FS_UNSUPPORTED)
		return r;

	if (alt_slot[0]) {
		super_make_name(want, name, alt_slot);
		r = super_find_in_copy(super, want, open, buf, max, copy0, 1, p);
		if (r == FS_OK || r == FS_UNSUPPORTED)
			return r;
		if (slots > 1) {
			r = super_find_in_copy(super, want, open, buf, max, copy1, 1, p);
			if (r == FS_OK || r == FS_UNSUPPORTED)
				return r;
		}
	}
	if (slots > 1) {
		super_make_name(want, name, "");
		r = super_find_in_copy(super, want, open, buf, max, copy1, 1, p);
		if (r == FS_OK || r == FS_UNSUPPORTED)
			return r;
	}

	/* Pass 2: allow an empty match if explicitly named or only empty exists */
	if (!explicit_slot && slot && slot[0]) {
		super_make_name(want, name, slot);
		r = super_find_in_copy(super, want, open, buf, max, copy0, 0, p);
		if (r == FS_OK || r == FS_UNSUPPORTED)
			return r;
	}
	super_make_name(want, name, "");
	r = super_find_in_copy(super, want, open, buf, max, copy0, 0, p);
	if (r == FS_OK || r == FS_UNSUPPORTED)
		return r;
	if (slots > 1) {
		r = super_find_in_copy(super, want, open, buf, max, copy1, 0, p);
		if (r == FS_OK || r == FS_UNSUPPORTED)
			return r;
	}
	return r == FS_BAD ? FS_BAD : FS_NOT_FOUND;
}

/* Each logical partition's name (with its slot), for a listing: FN gets each, until it returns nonzero */
FS_API int
super_list(const struct vol *super, const char *slot, uint8_t *buf, uint64_t buf_size,
	   int (*fn)(void *arg, const char *name, uint64_t size), void *arg)
{
	uint8_t g[64];

	if (!super->read(super->ctx, 4096, sizeof(g), g) || fs_le32(g) != SUPER_GEOMETRY_MAGIC)
		return FS_BAD;
	uint32_t max = fs_le32(g + 40), slots = fs_le32(g + 44);
	if (max < 4096 || max > buf_size)
		return FS_UNSUPPORTED;
	unsigned copy = slot && slot[0] == '_' && slot[1] == 'b' && slots > 1 ? 1 : 0;
	if (!super->read(super->ctx, 12288 + (uint64_t)copy * max, max, buf) || fs_le32(buf) != SUPER_HEADER_MAGIC) {
		if (copy == 0 || !super->read(super->ctx, 12288, max, buf) || fs_le32(buf) != SUPER_HEADER_MAGIC)
			return FS_BAD;
	}
	uint32_t header = fs_le32(buf + 8);
	const uint8_t *t = buf + header;
	uint32_t p_at = fs_le32(buf + 80), p_n = fs_le32(buf + 84), p_size = fs_le32(buf + 88);
	uint32_t x_at = fs_le32(buf + 92), x_size = fs_le32(buf + 100);
	if (header + (uint64_t)p_at + (uint64_t)p_n * p_size > max)
		return FS_BAD;
	for (uint32_t i = 0; i < p_n; i++) {
		const uint8_t *e = t + p_at + (uint64_t)i * p_size;
		char n[40];
		unsigned j = 0;
		while (j < 36 && e[j]) {
			n[j] = (char)e[j];
			j++;
		}
		n[j] = 0;
		uint64_t size = 0;
		for (uint32_t x = 0; x < fs_le32(e + 44); x++) {
			uint64_t at = header + x_at + (uint64_t)(fs_le32(e + 40) + x) * x_size;
			if (at + 8 <= max)
				size += fs_le64(buf + at) * 512;
		}
		if (fn(arg, n, size))
			break;
	}
	return FS_OK;
}
