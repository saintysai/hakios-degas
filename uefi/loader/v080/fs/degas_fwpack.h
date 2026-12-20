#ifndef DEGAS_FWPACK_H
#define DEGAS_FWPACK_H

/*
 * Read-only Android partition firmware collector -> XNU "FWPK" (/chosen/memory-map/FirmwarePack).
 * Binary-identical to upstream arm64-opencore fwread.c and hackios-xnu-kernel bsd/dev/board/image.c.
 */

#define DEGAS_FW_PACK_MAGIC   0x4b505746u  /* "FWPK" */
#define DEGAS_FW_NAME_MAX     48u
#define DEGAS_FW_MAX_FILES    128u
#define DEGAS_FW_MAX_WANTS    64u
#define DEGAS_FW_WORK_SIZE    (2ULL << 20) /* 2 MiB EROFS decompression scratch */

struct degas_fw_pack_entry {
	char name[DEGAS_FW_NAME_MAX];
	uint64_t offset;
	uint64_t size;
};

struct degas_fw_found {
	char name[DEGAS_FW_NAME_MAX];
	char vol_name[40];
	uint8_t vol_idx;
	struct fs_node node;
};

struct degas_fw_state {
	const char *slot;
	char wants[DEGAS_FW_MAX_WANTS][DEGAS_FW_NAME_MAX];
	unsigned n_wants;
	struct {
		char name[40];
		struct vol vol;
		struct super_part sp;
		struct fs fs;
		int mounted;
	} vols[6];
	unsigned n_vols;
	struct degas_fw_found found[DEGAS_FW_MAX_FILES];
	unsigned n_found;
	unsigned cur_vol;
	uint8_t *pack_base;
	uint64_t pack_room;
	uint64_t pack_used;
	unsigned packed_files;
	uint8_t *work;
};

static struct degas_fw_state degas_fw;

static void
degas_fw_add_want(const char *pat)
{
	if (degas_fw.n_wants >= DEGAS_FW_MAX_WANTS || pat == NULL || pat[0] == 0)
		return;
	unsigned n = 0;
	while (pat[n] && n + 1 < DEGAS_FW_NAME_MAX) {
		degas_fw.wants[degas_fw.n_wants][n] = pat[n];
		n++;
	}
	degas_fw.wants[degas_fw.n_wants][n] = 0;
	degas_fw.n_wants++;
}

static int
degas_fw_is_wanted(const char *name)
{
	for (unsigned i = 0; i < degas_fw.n_wants; i++) {
		if (fs_match(degas_fw.wants[i], name, 1))
			return 1;
	}
	return 0;
}

static int
degas_fw_walk_cb(void *arg, const char *path, struct fs_node *node)
{
	(void)arg;
	const char *base = path;
	for (const char *c = path; *c; c++) {
		if (*c == '/')
			base = c + 1;
	}
	unsigned len = 0;
	while (base[len])
		len++;
	if (len == 0 || len >= DEGAS_FW_NAME_MAX || node->size == 0 || node->size > (8ULL << 20))
		return 0;
	if (!degas_fw_is_wanted(base))
		return 0;
	for (unsigned i = 0; i < degas_fw.n_found; i++) {
		if (degas_gpt_streq_ci(degas_fw.found[i].name, base))
			return 0;
	}
	if (degas_fw.n_found >= DEGAS_FW_MAX_FILES)
		return 1;
	struct degas_fw_found *f = &degas_fw.found[degas_fw.n_found++];
	memcpy(f->name, base, len + 1);
	memcpy(f->vol_name, degas_fw.vols[degas_fw.cur_vol].name, sizeof(f->vol_name));
	f->vol_idx = (uint8_t)degas_fw.cur_vol;
	f->node = *node;
	return degas_fw.n_found >= DEGAS_FW_MAX_FILES;
}

static void
degas_fw_add_default_wants(void)
{
	/* Exact Xiaomi 14T (degas / MT6897) firmware files verified on ColorOS 16 / HyperOS vendor & odm */
	static const char *const defaults[] = {
		"mali_csffw*",
		"focaltech_ts_fw*",
		"goodix_firmware_degas*",
		"goodix_cfg_group_degas*",
		"aw8697_haptic*",
		"aw882xx_acf*",
		"wifi.cfg",
		"BT_FW.cfg",
		"conninfra.cfg",
		"soc7_0_ram_wmmcu_*",
		"soc7_0_ram_mcu_*",
		"soc7_0_ram_wifi_*",
		"soc7_0_patch_*",
		"soc7_0_ram_bt_*",
	};
	for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
		degas_fw_add_want(defaults[i]);
	}
}

/*
 * Collect firmware files from Android partitions (read-only) into PACK_BASE (PACK_ROOM bytes).
 * Last DEGAS_FW_WORK_SIZE bytes of PACK_BASE..PACK_BASE+PACK_ROOM are used temporarily as EROFS scratch.
 * Returns final pack size in bytes (page-aligned), or 0 if no firmware files were collected.
 */
static uint64_t
degas_fwpack_collect(uint8_t *pack_base, uint64_t pack_room, const char *cmdline,
    const char *extra_patterns, uint32_t extra_len)
{
	static const char *const vol_bases[] = { "odm", "vendor", "vendor_dlkm", "firmware" };
	static const char *const dirs[] = { "/firmware", "/etc/firmware", "/lib/firmware" };

	memset(&degas_fw, 0, sizeof(degas_fw));
	if (pack_base == NULL || pack_room < DEGAS_FW_WORK_SIZE + 0x10000ULL || degas_gpt_count() == 0)
		return 0;

	degas_fw.slot = degas_detect_slot(cmdline);
	degas_fw.pack_base = pack_base;
	degas_fw.pack_room = pack_room - DEGAS_FW_WORK_SIZE;
	degas_fw.work = pack_base + degas_fw.pack_room;

	if (extra_patterns != NULL && extra_len > 0) {
		uint32_t pos = 0;
		while (pos < extra_len) {
			char line[DEGAS_FW_NAME_MAX];
			unsigned k = 0;
			while (pos < extra_len && extra_patterns[pos] != '\n' && extra_patterns[pos] != '\r') {
				if (k + 1 < sizeof(line))
					line[k++] = extra_patterns[pos];
				pos++;
			}
			while (pos < extra_len && (extra_patterns[pos] == '\n' || extra_patterns[pos] == '\r'))
				pos++;
			line[k] = 0;
			if (k > 0 && line[0] != '#')
				degas_fw_add_want(line);
		}
	}
	if (degas_fw.n_wants == 0) {
		degas_fw_add_default_wants();
	}

	for (unsigned i = 0; i < sizeof(vol_bases) / sizeof(vol_bases[0]) && degas_fw.n_vols < 6; i++) {
		unsigned v = degas_fw.n_vols;
		if (degas_vol_open(vol_bases[i], degas_fw.slot, &degas_fw.vols[v].sp,
		    &degas_fw.vols[v].vol, degas_fw.vols[v].name, sizeof(degas_fw.vols[v].name))) {
			if (fs_mount(&degas_fw.vols[v].fs, &degas_fw.vols[v].vol, degas_fw.work, DEGAS_FW_WORK_SIZE) == FS_OK) {
				degas_fw.vols[v].mounted = 1;
				degas_fw.n_vols++;
			}
		}
	}
	if (degas_fw.n_vols == 0)
		return 0;

	for (unsigned v = 0; v < degas_fw.n_vols; v++) {
		degas_fw.cur_vol = v;
		for (unsigned d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
			fs_walk(&degas_fw.vols[v].fs, dirs[d], "*", 2, degas_fw_walk_cb, NULL);
		}
	}
	if (degas_fw.n_found == 0)
		return 0;

	/* Sort so small/essential/Wi-Fi/GPU/config blobs always pack ahead of >1 MiB BT blobs */
	for (unsigned i = 1; i < degas_fw.n_found; i++) {
		struct degas_fw_found key = degas_fw.found[i];
		const char *kn = key.name;
		unsigned kt = (key.node.size > (1ULL << 20)) ? 2u : 1u;
		if (fs_match("*.cfg", kn, 1) || fs_match("mali_csffw*", kn, 1) ||
		    fs_match("soc7_0_ram_wmmcu_*", kn, 1) || fs_match("soc7_0_ram_mcu_*", kn, 1) ||
		    fs_match("soc7_0_ram_wifi_*", kn, 1) || fs_match("soc7_0_patch_*", kn, 1) ||
		    fs_match("conninfra*", kn, 1) || fs_match("wifi*", kn, 1)) {
			kt = 0u;
		}
		unsigned j = i;
		while (j > 0) {
			const struct degas_fw_found *prev = &degas_fw.found[j - 1u];
			const char *pn = prev->name;
			unsigned pt = (prev->node.size > (1ULL << 20)) ? 2u : 1u;
			if (fs_match("*.cfg", pn, 1) || fs_match("mali_csffw*", pn, 1) ||
			    fs_match("soc7_0_ram_wmmcu_*", pn, 1) || fs_match("soc7_0_ram_mcu_*", pn, 1) ||
			    fs_match("soc7_0_ram_wifi_*", pn, 1) || fs_match("soc7_0_patch_*", pn, 1) ||
			    fs_match("conninfra*", pn, 1) || fs_match("wifi*", pn, 1)) {
				pt = 0u;
			}
			if (pt < kt || (pt == kt && prev->node.size <= key.node.size)) {
				break;
			}
			degas_fw.found[j] = degas_fw.found[j - 1u];
			j--;
		}
		degas_fw.found[j] = key;
	}

	uint64_t hdr_bytes = 16ULL + (uint64_t)degas_fw.n_found * sizeof(struct degas_fw_pack_entry);
	uint64_t used = (hdr_bytes + 4095ULL) & ~4095ULL;
	if (used > degas_fw.pack_room)
		return 0;

	memset(pack_base, 0, (size_t)used);
	struct degas_fw_pack_entry *entries = (struct degas_fw_pack_entry *)(pack_base + 16);
	unsigned packed = 0;

	for (unsigned i = 0; i < degas_fw.n_found; i++) {
		uint64_t at = (used + 4095ULL) & ~4095ULL;
		uint64_t sz = degas_fw.found[i].node.size;
		if (at > degas_fw.pack_room || sz > degas_fw.pack_room - at)
			continue;
		struct fs *fsp = &degas_fw.vols[degas_fw.found[i].vol_idx].fs;
		if (fs_read(fsp, &degas_fw.found[i].node, 0, sz, pack_base + at) != (int64_t)sz)
			continue;
		memset(&entries[packed], 0, sizeof(entries[packed]));
		unsigned nlen = 0;
		while (degas_fw.found[i].name[nlen] && nlen + 1 < DEGAS_FW_NAME_MAX) {
			entries[packed].name[nlen] = degas_fw.found[i].name[nlen];
			nlen++;
		}
		entries[packed].offset = at;
		entries[packed].size = sz;
		packed++;
		used = at + sz;
	}

	if (packed == 0)
		return 0;

	uint32_t magic = DEGAS_FW_PACK_MAGIC;
	uint32_t count = packed;
	memcpy(pack_base + 0, &magic, 4);
	memcpy(pack_base + 4, &count, 4);
	degas_fw.packed_files = packed;
	degas_fw.pack_used = (used + 4095ULL) & ~4095ULL;
	return degas_fw.pack_used;
}

#endif /* DEGAS_FWPACK_H */
