#ifndef DEGAS_GPT_H
#define DEGAS_GPT_H

/*
 * Strictly read-only GPT + Android super partition reader for HakiOS-degas UEFI.
 * Supports whole-disk 4 KiB / 512 B EFI_BLOCK_IO_PROTOCOL (primary GPT + CRC32)
 * as well as host-test block device callbacks (DEGAS_FS_HOST_TEST).
 * Zero write paths exist in this module.
 */

#define DEGAS_GPT_MAX_PARTS   128u
#define DEGAS_GPT_BUF_SIZE    (64u * 1024u)

typedef int (*degas_blk_read_fn)(void *ctx, uint64_t lba, uint64_t bytes, void *buf);

struct degas_gpt_part {
	char name[40];
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t attrs;
	uint32_t block_size;
	degas_blk_read_fn read_fn;
	void *read_ctx;
};

static struct degas_gpt_part degas_gpt_parts[DEGAS_GPT_MAX_PARTS];
static unsigned degas_gpt_count_val;
static uint8_t degas_gpt_io_buf[DEGAS_GPT_BUF_SIZE] __attribute__((aligned(4096)));
static uint8_t degas_super_meta_buf[128u * 1024u] __attribute__((aligned(4096)));

static uint32_t
degas_gpt_crc32(const uint8_t *data, uint32_t len)
{
	uint32_t crc = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i];
		for (unsigned b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
		}
	}
	return ~crc;
}

static int
degas_gpt_streq_ci(const char *a, const char *b)
{
	while (*a && *b) {
		int ca = (unsigned char)*a++;
		int cb = (unsigned char)*b++;
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb)
			return 0;
	}
	return *a == 0 && *b == 0;
}

static int
degas_gpt_part_read(void *ctx, uint64_t off, uint64_t len, void *buf)
{
	const struct degas_gpt_part *p = (const struct degas_gpt_part *)ctx;
	uint32_t bs = p->block_size;
	uint64_t total;
	uint8_t *dst = (uint8_t *)buf;

	if (p == NULL || p->read_fn == NULL || bs == 0 || bs > DEGAS_GPT_BUF_SIZE || (DEGAS_GPT_BUF_SIZE % bs) != 0)
		return 0;
	total = (p->last_lba - p->first_lba + 1ULL) * (uint64_t)bs;
	if (off > total || len > total - off)
		return 0;

	while (len > 0) {
		uint64_t rel_lba = off / bs;
		uint64_t skip = off % bs;
		uint64_t nblocks = (skip + len + bs - 1ULL) / bs;
		uint64_t max_blocks = DEGAS_GPT_BUF_SIZE / bs;
		if (nblocks > max_blocks)
			nblocks = max_blocks;
		uint64_t xfer = nblocks * (uint64_t)bs;
		if (!p->read_fn(p->read_ctx, p->first_lba + rel_lba, xfer, degas_gpt_io_buf))
			return 0;
		uint64_t take = xfer - skip;
		if (take > len)
			take = len;
		memcpy(dst, degas_gpt_io_buf + skip, (size_t)take);
		dst += take;
		off += take;
		len -= take;
	}
	return 1;
}

static void
degas_gpt_reset(void)
{
	degas_gpt_count_val = 0;
	memset(degas_gpt_parts, 0, sizeof(degas_gpt_parts));
}

/* Parse primary GPT from a block device (strictly read-only). Returns number of added partitions. */
static unsigned
degas_gpt_scan_device(degas_blk_read_fn read_fn, void *read_ctx, uint32_t bs, uint64_t last_lba)
{
	if (read_fn == NULL || (bs != 512u && bs != 4096u) || last_lba < 8ULL)
		return 0;
	if (!read_fn(read_ctx, 1ULL, bs, degas_gpt_io_buf))
		return 0;
	if (memcmp(degas_gpt_io_buf, "EFI PART", 8) != 0)
		return 0;

	uint32_t hdr_size = fs_le32(degas_gpt_io_buf + 12);
	uint32_t hdr_crc = fs_le32(degas_gpt_io_buf + 16);
	if (hdr_size < 92u || hdr_size > bs)
		return 0;

	/* Verify header CRC32 */
	uint8_t hdr_copy[128];
	uint32_t crc_len = hdr_size <= sizeof(hdr_copy) ? hdr_size : (uint32_t)sizeof(hdr_copy);
	if (hdr_size > sizeof(hdr_copy)) {
		uint8_t saved[4];
		memcpy(saved, degas_gpt_io_buf + 16, 4);
		memset(degas_gpt_io_buf + 16, 0, 4);
		uint32_t calc = degas_gpt_crc32(degas_gpt_io_buf, hdr_size);
		memcpy(degas_gpt_io_buf + 16, saved, 4);
		if (calc != hdr_crc)
			return 0;
	} else {
		memcpy(hdr_copy, degas_gpt_io_buf, crc_len);
		memset(hdr_copy + 16, 0, 4);
		if (degas_gpt_crc32(hdr_copy, hdr_size) != hdr_crc)
			return 0;
	}

	uint64_t ent_lba = fs_le64(degas_gpt_io_buf + 72);
	uint32_t ent_cnt = fs_le32(degas_gpt_io_buf + 80);
	uint32_t ent_sz  = fs_le32(degas_gpt_io_buf + 84);
	uint32_t ent_crc = fs_le32(degas_gpt_io_buf + 88);

	if (ent_sz < 128u || ent_sz > 512u || ent_cnt == 0 || ent_cnt > 256u)
		return 0;
	uint64_t arr_bytes = (uint64_t)ent_cnt * (uint64_t)ent_sz;
	uint64_t read_bytes = (arr_bytes + bs - 1ULL) & ~((uint64_t)bs - 1ULL);
	if (read_bytes > DEGAS_GPT_BUF_SIZE)
		return 0;
	if (!read_fn(read_ctx, ent_lba, read_bytes, degas_gpt_io_buf))
		return 0;
	if (degas_gpt_crc32(degas_gpt_io_buf, (uint32_t)arr_bytes) != ent_crc)
		return 0;

	unsigned added = 0;
	for (uint32_t i = 0; i < ent_cnt && degas_gpt_count_val < DEGAS_GPT_MAX_PARTS; i++) {
		const uint8_t *e = degas_gpt_io_buf + (uint64_t)i * ent_sz;
		int zero = 1;
		for (unsigned k = 0; k < 16; k++) {
			if (e[k] != 0) { zero = 0; break; }
		}
		if (zero)
			continue;
		uint64_t first = fs_le64(e + 32);
		uint64_t last  = fs_le64(e + 40);
		uint64_t attrs = fs_le64(e + 48);
		if (last < first || last > last_lba)
			continue;

		struct degas_gpt_part *dst = &degas_gpt_parts[degas_gpt_count_val];
		memset(dst, 0, sizeof(*dst));
		unsigned n = 0;
		for (unsigned c = 0; c < 36 && n + 1 < sizeof(dst->name); c++) {
			uint16_t ch = fs_le16(e + 56 + 2u * c);
			if (ch == 0)
				break;
			dst->name[n++] = (ch < 128u) ? (char)ch : '?';
		}
		dst->name[n] = 0;
		if (n == 0)
			continue;
		dst->first_lba = first;
		dst->last_lba = last;
		dst->attrs = attrs;
		dst->block_size = bs;
		dst->read_fn = read_fn;
		dst->read_ctx = read_ctx;
		degas_gpt_count_val++;
		added++;
	}
	return added;
}

#ifndef DEGAS_FS_HOST_TEST
static int
degas_efi_bio_read_cb(void *ctx, uint64_t lba, uint64_t bytes, void *buf)
{
	efi_block_io *bio = (efi_block_io *)ctx;
	if (bio == NULL || bio->media == NULL || bio->read_blocks == NULL)
		return 0;
	return !EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, lba, bytes, buf));
}

static unsigned
degas_gpt_scan_efi(void)
{
	static const efi_guid bio_guid = EFI_BLOCK_IO_GUID;
	efi_handle *handles = NULL;
	uint64_t count = 0;

	degas_gpt_reset();
	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &bio_guid, NULL, &count, &handles)) || handles == NULL)
		return 0;
	for (uint64_t i = 0; i < count; i++) {
		efi_block_io *bio = NULL;
		if (EFI_ERROR(BS->handle_protocol(handles[i], &bio_guid, (void **)&bio)) ||
		    bio == NULL || bio->media == NULL || bio->read_blocks == NULL)
			continue;
		efi_block_media *m = bio->media;
		if (!m->present || m->logical)
			continue;
		if (m->block_size != 512u && m->block_size != 4096u)
			continue;
		if (degas_gpt_scan_device(degas_efi_bio_read_cb, bio, m->block_size, m->last_block) > 0) {
			break;
		}
	}
	BS->free_pool(handles);
	return degas_gpt_count_val;
}
#endif

static unsigned
degas_gpt_count(void)
{
	return degas_gpt_count_val;
}

static const struct degas_gpt_part *
degas_gpt_at(unsigned idx)
{
	return idx < degas_gpt_count_val ? &degas_gpt_parts[idx] : NULL;
}

static const struct degas_gpt_part *
degas_gpt_find(const char *name)
{
	for (unsigned i = 0; i < degas_gpt_count_val; i++) {
		if (degas_gpt_streq_ci(degas_gpt_parts[i].name, name))
			return &degas_gpt_parts[i];
	}
	return NULL;
}

static int
degas_gpt_open(const char *name, struct vol *out)
{
	const struct degas_gpt_part *p = degas_gpt_find(name);
	if (p == NULL)
		return 0;
	out->read = degas_gpt_part_read;
	out->ctx = (void *)p;
	out->size = (p->last_lba - p->first_lba + 1ULL) * (uint64_t)p->block_size;
	return 1;
}

/* Open a GPT partition directly OR a logical partition inside Android super (with dual-boot _b -> _a fallback). */
static int
degas_vol_open(const char *name, const char *slot, struct super_part *sp_storage, struct vol *out, char *resolved_name, unsigned resolved_cap)
{
	char cand[44];
	if (degas_gpt_open(name, out)) {
		if (resolved_name && resolved_cap) {
			unsigned n = 0;
			while (name[n] && n + 1 < resolved_cap) { resolved_name[n] = name[n]; n++; }
			resolved_name[n] = 0;
		}
		return 1;
	}
	if (slot && slot[0] && !super_has_slot_suffix(name)) {
		super_make_name(cand, name, slot);
		if (degas_gpt_open(cand, out)) {
			if (resolved_name && resolved_cap) {
				unsigned n = 0;
				while (cand[n] && n + 1 < resolved_cap) { resolved_name[n] = cand[n]; n++; }
				resolved_name[n] = 0;
			}
			return 1;
		}
	}
	struct vol super;
	if (sp_storage != NULL && degas_gpt_open("super", &super) && super_is(&super)) {
		if (super_find(&super, name, slot, degas_gpt_open, degas_super_meta_buf,
		    sizeof(degas_super_meta_buf), sp_storage) == FS_OK && sp_storage->vol.size > 0) {
			*out = sp_storage->vol;
			if (resolved_name && resolved_cap) {
				unsigned n = 0;
				while (sp_storage->name[n] && n + 1 < resolved_cap) {
					resolved_name[n] = sp_storage->name[n];
					n++;
				}
				resolved_name[n] = 0;
			}
			return 1;
		}
	}
	return 0;
}

static const char *
degas_detect_slot(const char *cmdline)
{
	struct vol misc;
	const struct degas_gpt_part *ba = degas_gpt_find("boot_a");
	const struct degas_gpt_part *bb = degas_gpt_find("boot_b");
	int has_slots = (ba != NULL || bb != NULL);
	int has_misc = degas_gpt_open("misc", &misc);
	return slot_pick(has_slots, cmdline, has_misc ? &misc : NULL,
	    ba ? ba->attrs : 0ULL, bb ? bb->attrs : 0ULL);
}

#endif /* DEGAS_GPT_H */
