#define DEGAS_FS_HOST_TEST 1
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#include "../../uefi/loader/v080/fs/volume.h"
#include "../../uefi/loader/v080/fs/lz4.c"
#include "../../uefi/loader/v080/fs/super.c"
#include "../../uefi/loader/v080/fs/slot.c"
#include "../../uefi/loader/v080/fs/ext4.c"
#include "../../uefi/loader/v080/fs/erofs.c"
#include "../../uefi/loader/v080/fs/fsfat.c"
#include "../../uefi/loader/v080/fs/exfat.c"
#include "../../uefi/loader/v080/fs/volume.c"
#include "../../uefi/loader/v080/fs/degas_gpt.h"
#include "../../uefi/loader/v080/fs/degas_fwpack.h"

struct mem_disk {
	const uint8_t *data;
	uint64_t size;
	uint32_t bs;
};

static int
mem_disk_read(void *ctx, uint64_t lba, uint64_t bytes, void *buf)
{
	const struct mem_disk *d = (const struct mem_disk *)ctx;
	uint64_t off = lba * (uint64_t)d->bs;
	if (off > d->size || bytes > d->size - off)
		return 0;
	memcpy(buf, d->data + off, (size_t)bytes);
	return 1;
}

/* Exact copy of XNU bsd/dev/board/image.c firmware_pack_file() lookup logic */
static const uint8_t *
xnu_firmware_pack_lookup(const uint8_t *pack, uint64_t pack_len, const char *name, uint64_t *size)
{
	if (pack_len < 4096) return NULL;
	uint32_t magic, count;
	memcpy(&magic, pack, 4);
	memcpy(&count, pack + 4, 4);
	if (magic != DEGAS_FW_PACK_MAGIC || 16ULL + (uint64_t)count * sizeof(struct degas_fw_pack_entry) > pack_len)
		return NULL;
	const struct degas_fw_pack_entry *entries = (const struct degas_fw_pack_entry *)(pack + 16);
	size_t n = strlen(name);
	int prefix = n != 0 && name[n - 1] == '*';
	for (uint32_t i = 0; i < count; i++) {
		if (entries[i].offset > pack_len || entries[i].size > pack_len - entries[i].offset)
			continue;
		if ((prefix ? strncasecmp(entries[i].name, name, n - 1) : strncasecmp(entries[i].name, name, sizeof(entries[i].name))) == 0) {
			*size = entries[i].size;
			return pack + entries[i].offset;
		}
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s disk.img\n", argv[0]);
		return 2;
	}
	FILE *f = fopen(argv[1], "rb");
	assert(f != NULL);
	fseeko(f, 0, SEEK_END);
	uint64_t sz = (uint64_t)ftello(f);
	fseeko(f, 0, SEEK_SET);
	uint8_t *img = malloc((size_t)sz);
	assert(img != NULL && fread(img, 1, (size_t)sz, f) == (size_t)sz);
	fclose(f);

	struct mem_disk d = { img, sz, 4096u };
	unsigned nparts = degas_gpt_scan_device(mem_disk_read, &d, 4096u, sz / 4096u - 1ULL);
	printf("GPT scanned: %u partitions\n", nparts);
	assert(nparts == 97u);

	const char *slot = degas_detect_slot("");
	printf("Detected slot from misc BCAB: %s\n", slot);
	assert(strcmp(slot, "_b") == 0);

	/* Collect FWPK into 16 MiB buffer */
	uint64_t room = 16ULL << 20;
	uint8_t *pack = calloc(1, (size_t)room);
	assert(pack != NULL);
	uint64_t pack_sz = degas_fwpack_collect(pack, room, "", NULL, 0);
	printf("FWPK collected: %u files, %llu bytes\n", degas_fw.packed_files, (unsigned long long)pack_sz);
	assert(pack_sz >= 4096ULL);
	assert(degas_fw.packed_files == 4u);

	/* Verify every file through XNU firmware_pack_file() logic */
	uint64_t fsz = 0;
	const uint8_t *p;

	p = xnu_firmware_pack_lookup(pack, pack_sz, "mali_csffw.bin", &fsz);
	assert(p != NULL && fsz == 65536ULL && memcmp(p, "MALI_CSF_DEGAS", 14) == 0);

	p = xnu_firmware_pack_lookup(pack, pack_sz, "focaltech_ts_fw*", &fsz);
	assert(p != NULL && fsz == 40010ULL && memcmp(p, "FT3683", 6) == 0);

	p = xnu_firmware_pack_lookup(pack, pack_sz, "wifi.cfg", &fsz);
	assert(p != NULL && fsz == 16ULL && memcmp(p, "MT6897_WIFI_CFG\n", 16) == 0);

	p = xnu_firmware_pack_lookup(pack, pack_sz, "aw8697_haptic.bin", &fsz);
	assert(p != NULL && fsz == 2048ULL);

	/* Negative check: unwanted modem blob must NOT be packed */
	p = xnu_firmware_pack_lookup(pack, pack_sz, "modem_huge.bin", &fsz);
	assert(p == NULL);

	printf("ALL test_gpt_fwpack ASSERTIONS PASSED!\n");
	free(pack);
	free(img);
	return 0;
}
