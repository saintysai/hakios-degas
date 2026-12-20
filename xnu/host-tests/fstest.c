/*
 * The loader's file systems (src/volume.h), run on a computer against images: the same C the loader is built from,
 * with a file for a volume. run.sh makes the images and checks every file read against the one it was made from.
 *
 *   fstest IMAGE [-p PARTITION] [-s SLOT] [-m MOUNTED_AT] info
 *   fstest IMAGE [...] ls PATH            each entry: type, size, name
 *   fstest IMAGE [...] cat PATH           the file, to standard output
 *   fstest IMAGE [...] find PATH PATTERN DEPTH
 *   fstest IMAGE parts [SLOT]             super's logical partitions
 *   fstest - lz4 FILE                     an Apple LZ4 stream (compression_tool's: "bv41" blocks), decoded
 *   fstest - slot CMDLINE MISC GPT_A GPT_B
 *
 * -p reads PARTITION (with SLOT, if it has one) out of IMAGE as Android's super.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../uefi/loader/v080/fs/volume.h"
#include "../../uefi/loader/v080/fs/lz4.c"
#include "../../uefi/loader/v080/fs/super.c"
#include "../../uefi/loader/v080/fs/slot.c"
#include "../../uefi/loader/v080/fs/ext4.c"
#include "../../uefi/loader/v080/fs/erofs.c"
#include "../../uefi/loader/v080/fs/fsfat.c"
#include "../../uefi/loader/v080/fs/exfat.c"
#include "../../uefi/loader/v080/fs/volume.c"

static int
file_read(void *ctx, uint64_t off, uint64_t len, void *buf)
{
	FILE *f = ctx;
	return fseeko(f, (off_t)off, SEEK_SET) == 0 && fread(buf, 1, len, f) == len;
}

static struct fs fs;
static struct super_part part;
static uint8_t work[4 << 20], meta[1 << 20];

static int
print_entry(void *arg, const char *name, struct fs_node *node)
{
	fs_load(&fs, node);
	printf("%c %10llu %s\n", node->type == FS_DIR ? 'd' : node->type == FS_LINK ? 'l' : node->type == FS_FILE ? 'f' : '?',
	       (unsigned long long)node->size, name);
	return 0;
}

static int
print_found(void *arg, const char *path, struct fs_node *node)
{
	printf("%10llu %s\n", (unsigned long long)node->size, path);
	return 0;
}

static int
print_part(void *arg, const char *name, uint64_t size)
{
	printf("%12llu %s\n", (unsigned long long)size, name);
	return 0;
}

static int
fail(int r)
{
	fprintf(stderr, "fstest: %s%s%s\n", r == FS_NOT_FOUND ? "not found" : r == FS_BAD ? "damaged" :
		r == FS_UNSUPPORTED ? "not supported" : r == FS_ELSEWHERE ? "on another volume: " : "cannot read",
		r == FS_ELSEWHERE ? fs.elsewhere : "", fs.why && r != FS_ELSEWHERE ? "" : "");
	if (fs.why && (r == FS_UNSUPPORTED || r == FS_BAD))
		fprintf(stderr, "fstest: (%s)\n", fs.why);
	return 1;
}

int
main(int argc, char **argv)
{
	const char *image = argv[1], *part_name = 0, *slot = "", *mount_at = 0;
	int i = 2;

	if (argc < 3)
		return fprintf(stderr, "usage: see fstest.c\n"), 2;
	if (!strcmp(image, "-") && !strcmp(argv[2], "lz4")) {
		/* Apple's LZ4: "bv41", the decoded size, the block's size, the block; "bv4-" uncompressed; "bv4$" ends */
		FILE *f = fopen(argv[3], "rb");
		static uint8_t in[1 << 24], out[1 << 24];
		size_t n = fread(in, 1, sizeof(in), f), at = 0, op = 0;
		while (at + 4 <= n && memcmp(in + at, "bv4$", 4)) {
			uint32_t decoded = fs_le32(in + at + 4);
			if (!memcmp(in + at, "bv41", 4)) {
				uint32_t size = fs_le32(in + at + 8);
				/* (each block may reach back into the ones before it) */
				int64_t got = lz4_block_after(in + at + 12, size, out, op, sizeof(out) - op, decoded);
				if (got != decoded)
					return fprintf(stderr, "fstest: lz4 block gave %lld of %u\n", (long long)got, decoded), 1;
				fwrite(out + op, 1, decoded, stdout);
				op += decoded;
				at += 12 + size;
			} else if (!memcmp(in + at, "bv4-", 4)) {
				fwrite(in + at + 8, 1, decoded, stdout);
				memcpy(out + op, in + at + 8, decoded);
				op += decoded;
				at += 8 + decoded;
			} else {
				return fprintf(stderr, "fstest: not an LZ4 stream\n"), 1;
			}
		}
		return 0;
	}
	if (!strcmp(image, "-") && !strcmp(argv[2], "slot")) {
		const char *s = slot_from_cmdline(argv[3]);
		printf("cmdline %s\n", s ? s : "-");
		if (argv[4][0]) {
			FILE *f = fopen(argv[4], "rb");
			fseeko(f, 0, SEEK_END);
			struct vol m = { file_read, f, (uint64_t)ftello(f) };
			s = slot_from_misc(&m);
			printf("misc %s\n", s ? s : "-");
		}
		s = slot_from_gpt(strtoull(argv[5], 0, 0), strtoull(argv[6], 0, 0));
		printf("gpt %s\n", s ? s : "-");
		return 0;
	}

	FILE *f = fopen(image, "rb");
	if (!f)
		return perror(image), 1;
	fseeko(f, 0, SEEK_END);
	struct vol v = { file_read, f, (uint64_t)ftello(f) };

	for (; i < argc && argv[i][0] == '-'; i += 2) {
		if (!strcmp(argv[i], "-p"))
			part_name = argv[i + 1];
		else if (!strcmp(argv[i], "-s"))
			slot = argv[i + 1];
		else if (!strcmp(argv[i], "-m"))
			mount_at = argv[i + 1];
	}
	const char *cmd = argv[i];
	if (!strcmp(cmd, "parts")) {
		int r = super_list(&v, i + 1 < argc ? argv[i + 1] : "", meta, sizeof(meta), print_part, 0);
		return r < 0 ? fail(r) : 0;
	}
	if (part_name) {
		int r = super_find(&v, part_name, slot, 0, meta, sizeof(meta), &part);
		if (r < 0)
			return fail(r);
		fprintf(stderr, "fstest: %s, %llu bytes in %u extents\n", part.name, (unsigned long long)part.vol.size, part.extents);
		v = part.vol;
	}
	int r = fs_mount(&fs, &v, work, sizeof(work));
	if (r < 0)
		return fail(r);
	fs.mount_at = mount_at;
	if (!strcmp(cmd, "info")) {
		printf("%s%s%s\n", fs_kind(&fs), fs.why ? ": cannot read " : "", fs.why ? fs.why : "");
		return 0;
	}
	struct fs_node node;
	if (!strcmp(cmd, "ls")) {
		if ((r = fs_lookup(&fs, argv[i + 1], &node)) < 0 || (r = fs_list(&fs, &node, print_entry, 0)) < 0)
			return fail(r);
		return 0;
	}
	if (!strcmp(cmd, "cat")) {
		if ((r = fs_lookup(&fs, argv[i + 1], &node)) < 0)
			return fail(r);
		static uint8_t buf[1 << 20];
		/* in pieces of odd sizes, so a read starts and ends in the middle of blocks and extents */
		for (uint64_t at = 0; at < node.size;) {
			uint64_t n = 77777 + at % 5000;
			int64_t got = fs_read(&fs, &node, at, n, buf);
			if (got <= 0)
				return fail(got < 0 ? (int)got : FS_IO);
			fwrite(buf, 1, (size_t)got, stdout);
			at += (uint64_t)got;
		}
		return 0;
	}
	if (!strcmp(cmd, "find")) {
		r = fs_walk(&fs, argv[i + 1], argv[i + 2], (unsigned)atoi(argv[i + 3]), print_found, 0);
		return r < 0 ? fail(r) : 0;
	}
	return fprintf(stderr, "fstest: no command %s\n", cmd), 2;
}
