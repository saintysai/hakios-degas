/* Part of the loader (included by loader.c, or by tests/fs on a computer): FAT12, FAT16 and FAT32, read only. */
/*
 * Qualcomm keeps its radios' and DSPs' firmware in FAT partitions: modem (NON-HLOS.bin: the Wi-Fi's wpss and the
 * modem's images, under image/), bluetooth (BTFM.bin), dsp; an SD card is FAT32 below 32 GB. The layout:
 *
 *   sector 0     the boot sector: bytes per sector, sectors per cluster, the reserved sectors, the FATs and their
 *                size, the root directory's entries (FAT12 and 16) or its first cluster (FAT32)
 *   the FATs     one entry per cluster: the next cluster of its file (12, 16 or 28 bits), or the end
 *   the root     FAT12 and 16: a fixed place after the FATs; FAT32: a directory like any other
 *   the data     cluster 2 on, the files' and the directories' clusters
 *
 * Which FAT it is goes by how many clusters it has (fewer than 4085: FAT12; 65525: FAT16), as Microsoft's
 * specification says, not by the name in the boot sector. A directory is 32-byte entries: an 8.3 name, its
 * attributes, its first cluster and size; a long name is in the entries just before, 13 UTF-16 characters each,
 * last part first. A partition that holds an MBR before its FAT (some phones' bluetooth.img) is read from its
 * first partition's start.
 */
#define FSFAT_ATTR_DIR          0x10
#define FSFAT_ATTR_VOLUME       0x08
#define FSFAT_ATTR_LFN          0x0f

/* a boot sector at BASE: its numbers into fs.u.fat; 0 if it is none */
FS_API int
fsfat_boot(struct fs *fs, uint64_t base)
{
	uint8_t b[512];

	if (!fs_get(fs, base, 512, b) || b[510] != 0x55 || b[511] != 0xaa)
		return 0;
	uint32_t sector = fs_le16(b + 11), per = b[13], reserved = fs_le16(b + 14), fats = b[16];
	uint32_t roots = fs_le16(b + 17), total = fs_le16(b + 19) ? fs_le16(b + 19) : fs_le32(b + 32);
	uint32_t fat_size = fs_le16(b + 22) ? fs_le16(b + 22) : fs_le32(b + 36);
	/* what a boot sector must have: a sector of 512 to 4096 bytes, clusters a power of two of them, FATs */
	if (sector < 512 || sector > 4096 || (sector & (sector - 1)) || per == 0 || (per & (per - 1)) ||
	    reserved == 0 || fats == 0 || fats > 4 || fat_size == 0 || total == 0)
		return 0;
	uint32_t root_sectors = (roots * 32 + sector - 1) / sector;
	uint64_t data = reserved + (uint64_t)fats * fat_size + root_sectors;
	if (data >= total)
		return 0;
	uint32_t clusters = (uint32_t)((total - data) / per);
	fs->u.fat.base = base;
	fs->u.fat.bits = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
	fs->u.fat.sector = sector;
	fs->u.fat.cluster = sector * per;
	fs->u.fat.fat_at = base + (uint64_t)reserved * sector;
	fs->u.fat.root_at = base + ((uint64_t)reserved + (uint64_t)fats * fat_size) * sector;
	fs->u.fat.data_at = base + data * sector;
	fs->u.fat.root_entries = roots;
	fs->u.fat.root_cluster = fs->u.fat.bits == 32 ? fs_le32(b + 44) : 0;
	fs->u.fat.clusters = clusters;
	return 1;
}

FS_API int
fsfat_probe(struct fs *fs)
{
	uint8_t b[512];

	if (fsfat_boot(fs, 0)) {
		fs->kind = FS_FAT;
		return 1;
	}
	/* an MBR: its first partition of a FAT type (1, 4, 6, 0xb, 0xc, 0xe) */
	if (!fs_get(fs, 0, 512, b) || b[510] != 0x55 || b[511] != 0xaa)
		return 0;
	for (unsigned i = 0; i < 4; i++) {
		const uint8_t *e = b + 446 + 16 * i;
		unsigned type = e[4];
		if (type == 1 || type == 4 || type == 6 || type == 0xb || type == 0xc || type == 0xe) {
			if (fsfat_boot(fs, (uint64_t)fs_le32(e + 8) * 512)) {
				fs->kind = FS_FAT;
				return 1;
			}
		}
	}
	return 0;
}

/* the cluster after C in its chain: 0 at the end (or a bad one) */
FS_API uint32_t
fsfat_next(struct fs *fs, uint32_t c)
{
	uint8_t b[4];

	if (c < 2 || c >= fs->u.fat.clusters + 2)
		return 0;
	switch (fs->u.fat.bits) {
	case 12: {      /* a cluster and a half each: two clusters in three bytes */
		if (!fs_get(fs, fs->u.fat.fat_at + c + c / 2, 2, b))
			return 0;
		uint32_t v = fs_le16(b);
		v = c & 1 ? v >> 4 : v & 0xfff;
		return v >= 2 && v < 0xff7 ? v : 0;
	}
	case 16:
		if (!fs_get(fs, fs->u.fat.fat_at + 2ull * c, 2, b))
			return 0;
		return fs_le16(b) >= 2 && fs_le16(b) < 0xfff7 ? fs_le16(b) : 0;
	default: {
		if (!fs_get(fs, fs->u.fat.fat_at + 4ull * c, 4, b))
			return 0;
		uint32_t v = fs_le32(b) & 0x0fffffff;
		return v >= 2 && v < 0x0ffffff7 ? v : 0;
	}
	}
}

/* the volume's byte of byte OFF of the chain from FIRST (0 past its end); RUN: how many bytes on are in one piece */
FS_API uint64_t
fsfat_byte(struct fs *fs, uint32_t first, uint64_t off, uint64_t *run)
{
	uint32_t size = fs->u.fat.cluster, c = first;

	for (uint64_t skip = off / size; skip && c; skip--)
		c = fsfat_next(fs, c);
	if (c < 2)
		return 0;
	/* the clusters that follow one another on the volume: one read for all of them */
	uint64_t n = size - off % size;
	for (uint32_t d = c, e; (e = fsfat_next(fs, d)) == d + 1 && n < (1u << 22); d = e)
		n += size;
	*run = n;
	return fs->u.fat.data_at + (uint64_t)(c - 2) * size + off % size;
}

/* LEN bytes at OFF of NODE into BUF: how many, or an FS_ error */
FS_API int64_t
fsfat_read(struct fs *fs, const struct fs_node *node, uint64_t off, uint64_t len, uint8_t *buf)
{
	uint64_t done = 0;

	if (node->type == FS_DIR && node->id == 0) {    /* FAT12's and 16's root: in its own place */
		uint64_t size = (uint64_t)fs->u.fat.root_entries * 32;
		if (off >= size)
			return 0;
		if (len > size - off)
			len = size - off;
		return fs_get(fs, fs->u.fat.root_at + off, len, buf) ? (int64_t)len : FS_IO;
	}
	if (node->type != FS_DIR) {
		if (off >= node->size)
			return 0;
		if (len > node->size - off)
			len = node->size - off;
	}
	/* (a long file's chain is walked from its start for each piece: firmware files are some MB, the walk is short) */
	while (done < len) {
		uint64_t run, at = fsfat_byte(fs, (uint32_t)node->id, off + done, &run);
		if (at == 0)
			break;
		uint64_t n = run < len - done ? run : len - done;
		if (!fs_get(fs, at, n, buf + done))
			return FS_IO;
		done += n;
	}
	return (int64_t)done;
}

/* the short name's checksum, which each of its long name's entries carries */
FS_API uint8_t
fsfat_sum(const uint8_t *e)
{
	uint8_t s = 0;
	for (unsigned i = 0; i < 11; i++)
		s = (uint8_t)(((s & 1) << 7) + (s >> 1) + e[i]);
	return s;
}

/* Each entry of the directory DIR: its long name if it has one, else its 8.3 one (in the case it was given) */
FS_API int
fsfat_list(struct fs *fs, const struct fs_node *dir, fs_list_fn fn, void *arg)
{
	uint8_t parts[20][26];          /* a long name's parts, up to 20 of 13 characters: 260 */
	unsigned have = 0, sum = 0;

	for (uint64_t at = 0;; at += 32) {
		uint8_t e[32];
		int64_t r = fsfat_read(fs, dir, at, 32, e);
		if (r != 32)
			return r < 0 ? (int)r : FS_OK;
		if (e[0] == 0)
			return FS_OK;           /* the end of the directory */
		if (e[0] == 0xe5) {             /* a deleted entry */
			have = 0;
			continue;
		}
		if (e[11] == FSFAT_ATTR_LFN) {  /* a part of a long name: 5, 6 and 2 characters at 1, 14 and 28 */
			unsigned seq = e[0] & 0x1f;
			if (seq == 0 || seq > 20) {
				have = 0;
				continue;
			}
			if (e[0] & 0x40) {
				have = seq;
				sum = e[13];
			}
			memcpy(parts[seq - 1], e + 1, 10);
			memcpy(parts[seq - 1] + 10, e + 14, 12);
			memcpy(parts[seq - 1] + 22, e + 28, 4);
			continue;
		}
		if (e[11] & FSFAT_ATTR_VOLUME) {
			have = 0;
			continue;
		}

		char name[FS_NAME_MAX];
		unsigned n = 0;
		if (have && sum == fsfat_sum(e)) {      /* the long name's parts in order, as one UTF-16 string */
			uint8_t flat[20 * 26];
			for (unsigned p = 0; p < have; p++)
				memcpy(flat + 26 * p, parts[p], 26);
			fs_utf16_name(flat, have * 13, name, sizeof(name), &n);
		} else {                /* 8.3: the base, a dot, the extension; byte 12 says which is lower case */
			for (unsigned i = 0; i < 8 && e[i] != ' '; i++) {
				int c = i == 0 && e[0] == 5 ? 0xe5 : e[i];
				name[n++] = (char)((e[12] & 0x08) ? fs_lower(c) : c);
			}
			if (e[8] != ' ')
				name[n++] = '.';
			for (unsigned i = 8; i < 11 && e[i] != ' '; i++)
				name[n++] = (char)((e[12] & 0x10) ? fs_lower(e[i]) : e[i]);
			name[n] = 0;
		}
		have = 0;
		if ((n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.'))
			continue;
		struct fs_node node;
		memset(&node, 0, sizeof(node));
		node.id = (uint64_t)fs_le16(e + 20) << 16 | fs_le16(e + 26);
		node.type = (e[11] & FSFAT_ATTR_DIR) ? FS_DIR : FS_FILE;
		node.size = node.type == FS_DIR ? 0 : fs_le32(e + 28);
		node.loaded = 1;
		if (fn(arg, name, &node))
			return FS_OK;
	}
}
