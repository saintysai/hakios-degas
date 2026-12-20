/* Part of the loader (included by loader.c, or by tests/fs on a computer): ext2, ext3 and ext4, read only. */
/*
 * Android's vendor and odm were ext4 until EROFS came (and are on most phones still: redwood's are), its persist and
 * dsp partitions are, an old phone's system is ext4 or ext2 (make_ext4fs wrote what the kernel called either).
 *
 *   1024        the superblock: the block size, how many inodes a group has, the features (magic 0xEF53)
 *   block 1 on  (after the superblock's block) the group descriptors: where each group's inode table is
 *   an inode    its mode (file, directory, symlink), its size, where its data is: in i_block, either the root of
 *               an extent tree (ext4) or twelve block numbers and three indirect ones (ext2, ext3), or, for a
 *               small file, the data itself (a fast symlink, an inline file)
 *   a directory a file of entries: inode, the entry's length, the name's length, the type, the name. A hashed
 *               directory's index blocks are entries too, of inode 0 (empty ones), so reading it as plain
 *               blocks finds every name.
 *
 * Checksums are not checked (nothing here writes, a bad block gives a bad file and nothing worse), the journal is
 * not replayed (Android's read-only images have none to replay). What a phone's ext4 may have and this cannot read
 * (meta_bg, an inline file past 60 bytes) is said through fs.why.
 */
#define EXT4_MAGIC              0xef53
#define EXT4_INCOMPAT_FILETYPE  0x0002
#define EXT4_INCOMPAT_META_BG   0x0010
#define EXT4_INCOMPAT_64BIT     0x0080
#define EXT4_EXTENTS_FL         0x00080000u
#define EXT4_INLINE_DATA_FL     0x10000000u
#define EXT4_EXTENT_MAGIC       0xf30a

FS_API int
ext4_probe(struct fs *fs)
{
	uint8_t sb[256];

	if (!fs_get(fs, 1024, sizeof(sb), sb) || fs_le16(sb + 56) != EXT4_MAGIC)
		return 0;
	uint32_t log = fs_le32(sb + 24), incompat = fs_le32(sb + 96);
	if (log > 6)
		return 0;
	fs->u.ext4.block = 1024u << log;
	fs->u.ext4.inodes_per_group = fs_le32(sb + 40);
	fs->u.ext4.inode_size = fs_le32(sb + 76) >= 1 ? fs_le16(sb + 88) : 128;       /* (rev 0: 128) */
	fs->u.ext4.desc_size = (incompat & EXT4_INCOMPAT_64BIT) && fs_le16(sb + 254) >= 64 ? fs_le16(sb + 254) : 32;
	fs->u.ext4.desc_at = (uint64_t)(fs_le32(sb + 20) + 1) * fs->u.ext4.block;
	fs->u.ext4.incompat = incompat;
	if (fs->u.ext4.inodes_per_group == 0 || fs->u.ext4.inode_size < 128)
		return 0;
	fs->kind = FS_EXT4;
	if (incompat & EXT4_INCOMPAT_META_BG)
		fs->why = "ext4 with meta_bg (its group descriptors spread over the groups)";
	return 1;
}

/* the inode NODE->id: its type, size, flags and i_block into NODE */
FS_API int
ext4_load(struct fs *fs, struct fs_node *node)
{
	uint8_t d[64], in[128];
	uint64_t ino = node->id;

	if (fs->u.ext4.incompat & EXT4_INCOMPAT_META_BG)
		return FS_UNSUPPORTED;
	if (ino == 0)
		return FS_BAD;
	uint64_t group = (ino - 1) / fs->u.ext4.inodes_per_group, index = (ino - 1) % fs->u.ext4.inodes_per_group;
	if (!fs_get(fs, fs->u.ext4.desc_at + group * fs->u.ext4.desc_size, fs->u.ext4.desc_size >= 64 ? 64 : 32, d))
		return FS_IO;
	uint64_t table = fs_le32(d + 8) | (fs->u.ext4.desc_size >= 64 ? (uint64_t)fs_le32(d + 0x28) << 32 : 0);
	if (!fs_get(fs, table * fs->u.ext4.block + index * fs->u.ext4.inode_size, sizeof(in), in))
		return FS_IO;
	unsigned mode = fs_le16(in);
	node->type = (mode & 0xf000) == 0x8000 ? FS_FILE : (mode & 0xf000) == 0x4000 ? FS_DIR :
		     (mode & 0xf000) == 0xa000 ? FS_LINK : FS_OTHER;
	node->size = fs_le32(in + 4) | (uint64_t)fs_le32(in + 108) << 32;
	node->extra = fs_le32(in + 32);
	memcpy(node->meta, in + 40, 60);
	node->loaded = 1;
	return FS_OK;
}

/*
 * The file's block LBLK: the volume's block PBLK holding it (0: a hole, or space not yet written, both read as
 * zeros) and how many blocks from there are in one run (COUNT, at least 1)
 */
FS_API int
ext4_map(struct fs *fs, const struct fs_node *node, uint64_t lblk, uint64_t *pblk, uint64_t *count)
{
	uint32_t bs = fs->u.ext4.block;

	*pblk = 0;
	*count = 1;
	if (node->extra & EXT4_EXTENTS_FL) {
		/* the extent tree: from its root in i_block down to a leaf, an index at each level */
		uint8_t h[12], e[12];
		uint64_t node_at = 0;           /* 0: the root, in i_block */
		for (int level = 0; level < 8; level++) {
			if (node_at)
				fs_get(fs, node_at, 12, h);
			else
				memcpy(h, node->meta, 12);
			if (fs_le16(h) != EXT4_EXTENT_MAGIC)
				return FS_BAD;
			unsigned entries = fs_le16(h + 2), depth = fs_le16(h + 6);
			uint64_t next = 0, after = ~0ull;
			int found = 0;
			for (unsigned i = 0; i < entries; i++) {
				if (node_at) {
					if (!fs_get(fs, node_at + 12 + 12ull * i, 12, e))
						return FS_IO;
				} else {
					if (12 + 12 * (i + 1) > 60)
						return FS_BAD;
					memcpy(e, node->meta + 12 + 12 * i, 12);
				}
				uint32_t first = fs_le32(e);
				if (first > lblk) {
					after = first;
					break;
				}
				if (depth) {    /* an index: the child that holds LBLK is the last one starting at or before it */
					next = fs_le32(e + 4) | (uint64_t)fs_le16(e + 8) << 32;
					found = 1;
				} else {        /* a leaf: so many blocks from a start; past 32768, not yet written */
					unsigned len = fs_le16(e + 4);
					int unwritten = len > 32768;
					if (unwritten)
						len -= 32768;
					if (lblk < (uint64_t)first + len) {
						uint64_t start = fs_le32(e + 8) | (uint64_t)fs_le16(e + 6) << 32;
						*count = first + len - lblk;
						*pblk = unwritten ? 0 : start + (lblk - first);
						return FS_OK;
					}
				}
			}
			if (!depth) {           /* in no extent: a hole until the next one */
				if (after != ~0ull)
					*count = after - lblk;
				return FS_OK;
			}
			if (!found)
				return FS_OK;
			node_at = next * bs;
		}
		return FS_BAD;
	}

	/* ext2 and ext3: twelve direct blocks, then one, two and three levels of blocks of block numbers */
	uint64_t per = bs / 4, i = lblk;
	if (i < 12) {
		*pblk = fs_le32(node->meta + 4 * i);
		return FS_OK;
	}
	i -= 12;
	uint64_t span = 1;
	for (unsigned level = 1; level <= 3; level++) {
		span *= per;
		if (i < span) {
			uint8_t b[4];
			uint64_t at = fs_le32(node->meta + 4 * (11 + level));
			for (uint64_t s = span / per; at; s /= per) {
				if (!fs_get(fs, at * bs + (i / s) * 4, 4, b))
					return FS_IO;
				at = fs_le32(b);
				i %= s;
				if (s == 1)
					break;
			}
			*pblk = at;
			return FS_OK;
		}
		i -= span;
	}
	return FS_BAD;
}

/* LEN bytes at OFF of the file NODE into BUF (the file's end cuts it short): how many, or an FS_ error */
FS_API int64_t
ext4_read(struct fs *fs, const struct fs_node *node, uint64_t off, uint64_t len, uint8_t *buf)
{
	uint32_t bs = fs->u.ext4.block;
	uint64_t done = 0;

	if (off >= node->size)
		return 0;
	if (len > node->size - off)
		len = node->size - off;
	/* an inline file, and a fast symlink: the data is in i_block */
	if ((node->extra & EXT4_INLINE_DATA_FL) || (node->type == FS_LINK && node->size < 60 && !(node->extra & EXT4_EXTENTS_FL))) {
		if (node->size > 60) {
			fs->why = "an ext4 inline file past 60 bytes (its rest is in an extended attribute)";
			return FS_UNSUPPORTED;
		}
		memcpy(buf, node->meta + off, len);
		return (int64_t)len;
	}
	while (done < len) {
		uint64_t at = off + done, pblk, count;
		int r = ext4_map(fs, node, at / bs, &pblk, &count);
		if (r < 0)
			return r;
		/* one run of blocks at a time: the most of it this read wants */
		uint64_t n = count * bs - at % bs;
		if (n > len - done)
			n = len - done;
		if (pblk == 0)
			memset(buf + done, 0, n);
		else if (!fs_get(fs, pblk * bs + at % bs, n, buf + done))
			return FS_IO;
		done += n;
	}
	return (int64_t)done;
}

/* Each entry of the directory NODE: FN gets its name, and a node with its inode and type (fs_load the rest) */
FS_API int
ext4_list(struct fs *fs, const struct fs_node *dir, fs_list_fn fn, void *arg)
{
	uint32_t bs = fs->u.ext4.block;
	int filetype = (fs->u.ext4.incompat & EXT4_INCOMPAT_FILETYPE) != 0;

	if (dir->extra & EXT4_INLINE_DATA_FL) {
		fs->why = "an inline ext4 directory";
		return FS_UNSUPPORTED;
	}
	for (uint64_t block = 0; block * bs < dir->size; block++) {
		uint64_t pblk, count;
		int r = ext4_map(fs, dir, block, &pblk, &count);
		if (r < 0)
			return r;
		if (pblk == 0)
			continue;
		for (uint32_t at = 0; at + 8 <= bs;) {
			uint8_t e[8];
			if (!fs_get(fs, pblk * bs + at, 8, e))
				return FS_IO;
			uint32_t ino = fs_le32(e);
			unsigned rec = fs_le16(e + 4), name_len = filetype ? e[6] : fs_le16(e + 6), type = filetype ? e[7] : 0;
			if (rec < 8 || at + rec > bs)
				break;
			if (ino && name_len && 8 + name_len <= rec) {
				char name[FS_NAME_MAX];
				if (!fs_get(fs, pblk * bs + at + 8, name_len, name))
					return FS_IO;
				name[name_len] = 0;
				if (!(name_len == 1 && name[0] == '.') && !(name_len == 2 && name[0] == '.' && name[1] == '.')) {
					struct fs_node n;
					memset(&n, 0, sizeof(n));
					n.id = ino;
					/* the entry's type, where the volume keeps it (1 file, 2 directory, 7 symlink) */
					n.type = type == 1 ? FS_FILE : type == 2 ? FS_DIR : type == 7 ? FS_LINK : type ? FS_OTHER : 0;
					if (n.type == 0 && (r = ext4_load(fs, &n)) < 0)
						return r;
					if (fn(arg, name, &n))
						return FS_OK;
				}
			}
			at += rec;
		}
	}
	return FS_OK;
}
