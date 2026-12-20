/* Part of the loader (included by loader.c, or by tests/fs on a computer): exFAT, read only. */
/*
 * exFAT is what an SD card or a USB stick past 32 GB comes formatted as, and what a phone formats one as: a place a
 * user may put firmware, an image or a kernel for the phone to find. Microsoft's specification (2019, public):
 *
 *   sector 0      the boot sector ("EXFAT   " at 3): where the FAT and the cluster heap are, how big a sector and
 *                 a cluster are (as powers of two), the root directory's first cluster
 *   the FAT       a 32-bit entry per cluster: the next one of its file, or the end. A file whose clusters are in
 *                 one run says so ("NoFatChain") and has no entries there at all.
 *   the heap      cluster 2 on
 *
 * A directory is 32-byte entries in sets: a File entry (0x85: attributes, how many entries follow), a Stream
 * extension (0xC0: the first cluster, the length, how much of it is written, whether it has a FAT chain), then File
 * Name entries (0xC1: 15 UTF-16 characters each). An entry whose high bit is clear is unused; type 0 ends it.
 */
#define EXFAT_FILE              0x85
#define EXFAT_STREAM            0xc0
#define EXFAT_NAME              0xc1

FS_API int
exfat_probe(struct fs *fs)
{
	uint8_t b[512];

	if (!fs_get(fs, 0, 512, b) || memcmp(b + 3, "EXFAT   ", 8) != 0 || b[510] != 0x55 || b[511] != 0xaa)
		return 0;
	unsigned sector_bits = b[108], cluster_bits = b[109];
	if (sector_bits < 9 || sector_bits > 12 || sector_bits + cluster_bits > 25)
		return 0;
	fs->u.exfat.cluster_bits = sector_bits + cluster_bits;
	fs->u.exfat.fat_at = (uint64_t)fs_le32(b + 80) << sector_bits;
	fs->u.exfat.heap_at = (uint64_t)fs_le32(b + 88) << sector_bits;
	fs->u.exfat.clusters = fs_le32(b + 92);
	fs->u.exfat.root_cluster = fs_le32(b + 96);
	fs->kind = FS_EXFAT;
	return 1;
}

/* the cluster after C in the FAT: 0 at the end */
FS_API uint32_t
exfat_next(struct fs *fs, uint32_t c)
{
	uint8_t b[4];

	if (c < 2 || c >= fs->u.exfat.clusters + 2 || !fs_get(fs, fs->u.exfat.fat_at + 4ull * c, 4, b))
		return 0;
	uint32_t v = fs_le32(b);
	return v >= 2 && v < 0xfffffff7u ? v : 0;
}

/* LEN bytes at OFF of NODE into BUF: how many, or an FS_ error. Past its written part a file reads as zeros. */
FS_API int64_t
exfat_read(struct fs *fs, const struct fs_node *node, uint64_t off, uint64_t len, uint8_t *buf)
{
	uint32_t bits = fs->u.exfat.cluster_bits;
	uint64_t size = 1ull << bits, done = 0, end = node->size;

	if (node->type == FS_DIR && node->size == 0)
		end = ~0ull;            /* the root: as long as its chain */
	if (off >= end)
		return 0;
	if (len > end - off)
		len = end - off;
	while (done < len) {
		uint64_t at = off + done, n;
		if (node->type != FS_DIR && at >= node->at) {   /* past what was written */
			n = len - done;
			memset(buf + done, 0, n);
			done += n;
			break;
		}
		uint32_t c = (uint32_t)node->id;
		uint64_t run;
		if (node->flags & 1) {          /* one run of clusters: no FAT to read */
			c += (uint32_t)(at >> bits);
			run = (uint64_t)((uint32_t)node->id + ((node->size + size - 1) >> bits) - c) << bits;
		} else {
			for (uint64_t skip = at >> bits; skip && c; skip--)
				c = exfat_next(fs, c);
			if (c < 2)
				break;
			run = size;
			for (uint32_t d = c, e; (e = exfat_next(fs, d)) == d + 1 && run < (1u << 22); d = e)
				run += size;
		}
		run -= at & (size - 1);
		n = run < len - done ? run : len - done;
		if (node->type != FS_DIR && at + n > node->at)
			n = node->at - at;
		if (!fs_get(fs, fs->u.exfat.heap_at + ((uint64_t)(c - 2) << bits) + (at & (size - 1)), n, buf + done))
			return FS_IO;
		done += n;
	}
	return (int64_t)done;
}

/* Each entry set of the directory DIR: its name (UTF-8), and a node with its cluster, length and kind */
FS_API int
exfat_list(struct fs *fs, const struct fs_node *dir, fs_list_fn fn, void *arg)
{
	uint8_t e[32];
	char name[FS_NAME_MAX];

	for (uint64_t at = 0;; at += 32) {
		int64_t r = exfat_read(fs, dir, at, 32, e);
		if (r != 32)
			return r < 0 ? (int)r : FS_OK;
		if (e[0] == 0)
			return FS_OK;
		if (e[0] != EXFAT_FILE)
			continue;
		/* a File entry: its secondaries follow, a stream extension first, then the name's parts */
		unsigned follow = e[1], attributes = fs_le16(e + 4), length = 0, n = 0, bytes = 0;
		struct fs_node node;
		memset(&node, 0, sizeof(node));
		node.type = (attributes & 0x10) ? FS_DIR : FS_FILE;
		node.loaded = 1;
		name[0] = 0;
		for (unsigned k = 0; k < follow; k++) {
			at += 32;
			if (exfat_read(fs, dir, at, 32, e) != 32)
				return FS_IO;
			if (e[0] == EXFAT_STREAM) {
				node.flags = (e[1] & 2) ? 1 : 0;
				length = e[3];          /* the name's characters */
				node.at = fs_le64(e + 8);       /* the bytes written */
				node.id = fs_le32(e + 20);
				node.size = fs_le64(e + 24);
			} else if (e[0] == EXFAT_NAME && n < length) {
				unsigned take = length - n < 15 ? length - n : 15;
				fs_utf16_name(e + 2, take, name, sizeof(name), &bytes);
				n += take;
			}
		}
		if (node.type == FS_DIR)
			node.at = node.size;
		if (fn(arg, name, &node))
			return FS_OK;
	}
}
