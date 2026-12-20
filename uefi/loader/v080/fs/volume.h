/* Part of the loader (included by loader.c, or by tests/fs on a computer): Android's file systems, read only. */
/*
 * Every phone keeps what Darwin's drivers need (the touch panel's firmware, the GPU's, the radio's, the audio DSP's)
 * where Android finds it, and the places differ from maker to maker and from year to year:
 *
 *   super.c   Android's dynamic partitions (Android 10 and later): vendor, odm, system inside "super", by the
 *             lp_metadata at its start; a retrofit phone's super spread over system_a and system_b too
 *   slot.c    which slot the phone runs, _a or _b: Android's command line, the GPT attributes Qualcomm's
 *             bootloader keeps, or misc's boot control block (Pixel, MediaTek, the AOSP HAL); "" without slots
 *   ext4.c    ext2, ext3 and ext4: extents and the old block maps, hashed directories, symlinks, inline files
 *   erofs.c   EROFS (most vendor and odm images since Android 13): plain, inline, chunked and LZ4 compressed
 *             files, the full and the compact indexes, big pclusters, a tail packed after the inode
 *   lz4.c     the LZ4 block format EROFS stores its files in
 *   fsfat.c   FAT12, FAT16 and FAT32 with long names: Qualcomm's modem, Bluetooth and DSP partitions, an SD card
 *   exfat.c   exFAT: an SD card or a USB stick bigger than 32 GB
 *   volume.c  one door for all of them: what is on a volume, a path looked up, a directory listed, a file read
 *
 * Nothing here writes. A volume is a function that reads bytes (struct vol): the loader gives one over the
 * storage's block I/O, a test on a computer gives one over a file, super.c gives one over a logical partition's
 * extents. Nothing here allocates either: struct fs carries all its state, and a work area the caller gives is
 * where EROFS decompresses.
 *
 * The files are included in this order: volume.h, lz4.c, super.c, slot.c, ext4.c, erofs.c, fsfat.c, exfat.c,
 * volume.c. They need uint8_t and the rest, size_t, memcpy and memset, and nothing else.
 */
#ifndef VOLUME_H
#define VOLUME_H

#define FS_API static __attribute__((unused))

/* A volume: LEN bytes at byte OFF read into BUF; 1 if they were */
struct vol {
	int (*read)(void *ctx, uint64_t off, uint64_t len, void *buf);
	void *ctx;
	uint64_t size;          /* bytes */
};

/* What a file system says when something cannot be done */
enum {
	FS_OK = 0,
	FS_NOT_FOUND = -1,      /* no such file */
	FS_BAD = -2,            /* the volume is not what it says it is */
	FS_UNSUPPORTED = -3,    /* a feature this reader does not have (named by fs.why) */
	FS_ELSEWHERE = -4,      /* a symlink out of this volume: its target is in fs.elsewhere */
	FS_IO = -5,             /* the volume could not be read */
};

enum { FS_NONE, FS_EXT4, FS_EROFS, FS_FAT, FS_EXFAT };
enum { FS_FILE = 1, FS_DIR = 2, FS_LINK = 3, FS_OTHER = 4 };

#define FS_NAME_MAX     256     /* a name's bytes in UTF-8, with its 0 */
#define FS_PATH_MAX     256

/* A file or a directory, as its file system knows it */
struct fs_node {
	uint64_t id;            /* ext4: the inode; EROFS: the nid; FAT and exFAT: the first cluster */
	uint64_t size;          /* bytes (FAT, exFAT: a directory's are its clusters') */
	uint8_t type;           /* FS_FILE, FS_DIR, FS_LINK */
	uint8_t loaded;         /* 0: a listing gave only the id and the type; fs_load reads the rest */
	uint8_t flags;          /* exFAT: 1, the clusters are in one run (no FAT chain) */
	uint8_t layout;         /* EROFS: the data layout */
	uint32_t extra;         /* EROFS: the inode's and its xattrs' bytes; ext4: the inode's flags */
	uint64_t at;            /* EROFS: the inode's byte; exFAT: the bytes holding data (the rest reads as 0) */
	uint8_t meta[64];       /* ext4: the inode's i_block (60 bytes); EROFS: its i_u and chunk format */
};

/* One mounted volume */
struct fs {
	int kind;               /* FS_EXT4 ... */
	struct vol vol;
	const char *why;        /* the last FS_UNSUPPORTED or FS_BAD, in words */
	const char *mount_at;   /* where Android mounts it ("/vendor"): a symlink there stays on this volume */
	char elsewhere[FS_PATH_MAX];    /* FS_ELSEWHERE: the absolute path a symlink points to */
	uint8_t *work;          /* the caller's: where EROFS decompresses (twice its biggest pcluster; 2 MB is plenty) */
	uint64_t work_size;
	struct {                /* the last pages read, for the small reads a file system's tables take */
		uint64_t at[4];
		uint8_t page[4][4096];
		unsigned next;
	} cache;
	union {
		struct {
			uint32_t block, inode_size, inodes_per_group, desc_size;
			uint64_t desc_at;       /* the group descriptors' byte */
			uint32_t incompat;
		} ext4;
		struct {
			uint32_t blkbits, meta_blk, incompat;
			uint64_t root;
			uint64_t la, llen;      /* the extent last decompressed into work, of the file at node */
			uint64_t node;
		} erofs;
		struct {
			uint64_t base;          /* the volume's first byte (an MBR may put it further in) */
			uint32_t bits;          /* 12, 16, 32 */
			uint32_t sector, cluster;       /* bytes */
			uint64_t fat_at, root_at, data_at;
			uint32_t root_entries, root_cluster, clusters;
		} fat;
		struct {
			uint32_t cluster_bits;
			uint64_t fat_at, heap_at;
			uint32_t clusters, root_cluster;
		} exfat;
	} u;
};

/* A directory's entry, as fs_list gives it: return nonzero from the callback to stop */
typedef int (*fs_list_fn)(void *arg, const char *name, struct fs_node *node);

FS_API uint16_t fs_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
FS_API uint32_t fs_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
FS_API uint64_t fs_le64(const uint8_t *p) { return fs_le32(p) | (uint64_t)fs_le32(p + 4) << 32; }

/* LEN bytes at OFF of the volume: a small read (in one page) from the cache, a big one straight through */
FS_API int
fs_get(struct fs *fs, uint64_t off, uint64_t len, void *buf)
{
	uint64_t page = off & ~4095ull;

	if (len == 0)
		return 1;
	if (off >= fs->vol.size || len > fs->vol.size - off)
		return 0;
	if (off + len > page + 4096)
		return fs->vol.read(fs->vol.ctx, off, len, buf);
	for (unsigned i = 0; i < 4; i++) {
		if (fs->cache.at[i] == page + 1) {      /* (+1: 0 is "empty") */
			memcpy(buf, fs->cache.page[i] + (off - page), len);
			return 1;
		}
	}
	unsigned i = fs->cache.next++ & 3;
	uint64_t n = fs->vol.size - page < 4096 ? fs->vol.size - page : 4096;
	fs->cache.at[i] = 0;
	if (!fs->vol.read(fs->vol.ctx, page, n, fs->cache.page[i]))
		return 0;
	fs->cache.at[i] = page + 1;
	memcpy(buf, fs->cache.page[i] + (off - page), len);
	return 1;
}

/* A UTF-16 character (and its pair) as UTF-8 at OUT, which has ROOM bytes: how many it took (0: no room) */
FS_API unsigned
fs_utf8(uint32_t c, char *out, unsigned room)
{
	if (c < 0x80 && room >= 1) {
		out[0] = (char)c;
		return 1;
	}
	if (c < 0x800 && room >= 2) {
		out[0] = (char)(0xc0 | c >> 6);
		out[1] = (char)(0x80 | (c & 63));
		return 2;
	}
	if (c < 0x10000 && room >= 3) {
		out[0] = (char)(0xe0 | c >> 12);
		out[1] = (char)(0x80 | (c >> 6 & 63));
		out[2] = (char)(0x80 | (c & 63));
		return 3;
	}
	if (room >= 4) {
		out[0] = (char)(0xf0 | c >> 18);
		out[1] = (char)(0x80 | (c >> 12 & 63));
		out[2] = (char)(0x80 | (c >> 6 & 63));
		out[3] = (char)(0x80 | (c & 63));
		return 4;
	}
	return 0;
}

/* UTF-16 names (FAT's long names, exFAT's) as UTF-8: N units at P (little endian), a 0 ends them early */
FS_API void
fs_utf16_name(const uint8_t *p, unsigned n, char *out, unsigned room, unsigned *len)
{
	for (unsigned i = 0; i < n; i++) {
		uint32_t c = fs_le16(p + 2 * i);
		if (c == 0 || c == 0xffff)
			break;
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n) {
			uint32_t d = fs_le16(p + 2 * i + 2);
			if (d >= 0xdc00 && d < 0xe000) {
				c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00);
				i++;
			}
		}
		unsigned k = fs_utf8(c, out + *len, room - 1 - *len);
		if (k == 0)
			break;
		*len += k;
	}
	out[*len] = 0;
}

FS_API int
fs_lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* A name against a pattern: * any run, ? any one character; CASE: any case of an ASCII letter matches */
FS_API int
fs_match(const char *pattern, const char *name, int any_case)
{
	const char *star = 0, *after = 0;

	while (*name) {
		if (*pattern == '*') {
			star = ++pattern;
			after = name;
		} else if (*pattern == '?' || (any_case ? fs_lower(*pattern) == fs_lower(*name) : *pattern == *name)) {
			pattern++;
			name++;
		} else if (star) {
			pattern = star;
			name = ++after;
		} else {
			return 0;
		}
	}
	while (*pattern == '*')
		pattern++;
	return *pattern == 0;
}

#endif
