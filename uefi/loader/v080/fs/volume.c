/* Part of the loader (included by loader.c, or by tests/fs on a computer): one door to every file system here. */
/*
 * fs_mount     what is on a volume: ext4, EROFS, exFAT or FAT, tried in that order (each by its own magic)
 * fs_root      the root directory's node
 * fs_lookup    a path ("/firmware/a660_sqe.fw"), each name in its directory, symlinks followed: one that stays
 *              on the volume (relative, or absolute under fs.mount_at), up to 8 deep; one that leaves it gives
 *              FS_ELSEWHERE and its target in fs.elsewhere, for the caller to look for on another volume
 * fs_list      a directory's entries
 * fs_load      the rest of a node a listing gave only the id and type of (ext4, EROFS)
 * fs_read      bytes of a file
 * fs_walk      every file under a directory, a few levels down, whose name matches a pattern
 * fs_kind      the file system's name, for a log
 */

FS_API const char *
fs_kind(const struct fs *fs)
{
	static const char *const names[] = { "none", "ext4", "EROFS", "FAT", "exFAT" };
	if (fs->kind == FS_FAT)
		return fs->u.fat.bits == 12 ? "FAT12" : fs->u.fat.bits == 16 ? "FAT16" : "FAT32";
	return names[fs->kind];
}

/* VOL's file system into FS: FS_OK, or FS_BAD if none here is on it. WORK: EROFS's, may be 0 for the others. */
FS_API int
fs_mount(struct fs *fs, const struct vol *vol, uint8_t *work, uint64_t work_size)
{
	memset(fs, 0, sizeof(*fs));
	fs->vol = *vol;
	fs->work = work;
	fs->work_size = work_size;
	if (ext4_probe(fs) || erofs_probe(fs) || exfat_probe(fs) || fsfat_probe(fs))
		return FS_OK;
	fs->kind = FS_NONE;
	fs->why = "no file system this reads";
	return FS_BAD;
}

FS_API int
fs_load(struct fs *fs, struct fs_node *node)
{
	if (node->loaded)
		return FS_OK;
	switch (fs->kind) {
	case FS_EXT4:
		return ext4_load(fs, node);
	case FS_EROFS:
		return erofs_load(fs, node);
	default:
		node->loaded = 1;
		return FS_OK;
	}
}

FS_API int
fs_root(struct fs *fs, struct fs_node *node)
{
	memset(node, 0, sizeof(*node));
	node->type = FS_DIR;
	switch (fs->kind) {
	case FS_EXT4:
		node->id = 2;
		return ext4_load(fs, node);
	case FS_EROFS:
		node->id = fs->u.erofs.root;
		return erofs_load(fs, node);
	case FS_FAT:
		node->id = fs->u.fat.root_cluster;      /* (0: FAT12's and 16's root, in its own place) */
		node->loaded = 1;
		return FS_OK;
	case FS_EXFAT:
		node->id = fs->u.exfat.root_cluster;
		node->loaded = 1;
		return FS_OK;
	}
	return FS_BAD;
}

FS_API int64_t
fs_read(struct fs *fs, struct fs_node *node, uint64_t off, uint64_t len, void *buf)
{
	int r = fs_load(fs, node);
	if (r < 0)
		return r;
	switch (fs->kind) {
	case FS_EXT4:
		return ext4_read(fs, node, off, len, buf);
	case FS_EROFS:
		return erofs_read(fs, node, off, len, buf);
	case FS_FAT:
		return fsfat_read(fs, node, off, len, buf);
	case FS_EXFAT:
		return exfat_read(fs, node, off, len, buf);
	}
	return FS_BAD;
}

FS_API int
fs_list(struct fs *fs, struct fs_node *dir, fs_list_fn fn, void *arg)
{
	int r = fs_load(fs, dir);
	if (r < 0)
		return r;
	if (dir->type != FS_DIR)
		return FS_NOT_FOUND;
	switch (fs->kind) {
	case FS_EXT4:
		return ext4_list(fs, dir, fn, arg);
	case FS_EROFS:
		return erofs_list(fs, dir, fn, arg);
	case FS_FAT:
		return fsfat_list(fs, dir, fn, arg);
	case FS_EXFAT:
		return exfat_list(fs, dir, fn, arg);
	}
	return FS_BAD;
}

/* one name in a directory: exactly on ext4 and EROFS, in any case on FAT and exFAT (as Windows would) */
struct fs_find {
	const char *name;
	unsigned len;
	int any_case;
	struct fs_node *out;
	int found;
};

FS_API int
fs_find_one(void *arg, const char *name, struct fs_node *node)
{
	struct fs_find *f = arg;
	unsigned i = 0;

	for (; i < f->len && name[i]; i++) {
		if (f->any_case ? fs_lower(name[i]) != fs_lower(f->name[i]) : name[i] != f->name[i])
			return 0;
	}
	if (i != f->len || name[i])
		return 0;
	*f->out = *node;
	f->found = 1;
	return 1;
}

/* PATH from the root into NODE; FS_ELSEWHERE with fs.elsewhere for a symlink off the volume */
FS_API int
fs_lookup(struct fs *fs, const char *path, struct fs_node *node)
{
	char cur[FS_PATH_MAX], done[FS_PATH_MAX];       /* the path still to walk, and the part already walked */
	unsigned links = 0, n = 0;
	int r;

	while (path[n] && n < sizeof(cur) - 1) {
		cur[n] = path[n];
		n++;
	}
	cur[n] = 0;
restart:
	if ((r = fs_root(fs, node)) < 0)
		return r;
	done[0] = 0;
	unsigned dlen = 0;
	for (const char *p = cur; *p;) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		const char *e = p;
		while (*e && *e != '/')
			e++;
		unsigned len = (unsigned)(e - p);
		if (len == 1 && p[0] == '.') {
			p = e;
			continue;
		}
		if (len == 2 && p[0] == '.' && p[1] == '.') {   /* back one: walk what was walked again, less its last */
			while (dlen && done[dlen - 1] != '/')
				dlen--;
			if (dlen)
				dlen--;
			done[dlen] = 0;
			char rest[FS_PATH_MAX];
			unsigned k = 0;
			for (unsigned i = 0; i < dlen && k < sizeof(rest) - 1; i++)
				rest[k++] = done[i];
			for (const char *q = e; *q && k < sizeof(rest) - 1; q++)
				rest[k++] = *q;
			rest[k] = 0;
			memcpy(cur, rest, k + 1);
			goto restart;
		}
		struct fs_find f = { p, len, fs->kind == FS_FAT || fs->kind == FS_EXFAT, node, 0 };
		struct fs_node dir = *node;
		if ((r = fs_list(fs, &dir, fs_find_one, &f)) < 0)
			return r;
		if (!f.found)
			return FS_NOT_FOUND;
		if ((r = fs_load(fs, node)) < 0)
			return r;

		if (node->type == FS_LINK) {
			/* a symlink: its target, then what was left of the path after it */
			char target[FS_PATH_MAX], next[FS_PATH_MAX];
			if (++links > 8 || node->size >= sizeof(target))
				return FS_BAD;
			int64_t got = fs_read(fs, node, 0, node->size, target);
			if (got < 0)
				return (int)got;
			target[got] = 0;
			unsigned k = 0;
			if (target[0] == '/') {         /* absolute: on this volume only under where it is mounted */
				const char *m = fs->mount_at ? fs->mount_at : "";
				unsigned ml = 0;
				while (m[ml] && m[ml] == target[ml])
					ml++;
				if (!m[0] || m[ml] || (target[ml] != '/' && target[ml] != 0)) {
					unsigned j = 0;
					for (const char *q = target; *q && j < sizeof(fs->elsewhere) - 1; q++)
						fs->elsewhere[j++] = *q;
					for (const char *q = e; *q && j < sizeof(fs->elsewhere) - 1; q++)
						fs->elsewhere[j++] = *q;
					fs->elsewhere[j] = 0;
					return FS_ELSEWHERE;
				}
				for (const char *q = target + ml; *q && k < sizeof(next) - 1; q++)
					next[k++] = *q;
			} else {                        /* relative: from the directory the link is in */
				for (unsigned i = 0; i < dlen && k < sizeof(next) - 1; i++)
					next[k++] = done[i];
				if (k < sizeof(next) - 1)
					next[k++] = '/';
				for (const char *q = target; *q && k < sizeof(next) - 1; q++)
					next[k++] = *q;
			}
			for (const char *q = e; *q && k < sizeof(next) - 1; q++)
				next[k++] = *q;
			next[k] = 0;
			memcpy(cur, next, k + 1);
			goto restart;
		}
		if (dlen + 1 + len < sizeof(done)) {
			done[dlen++] = '/';
			memcpy(done + dlen, p, len);
			dlen += len;
			done[dlen] = 0;
		}
		p = e;
	}
	return fs_load(fs, node);
}

/* fs_walk: every file under a directory whose name matches, to DEPTH levels down */
typedef int (*fs_walk_fn)(void *arg, const char *path, struct fs_node *node);

struct fs_walker {
	struct fs *fs;
	const char *pattern;
	fs_walk_fn fn;
	void *arg;
	char path[FS_PATH_MAX];
	unsigned len, depth;
	int stop;
};

FS_API int fs_walk_dir(struct fs_walker *w, struct fs_node *dir);

FS_API int
fs_walk_one(void *arg, const char *name, struct fs_node *node)
{
	struct fs_walker *w = arg;
	unsigned n = 0, at = w->len;

	while (name[n])
		n++;
	if (at + 1 + n >= sizeof(w->path))
		return 0;
	w->path[at] = '/';
	memcpy(w->path + at + 1, name, n + 1);
	if (node->type == FS_DIR && w->depth) {
		struct fs_node d = *node;
		w->len = at + 1 + n;
		w->depth--;
		fs_walk_dir(w, &d);
		w->depth++;
		w->len = at;
	} else if (node->type == FS_FILE && fs_match(w->pattern, name, 1)) {
		struct fs_node f = *node;
		if (fs_load(w->fs, &f) == FS_OK && w->fn(w->arg, w->path, &f))
			w->stop = 1;
	}
	w->path[at] = 0;
	return w->stop;
}

FS_API int
fs_walk_dir(struct fs_walker *w, struct fs_node *dir)
{
	return fs_list(w->fs, dir, fs_walk_one, w);
}

/* each file matching PATTERN under PATH, DEPTH levels of directories down; FN gets its path from PATH */
FS_API int
fs_walk(struct fs *fs, const char *path, const char *pattern, unsigned depth, fs_walk_fn fn, void *arg)
{
	struct fs_walker w;
	struct fs_node dir;
	int r;

	memset(&w, 0, sizeof(w));
	w.fs = fs;
	w.pattern = pattern;
	w.fn = fn;
	w.arg = arg;
	w.depth = depth;
	if ((r = fs_lookup(fs, path, &dir)) < 0)
		return r;
	return fs_walk_dir(&w, &dir);
}
