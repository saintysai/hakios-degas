/* Part of the loader (included by loader.c, or by tests/fs on a computer): EROFS, read only, LZ4 too. */
/*
 * Since Android 13 most phones make their vendor, odm, system and product EROFS (the Pixel 6 and later, Xiaomi on
 * HyperOS, Samsung's latest), a read-only file system made to be small: its files are LZ4 blocks. The layout
 * (the kernel's fs/erofs/erofs_fs.h):
 *
 *   1024        the superblock (magic 0xE0F5E1E2): the block size, where the inodes start, the root's nid
 *   an inode    at the inodes' start plus nid * 32: 32 bytes (compact) or 64 (extended), its xattrs after it,
 *               then, by its data layout:
 *     0 plain     the data in blocks one after another from raw_blkaddr
 *     2 inline    the same, but the last block's part right after the inode (a small file is all inline)
 *     4 chunked   the file in chunks, each a block address in a table after the inode (-1: a hole)
 *     1 compressed, an index per logical cluster (lcluster, the block size or more) after the inode: 8 bytes
 *     3 compressed, the same packed: 4 bytes or 2 for each (compact indexes)
 *   a directory blocks of entries (nid, where its name starts, type), the names after them
 *
 * A compressed file is extents: an extent starts in its "head" lcluster (at clusterofs in it) and goes on to the
 * next head; its data is one pcluster (one block, or several: big pclusters), LZ4 (or stored as it is: "plain",
 * maybe rotated within its block, "interlaced"), and the last one may be packed after the indexes (ztailpacking).
 * An extent is decompressed whole into the caller's work area, and kept there for the next read of the same file.
 *
 * What a phone's EROFS may have and this does not read: LZMA, DEFLATE and Zstandard (Android's images are LZ4 and
 * LZ4HC, both LZ4 to read), fragments (the tails of many files in one packed inode: mkfs.erofs -Efragments), more
 * than one device, the 48-bit layout. Each is said through fs.why.
 */
#define EROFS_MAGIC             0xe0f5e1e2u
#define EROFS_ZERO_PADDING      0x01
#define EROFS_DEVICE_TABLE      0x08
#define EROFS_FRAGMENTS         0x20
#define EROFS_48BIT             0x80

#define EROFS_PLAIN             0
#define EROFS_COMPRESSED_FULL   1
#define EROFS_INLINE            2
#define EROFS_COMPRESSED_COMPACT 3
#define EROFS_CHUNKED           4

/* the compressed file's indexes: the advice bits in its map header, and the types of lclusters */
#define Z_COMPACT_2B            0x0001
#define Z_BIG_PCLUSTER_1        0x0002
#define Z_BIG_PCLUSTER_2        0x0004
#define Z_INLINE_PCLUSTER       0x0008
#define Z_INTERLACED            0x0010
#define Z_FRAGMENT              0x0020
#define Z_PLAIN                 0
#define Z_HEAD1                 1
#define Z_NONHEAD               2
#define Z_HEAD2                 3
#define Z_CBLKCNT               (1u << 11)      /* in a nonhead's delta[0]: the pcluster's blocks */

FS_API int
erofs_probe(struct fs *fs)
{
	uint8_t sb[128];

	if (!fs_get(fs, 1024, sizeof(sb), sb) || fs_le32(sb) != EROFS_MAGIC)
		return 0;
	fs->u.erofs.blkbits = sb[12];
	fs->u.erofs.root = fs_le16(sb + 14);
	fs->u.erofs.meta_blk = fs_le32(sb + 40);
	fs->u.erofs.incompat = fs_le32(sb + 80);
	fs->u.erofs.node = ~0ull;
	if (fs->u.erofs.blkbits < 9 || fs->u.erofs.blkbits > 16)
		return 0;
	fs->kind = FS_EROFS;
	if (fs->u.erofs.incompat & EROFS_48BIT)
		fs->why = "EROFS's 48-bit layout";
	else if ((fs->u.erofs.incompat & EROFS_DEVICE_TABLE) && fs_le16(sb + 86))
		fs->why = "an EROFS of more than one device";
	return 1;
}

/* the inode NODE->id (a nid) into NODE: its type, size, layout, and where its data's tables are */
FS_API int
erofs_load(struct fs *fs, struct fs_node *node)
{
	uint8_t in[64];

	if (fs->u.erofs.incompat & EROFS_48BIT)
		return FS_UNSUPPORTED;
	uint64_t at = ((uint64_t)fs->u.erofs.meta_blk << fs->u.erofs.blkbits) + node->id * 32;
	if (!fs_get(fs, at, 32, in))
		return FS_IO;
	unsigned format = fs_le16(in), extended = format & 1, xattrs = fs_le16(in + 2), mode = fs_le16(in + 4);
	if (extended && !fs_get(fs, at, 64, in))
		return FS_IO;
	node->type = (mode & 0xf000) == 0x8000 ? FS_FILE : (mode & 0xf000) == 0x4000 ? FS_DIR :
		     (mode & 0xf000) == 0xa000 ? FS_LINK : FS_OTHER;
	node->size = extended ? fs_le64(in + 8) : fs_le32(in + 8);
	node->layout = (uint8_t)(format >> 1 & 7);
	node->extra = (extended ? 64 : 32) + (xattrs ? 12 + (xattrs - 1) * 4 : 0);
	node->at = at;
	memcpy(node->meta, in + 16, 4);         /* i_u: raw_blkaddr, or the chunk format */
	node->loaded = 1;
	if (node->layout > EROFS_CHUNKED)
		return FS_BAD;
	return FS_OK;
}

/* ---- the compressed layouts: the lcluster indexes ---- */

struct erofs_lcl {
	unsigned type;
	uint32_t clusterofs;
	uint32_t delta0;
	uint32_t cblks;         /* a nonhead's CBLKCNT: its pcluster's blocks */
	uint64_t pblk;          /* a head's pcluster block */
	uint64_t next_pack;     /* the byte after this index's pack (where a packed tail starts) */
};

struct erofs_z {
	uint64_t header;        /* the map header's byte */
	unsigned advise, algs, lbits;
	uint32_t tail_size;     /* ztailpacking: the packed tail pcluster's bytes */
	uint64_t total;         /* lclusters */
};

FS_API int
erofs_z_open(struct fs *fs, const struct fs_node *node, struct erofs_z *z)
{
	uint8_t h[8];

	z->header = (node->at + node->extra + 7) & ~7ull;
	if (!fs_get(fs, z->header, 8, h))
		return FS_IO;
	z->advise = fs_le16(h + 4);
	z->algs = h[6];
	z->lbits = fs->u.erofs.blkbits + (h[7] & 7);
	z->tail_size = fs_le16(h + 2);
	z->total = (node->size + (1ull << z->lbits) - 1) >> z->lbits;
	if ((h[7] & 0x80) || (z->advise & Z_FRAGMENT)) {
		fs->why = "an EROFS file in fragments (mkfs.erofs -Efragments)";
		return FS_UNSUPPORTED;
	}
	if (z->lbits > 14 && node->layout == EROFS_COMPRESSED_COMPACT) {
		fs->why = "compact EROFS indexes of lclusters past 16 KB";
		return FS_UNSUPPORTED;
	}
	return FS_OK;
}

/* a compact pack's lcluster I: its low bits and its type (the kernel's decode_compactedbits) */
FS_API uint32_t
erofs_bits(const uint8_t *in, unsigned lobits, unsigned pos, unsigned *type)
{
	uint32_t v = fs_le32(in + pos / 8) >> (pos & 7);
	*type = v >> lobits & 3;
	return v & ((1u << lobits) - 1);
}

/* lcluster LCN's index into M */
FS_API int
erofs_lcluster(struct fs *fs, const struct fs_node *node, const struct erofs_z *z, uint64_t lcn, struct erofs_lcl *m)
{
	memset(m, 0, sizeof(*m));
	if (lcn >= z->total)
		return FS_BAD;
	uint64_t ebase = z->header + 8;

	if (node->layout == EROFS_COMPRESSED_FULL) {
		/* 8 bytes each: advice (the type in its low bits), clusterofs, then a block or two deltas */
		uint8_t d[8];
		uint64_t pos = ebase + lcn * 8;
		if (!fs_get(fs, pos, 8, d))
			return FS_IO;
		m->next_pack = pos + 8;
		m->type = fs_le16(d) & 3;
		if (m->type == Z_NONHEAD) {
			m->clusterofs = 1u << z->lbits;
			m->delta0 = fs_le16(d + 4);
			if (m->delta0 & Z_CBLKCNT) {
				m->cblks = m->delta0 & ~Z_CBLKCNT;
				m->delta0 = 1;
			}
		} else {
			m->clusterofs = fs_le16(d + 2);
			m->pblk = fs_le32(d + 4);
		}
		return FS_OK;
	}

	/*
	 * compact: so many 4-byte indexes up to a 32-byte boundary, then 2-byte ones in packs of 16 (if the file has
	 * them), then 4-byte ones in packs of 2. A pack keeps its lclusters' low bits and types, then one block
	 * number at its end; a head's block is that plus the blocks of the heads before it in the pack.
	 */
	uint64_t initial4 = ((32 - ebase % 32) / 4) & 7, twos = 0, pos = ebase, i = lcn;
	unsigned shift = 2;
	if ((z->advise & Z_COMPACT_2B) && initial4 < z->total)
		twos = (z->total - initial4) / 16 * 16;
	if (i >= initial4) {
		pos += initial4 * 4;
		i -= initial4;
		if (i < twos) {
			shift = 1;
		} else {
			pos += twos * 2;
			i -= twos;
		}
	}
	pos += i << shift;

	unsigned vcnt = shift == 2 ? 2 : 16, pack = vcnt << shift;
	if (shift == 1 && z->lbits > 12) {
		fs->why = "2-byte compact EROFS indexes of lclusters past 4 KB";
		return FS_UNSUPPORTED;
	}
	unsigned lobits = z->lbits > 12 ? z->lbits : 12, encode = (pack - 4) * 8 / vcnt;
	uint8_t in[36];
	uint64_t base = pos / pack * pack;
	memset(in, 0, sizeof(in));
	if (!fs_get(fs, base, pack, in))
		return FS_IO;
	m->next_pack = base + pack;
	int k = (int)((pos - base) >> shift);
	unsigned type;
	uint32_t lo = erofs_bits(in, lobits, encode * (unsigned)k, &type);
	m->type = type;
	if (type == Z_NONHEAD) {
		m->clusterofs = 1u << z->lbits;
		if (lo & Z_CBLKCNT) {
			m->cblks = lo & ~Z_CBLKCNT;
			m->delta0 = 1;
		} else if (k + 1 != (int)vcnt) {
			m->delta0 = lo;
		} else {
			/* the pack's last lcluster keeps delta[1] instead: delta[0] is the one before it's, plus 1 */
			unsigned t;
			lo = erofs_bits(in, lobits, encode * (unsigned)(k - 1), &t);
			if (t != Z_NONHEAD)
				lo = 0;
			else if (lo & Z_CBLKCNT)
				lo = 1;
			m->delta0 = lo + 1;
		}
		return FS_OK;
	}
	m->clusterofs = lo;
	/* the head's block: the pack's, plus the pclusters of the heads before it in the pack */
	uint64_t nblk = 0;
	if (!(z->advise & Z_BIG_PCLUSTER_1)) {
		nblk = 1;
		while (k > 0) {
			unsigned t;
			--k;
			lo = erofs_bits(in, lobits, encode * (unsigned)k, &t);
			if (t == Z_NONHEAD)
				k -= (int)lo;
			if (k >= 0)
				++nblk;
		}
	} else {
		while (k > 0) {
			unsigned t;
			--k;
			lo = erofs_bits(in, lobits, encode * (unsigned)k, &t);
			if (t == Z_NONHEAD) {
				if (lo & Z_CBLKCNT) {
					--k;
					nblk += lo & ~Z_CBLKCNT;
					continue;
				}
				if (lo <= 1)
					return FS_BAD;
				k -= (int)lo - 2;
				continue;
			}
			++nblk;
		}
	}
	m->pblk = fs_le32(in + pack - 4) + nblk;
	return FS_OK;
}

/* the extent holding the file's byte OFF: where it starts and ends, its pcluster, how it is stored */
struct erofs_extent {
	uint64_t la, llen;      /* the file's bytes */
	uint64_t pa, plen;      /* the volume's */
	unsigned alg;           /* 0 LZ4; 0x100 plain; 0x101 plain, interlaced */
};

FS_API int
erofs_z_map(struct fs *fs, const struct fs_node *node, const struct erofs_z *z, uint64_t off, struct erofs_extent *x)
{
	struct erofs_lcl m;
	uint64_t lcn = off >> z->lbits, head;
	uint32_t endoff = (uint32_t)(off & ((1ull << z->lbits) - 1));
	int r;

	if ((r = erofs_lcluster(fs, node, z, lcn, &m)) < 0)
		return r;
	/* the head: this lcluster, if OFF is past where its extent starts; else back by the deltas */
	uint32_t back = m.type == Z_NONHEAD ? m.delta0 : endoff >= m.clusterofs ? 0 : 1;
	head = lcn;
	while (back) {
		if (head < back)
			return FS_BAD;
		head -= back;
		if ((r = erofs_lcluster(fs, node, z, head, &m)) < 0)
			return r;
		back = m.type == Z_NONHEAD ? m.delta0 : 0;
		if (m.type == Z_NONHEAD && back == 0)
			return FS_BAD;
	}
	unsigned headtype = m.type;
	x->la = (head << z->lbits) | m.clusterofs;
	x->pa = m.pblk << fs->u.erofs.blkbits;

	/* the end: the next head's start, or the file's */
	uint64_t end = node->size;
	struct erofs_lcl n;
	uint32_t cblks = 0;
	for (uint64_t l = head + 1; l < z->total; l++) {
		if ((r = erofs_lcluster(fs, node, z, l, &n)) < 0)
			return r;
		if (l == head + 1 && n.type == Z_NONHEAD)
			cblks = n.cblks;
		if (n.type != Z_NONHEAD) {
			end = (l << z->lbits) | n.clusterofs;
			break;
		}
	}
	if (end > node->size)
		end = node->size;
	x->llen = end - x->la;

	/* the pcluster's size: one lcluster, or a big pcluster's blocks (in the first nonhead after the head) */
	int big = headtype == Z_HEAD1 ? (z->advise & Z_BIG_PCLUSTER_1) != 0 : (z->advise & Z_BIG_PCLUSTER_2) != 0;
	if (big && cblks)
		x->plen = (uint64_t)cblks << fs->u.erofs.blkbits;
	else
		x->plen = 1ull << z->lbits;

	/* ztailpacking: the last extent's pcluster right after the indexes */
	if (z->advise & Z_INLINE_PCLUSTER) {
		struct erofs_lcl last;
		if ((r = erofs_lcluster(fs, node, z, z->total - 1, &last)) < 0)
			return r;
		if (end == node->size) {
			x->pa = last.next_pack;
			x->plen = z->tail_size;
		}
	}

	if (headtype == Z_PLAIN) {
		x->alg = (z->advise & Z_INTERLACED) ? 0x101 : 0x100;
	} else {
		x->alg = headtype == Z_HEAD1 ? (z->algs & 15) : (z->algs >> 4);
		if (x->alg != 0) {
			fs->why = x->alg == 1 ? "an EROFS file in LZMA" : x->alg == 2 ? "an EROFS file in DEFLATE" :
				  x->alg == 3 ? "an EROFS file in Zstandard" : "an EROFS file in an unknown compression";
			return FS_UNSUPPORTED;
		}
	}
	return FS_OK;
}

/* the extent X decompressed into the work area's second half; its first holds the pcluster */
FS_API int
erofs_z_decode(struct fs *fs, const struct erofs_extent *x, uint8_t **out)
{
	uint64_t half = fs->work_size / 2;
	uint8_t *in = fs->work, *o = fs->work + half;
	uint32_t bs = 1u << fs->u.erofs.blkbits;

	if (!fs->work || x->plen > half || x->llen > half) {
		fs->why = "an EROFS extent bigger than the work area";
		return FS_UNSUPPORTED;
	}
	if (!fs_get(fs, x->pa, x->plen, in))
		return FS_IO;
	if (x->alg == 0x100) {          /* plain: the bytes as they are */
		memcpy(o, in, x->llen < x->plen ? x->llen : x->plen);
	} else if (x->alg == 0x101) {   /* plain, rotated within its block: from where the extent starts in a block */
		uint64_t skip = x->la & (bs - 1), right = bs - skip < x->llen ? bs - skip : x->llen;
		if (x->plen > bs || x->llen > bs)
			return FS_BAD;
		memcpy(o, in + skip, right);
		memcpy(o + right, in, x->llen - right);
	} else {                        /* LZ4: zero padding puts the data at the pcluster's end */
		uint64_t margin = 0;
		if (fs->u.erofs.incompat & EROFS_ZERO_PADDING)
			while (margin < x->plen && in[margin] == 0)
				margin++;
		int64_t n = lz4_block(in + margin, x->plen - margin, o, half, x->llen);
		if (n < 0 || (uint64_t)n < x->llen)
			return FS_BAD;
	}
	*out = o;
	return FS_OK;
}

/* the byte OFF of a file not compressed: where on the volume, and how many bytes from there are in one run */
FS_API int
erofs_flat(struct fs *fs, const struct fs_node *node, uint64_t off, uint64_t *pa, uint64_t *run)
{
	uint32_t bits = fs->u.erofs.blkbits, bs = 1u << bits;

	if (node->layout == EROFS_CHUNKED) {
		unsigned format = fs_le16(node->meta), chunkbits = bits + (format & 31);
		unsigned unit = (format & 0x20) ? 8 : 4;
		uint64_t chunk = off >> chunkbits, at = ((node->at + node->extra + unit - 1) & ~(uint64_t)(unit - 1)) + chunk * unit;
		uint8_t c[8];
		if (!fs_get(fs, at, unit, c))
			return FS_IO;
		uint32_t blk = unit == 8 ? fs_le32(c + 4) : fs_le32(c);
		if (unit == 8 && fs_le16(c + 2)) {
			fs->why = "an EROFS chunk on another device";
			return FS_UNSUPPORTED;
		}
		*run = (1ull << chunkbits) - (off & ((1ull << chunkbits) - 1));
		*pa = blk == 0xffffffffu ? ~0ull : ((uint64_t)blk << bits) + (off & ((1ull << chunkbits) - 1));
		return FS_OK;
	}
	uint64_t blocks = (node->size + bs - 1) >> bits, last = node->layout == EROFS_INLINE ? blocks - 1 : blocks;
	if (off < last << bits) {
		*pa = ((uint64_t)fs_le32(node->meta) << bits) + off;
		*run = (last << bits) - off;
	} else {                /* the inline tail, right after the inode and its xattrs */
		*pa = node->at + node->extra + (off & (bs - 1));
		*run = node->size - off;
	}
	return FS_OK;
}

/* LEN bytes at OFF of the file NODE into BUF: how many, or an FS_ error */
FS_API int64_t
erofs_read(struct fs *fs, const struct fs_node *node, uint64_t off, uint64_t len, uint8_t *buf)
{
	uint64_t done = 0;
	int r;

	if (off >= node->size)
		return 0;
	if (len > node->size - off)
		len = node->size - off;

	if (node->layout == EROFS_COMPRESSED_FULL || node->layout == EROFS_COMPRESSED_COMPACT) {
		struct erofs_z z;
		if ((r = erofs_z_open(fs, node, &z)) < 0)
			return r;
		while (done < len) {
			uint64_t at = off + done;
			uint8_t *data = fs->work + fs->work_size / 2;
			/* the extent decompressed last, if it holds AT; else this one, decompressed */
			if (!(fs->u.erofs.node == node->id && at >= fs->u.erofs.la && at - fs->u.erofs.la < fs->u.erofs.llen)) {
				struct erofs_extent x;
				fs->u.erofs.node = ~0ull;
				if ((r = erofs_z_map(fs, node, &z, at, &x)) < 0 || (r = erofs_z_decode(fs, &x, &data)) < 0)
					return r;
				fs->u.erofs.node = node->id;
				fs->u.erofs.la = x.la;
				fs->u.erofs.llen = x.llen;
			}
			uint64_t in = at - fs->u.erofs.la, n = fs->u.erofs.llen - in;
			if (n > len - done)
				n = len - done;
			memcpy(buf + done, data + in, n);
			done += n;
		}
		return (int64_t)done;
	}

	while (done < len) {
		uint64_t pa, run;
		if ((r = erofs_flat(fs, node, off + done, &pa, &run)) < 0)
			return r;
		uint64_t n = run < len - done ? run : len - done;
		if (pa == ~0ull)
			memset(buf + done, 0, n);
		else if (!fs_get(fs, pa, n, buf + done))
			return FS_IO;
		done += n;
	}
	return (int64_t)done;
}

/* Each entry of the directory DIR: a block of 12-byte entries (nid, where the name starts, type), names after */
FS_API int
erofs_list(struct fs *fs, const struct fs_node *dir, fs_list_fn fn, void *arg)
{
	uint32_t bs = 1u << fs->u.erofs.blkbits;

	for (uint64_t block = 0; block < dir->size; block += bs) {
		uint64_t room = dir->size - block < bs ? dir->size - block : bs;
		uint8_t d[12];
		if (erofs_read(fs, dir, block, 12, d) != 12)
			return FS_IO;
		unsigned count = fs_le16(d + 8) / 12;
		if (count == 0 || count * 12ull > room)
			return FS_BAD;
		for (unsigned i = 0; i < count; i++) {
			uint8_t e[24];
			unsigned have = i + 1 < count ? 24 : 12;
			if (erofs_read(fs, dir, block + 12ull * i, have, e) != (int64_t)have)
				return FS_IO;
			unsigned start = fs_le16(e + 8), stop = i + 1 < count ? fs_le16(e + 20) : (unsigned)room;
			if (stop <= start || stop > room || stop - start >= FS_NAME_MAX)
				return FS_BAD;
			char name[FS_NAME_MAX];
			unsigned n = stop - start;
			if (erofs_read(fs, dir, block + start, n, (uint8_t *)name) != (int64_t)n)
				return FS_IO;
			name[n] = 0;
			/* (the last name of a block may be padded with zeros) */
			n = 0;
			while (name[n])
				n++;
			if ((n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.'))
				continue;
			struct fs_node node;
			memset(&node, 0, sizeof(node));
			node.id = fs_le64(e);
			unsigned t = e[10];     /* 1 file, 2 directory, 7 symlink */
			node.type = t == 1 ? FS_FILE : t == 2 ? FS_DIR : t == 7 ? FS_LINK : FS_OTHER;
			if (fn(arg, name, &node))
				return FS_OK;
		}
	}
	return FS_OK;
}
