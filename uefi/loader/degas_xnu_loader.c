/*
 * HakiOS-degas MT6897 (Xiaomi 14T) Physical UEFI XNU Loader (degas_xnu_loader.efi)
 *
 * Built with -mstrict-align -mgeneral-regs-only -ffreestanding.
 * - Live UEFI GOP preservation (1220x2712, pitch 4992, 0xfcc2f000 on Mu degas)
 * - Live CNTFRQ_EL0 (13000000 Hz on MT6897)
 * - Dynamic largest 32 MiB-aligned EfiConventionalMemory window selection (high RAM on degas)
 * - Live FDT /reserved-memory parser for runtime ramoops console PA/size override
 * - Payload loading from:
 *     (1) runtime physical buffer (PAYLOAD_BASE, if mapped in memory map)
 *     (2) ESP FAT file (\hakios\payload.bin / .bin.gz / \EFI\hakios\payload.bin)
 *         via EFI_SIMPLE_FILE_SYSTEM_PROTOCOL
 *     (3) embedded payload linked into the EFI image
 *   Supporting raw XNUP, XNUZ (LZ4 block + CRC32), and RFC 1952 Gzip-compressed XNUP.
 * - Exact MT6897 Apple Binary DeviceTree (GICv3 0x0c400000/0x0c440000 2 MiB, 8 CPUs 4E+4P,
 *   psci-method="smc", darwin-board="degas-mt6897", /chosen/hakios,ramoops-console)
 * - 1152-byte Darwin 27 struct boot_args -> ExitBootServices() -> EL1 MMU-off handoff.
 */
#include "efi.h"
#include "src/xnu.h"
#include "src/base.c"

#ifndef PAYLOAD_BASE
#define PAYLOAD_BASE     0xF0000000ULL
#endif
#ifndef PAYLOAD_MAX_SIZE
#define PAYLOAD_MAX_SIZE 0x08000000ULL
#endif

#include "src/conventions.h"
#include "src/console.c"
struct identity_prop {
	const char *name;
	unsigned offset, length;
};

#include "src/devicetree.c"
#include "src/nvram.c"
#include "src/unit.c"
#include "decompress.h"
#include "v080/fs/volume.h"
#include "v080/fs/lz4.c"
#include "v080/fs/super.c"
#include "v080/fs/slot.c"
#include "v080/fs/ext4.c"
#include "v080/fs/erofs.c"
#include "v080/fs/fsfat.c"
#include "v080/fs/exfat.c"
#include "v080/fs/volume.c"
#include "v080/fs/degas_gpt.h"
#include "v080/fs/degas_fwpack.h"
#if !DEGAS_QEMU_TEST
#include "v080/usb/degas_usb.h"
#include "v080/usb/degas_adb.h"
#endif

_Static_assert(BOOT_LINE_LENGTH == 1024, "Darwin 27 BOOT_LINE_LENGTH");
_Static_assert(sizeof(struct boot_args) == 1152, "Darwin 27 struct boot_args size");
_Static_assert(offsetof(struct boot_args, video) == 40, "video offset");
_Static_assert(offsetof(struct boot_args, deviceTreeP) == 96, "deviceTreeP offset");
_Static_assert(offsetof(struct boot_args, deviceTreeLength) == 104, "deviceTreeLength offset");
_Static_assert(offsetof(struct boot_args, commandLine) == 108, "commandLine offset");
_Static_assert(offsetof(struct boot_args, bootFlags) == 1136, "bootFlags offset");
_Static_assert(offsetof(struct boot_args, memSizeActual) == 1144, "memSizeActual offset");

#ifndef DEGAS_QEMU_TEST
#define DEGAS_QEMU_TEST 0
#endif

#ifndef DEGAS_QEMU_RAMOOPS
#define DEGAS_QEMU_RAMOOPS 1
#endif

#ifndef DEGAS_QEMU_NO_UART
#define DEGAS_QEMU_NO_UART 0
#endif

#define EFI_NOT_FOUND   (EFI_ERROR_BIT | 14)
#define ALL_HANDLES     0
#define UART_PHANDLE    0x75617274u

/* Real Xiaomi 14T (degas, MT6897) constants */
#define MT6897_IO_BASE           0x0c000000ULL
#define MT6897_IO_SIZE           0x11000000ULL
#define MT6897_GICD_OFF          0x00400000ULL /* 0x0c400000 */
#define MT6897_GICD_SIZE         0x00040000ULL
#define MT6897_GICR_OFF          0x00440000ULL /* 0x0c440000 */
#define MT6897_GICR_SIZE         0x00200000ULL /* 2 MiB: covers 8 cores at 128K or 256K VLPIS stride */
#define MT6897_RAMOOPS_PA_DEF     0x480af000ULL
#define MT6897_RAMOOPS_SIZE_DEF   0x00040000ULL
#define MT6897_PERSIST_PA_DEF     0x137000000ULL
#define MT6897_PERSIST_SIZE_DEF   0x00100000ULL
#define MT6897_CPU_COUNT         8u
#define MT6897_CORE_SHIFT        8u
#define MT6897_SMALL_CORES_MASK  0x0Fu /* cores 0..3 = A510 (E), cores 4..7 = A715 (P) */
#define MT6897_DEFAULT_CMDLINE   "cpus=8 rd=md0 root_apfs=ufs_darwin mtk_ufs=1 mtk_buttons=1 mtk_touch=1 mtk_mali=3 mtk_mali_opp=20 mtk_mali_async=1 mtk_mali_idle_ms=250 mtk_cpufreq=3 mtk_wifi=1 gpu=1 metal=1 poster_collections=1 fb_filter=0 fb_calm_hz=60 arcturus_hud=0 backlight=2 bl_backend=soft launchd_unsecure_cache=1 bigcore=1 serial=0 debug=0x8"

#if DEGAS_QEMU_TEST
#define QEMU_IO_BASE      0x08000000ULL
#define QEMU_IO_SIZE      0x08000000ULL
#define QEMU_GIC_DIST     0x08000000ULL
#define QEMU_GIC_REDIST   0x080A0000ULL
#define QEMU_UART_BASE    0x09000000ULL
#define FW_CFG_BASE       0x09020000ULL
#define FW_CFG_FILE_DIR   0x19
#define FW_CFG_DMA_SELECT 0x08
#define FW_CFG_DMA_WRITE  0x10
#define QEMU_FB_WIDTH     800u
#define QEMU_FB_HEIGHT    600u
#define QEMU_TIMEOUT_SCALE 20u
#ifndef DEGAS_QEMU_CPUS
#define DEGAS_QEMU_CPUS   8u
#endif
#define QEMU_DEFAULT_CMDLINE "-v cpus=8 rd=md0 console_screen=1 serial=3 debug=0x8"
#endif

/* UEFI protocols needed for ESP FAT payload loading & FDT configuration table lookup */
#define EFI_LOADED_IMAGE_GUID \
	{ 0x5b1b31a1u, 0x9562u, 0x11d2u, { 0x8eu, 0x3fu, 0x00u, 0xa0u, 0xc9u, 0x69u, 0x72u, 0x3bu } }
#define EFI_SIMPLE_FS_GUID \
	{ 0x964e5b22u, 0x6459u, 0x11d2u, { 0x8eu, 0x39u, 0x00u, 0xa0u, 0xc9u, 0x69u, 0x72u, 0x3bu } }
#define EFI_FILE_INFO_GUID \
	{ 0x09576e92u, 0x6d3fu, 0x11d2u, { 0x8eu, 0x39u, 0x00u, 0xa0u, 0xc9u, 0x69u, 0x72u, 0x3bu } }
#define EFI_DTB_TABLE_GUID \
	{ 0xb1b621d5u, 0xf19cu, 0x41a5u, { 0x83u, 0x0bu, 0xd9u, 0x15u, 0x2cu, 0x69u, 0xaau, 0xe0u } }

#define EFI_FILE_MODE_READ 0x0000000000000001ULL

typedef struct {
	uint32_t revision;
	uint32_t pad0;
	efi_handle parent_handle;
	efi_system_table *system_table;
	efi_handle device_handle;
	efi_device_path *file_path;
	void *reserved;
	uint32_t load_options_size;
	uint32_t pad1;
	void *load_options;
	void *image_base;
	uint64_t image_size;
	uint32_t image_code_type;
	uint32_t image_data_type;
	void *unload;
} efi_loaded_image;

typedef struct efi_file_protocol {
	uint64_t revision;
	efi_status (EFIAPI *open)(struct efi_file_protocol *self, struct efi_file_protocol **new_handle,
	    const char16 *file_name, uint64_t open_mode, uint64_t attributes);
	efi_status (EFIAPI *close)(struct efi_file_protocol *self);
	efi_status (EFIAPI *del)(struct efi_file_protocol *self);
	efi_status (EFIAPI *read)(struct efi_file_protocol *self, uint64_t *buffer_size, void *buffer);
	efi_status (EFIAPI *write)(struct efi_file_protocol *self, uint64_t *buffer_size, void *buffer);
	efi_status (EFIAPI *get_position)(struct efi_file_protocol *self, uint64_t *position);
	efi_status (EFIAPI *set_position)(struct efi_file_protocol *self, uint64_t position);
	efi_status (EFIAPI *get_info)(struct efi_file_protocol *self, const efi_guid *info_type,
	    uint64_t *buffer_size, void *buffer);
	void *set_info;
	void *flush;
} efi_file_protocol;

typedef struct efi_simple_fs {
	uint64_t revision;
	efi_status (EFIAPI *open_volume)(struct efi_simple_fs *self, efi_file_protocol **root);
} efi_simple_fs;

typedef struct {
	uint64_t size;
	uint64_t file_size;
	uint64_t physical_size;
	struct efi_time create_time;
	struct efi_time last_access_time;
	struct efi_time mod_time;
	uint64_t attribute;
	char16 file_name[1];
} efi_file_info;

typedef efi_status (EFIAPI *connect_controller_fn)(
	efi_handle controller,
	efi_handle *driver_image,
	void *remaining_device_path,
	uint8_t recursive
);

typedef struct {
	uint8_t blue;
	uint8_t green;
	uint8_t red;
	uint8_t reserved;
} efi_gop_blt_pixel;

typedef efi_status (EFIAPI *efi_gop_blt_fn)(
	efi_gop *self,
	efi_gop_blt_pixel *blt_buffer,
	uint32_t blt_operation,
	uint64_t source_x,
	uint64_t source_y,
	uint64_t dest_x,
	uint64_t dest_y,
	uint64_t width,
	uint64_t height,
	uint64_t delta
);

struct handoff_params {
	uint64_t entry_pa;
	uint64_t ba_pa;
	uint64_t kern_lo;
	uint64_t kern_hi;
	uint64_t pram_lo;
	uint64_t pram_hi;
	uint64_t fb_lo;
	uint64_t fb_hi;
	uint64_t ramoops_lo;
	uint64_t ramoops_hi;
	uint64_t dt_lo;
	uint64_t dt_hi;
};
_Static_assert(offsetof(struct handoff_params, dt_lo) == 80, "handoff_params dt_lo offset");
_Static_assert(offsetof(struct handoff_params, dt_hi) == 88, "handoff_params dt_hi offset");

__attribute__((noreturn)) extern void handoff_el1(const struct handoff_params *params);

extern const uint8_t degas_embedded_payload_start[];
extern const uint8_t degas_embedded_payload_end[];

struct payload_info {
	const uint8_t *kernel;
	uint32_t kernel_size;
	const uint8_t *ramdisk;
	uint32_t ramdisk_size;
	const char *cmdline;
	uint64_t forced_base;
	uint64_t resident_rd;
	const uint8_t *resident;
	uint32_t resident_size;
	const uint8_t *identity;
	uint32_t identity_size;
	const uint8_t *logo;
	uint32_t logo_size;
	const char *firmware;
	uint32_t firmware_size;
};

/* ---- Identity blob (IDNT v1, ported from upstream identity_given.c) ---- */
#define IDENTITY_BLOB_MAGIC 0x544e4449u /* "IDNT" */
#define IDENTITY_SECTIONS   4u
#define IDENTITY_MAX_PROPS  128u
#define IDENTITY_MOST       0x8000u

struct identity_set {
	const struct identity_prop *props;
	uint32_t count;
	const unsigned char *data;
};

struct identity_view {
	const char *platform;
	uint32_t width, height, scale;
	struct identity_set root, product, haptics, camera;
	int given;
};

static struct identity_prop identity_given_props[IDENTITY_SECTIONS][IDENTITY_MAX_PROPS];

static uint32_t
identity_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int
identity_terminated(const uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (p[i] == 0) {
			return i > 0;
		}
	}
	return 0;
}

static int
identity_from_blob(const uint8_t *blob, uint32_t size, struct identity_view *v)
{
	struct identity_set *sets[IDENTITY_SECTIONS];
	uint32_t at = 12u + 32u + 12u + 4u * IDENTITY_SECTIONS;
	uint32_t count[IDENTITY_SECTIONS], width, height, scale;
	struct identity_view read;

	if (blob == NULL || size < at || size > IDENTITY_MOST ||
	    identity_u32(blob) != IDENTITY_BLOB_MAGIC || identity_u32(blob + 4) != 1u ||
	    identity_u32(blob + 8) != size || !identity_terminated(blob + 12, 32u)) {
		return 0;
	}
	width = identity_u32(blob + 44);
	height = identity_u32(blob + 48);
	scale = identity_u32(blob + 52);
	if (width == 0 || height == 0 || scale == 0 || scale > 4u) {
		return 0;
	}
	memset(&read, 0, sizeof(read));
	sets[0] = &read.root;
	sets[1] = &read.product;
	sets[2] = &read.haptics;
	sets[3] = &read.camera;
	for (uint32_t s = 0; s < IDENTITY_SECTIONS; s++) {
		count[s] = identity_u32(blob + 56u + 4u * s);
		if (count[s] == 0 || count[s] > IDENTITY_MAX_PROPS) {
			return 0;
		}
	}
	for (uint32_t s = 0; s < IDENTITY_SECTIONS; s++) {
		for (uint32_t i = 0; i < count[s]; i++) {
			uint32_t length;
			if (size - at < 36u || !identity_terminated(blob + at, 32u)) {
				return 0;
			}
			length = identity_u32(blob + at + 32u);
			if (length > size - at - 36u) {
				return 0;
			}
			identity_given_props[s][i].name = (const char *)(blob + at);
			identity_given_props[s][i].offset = at + 36u;
			identity_given_props[s][i].length = length;
			at += 36u + ((length + 3u) & ~3u);
			if (at > size) {
				return 0;
			}
		}
		*sets[s] = (struct identity_set){ identity_given_props[s], count[s], blob };
	}
	if (at != size) {
		return 0;
	}
	read.platform = (const char *)(blob + 12);
	read.width = width;
	read.height = height;
	read.scale = scale;
	read.given = 1;
	*v = read;
	return 1;
}

static efi_gop *GOP;
static struct {
	uint64_t base;
	uint32_t width, height, stride;
} SCREEN;
static uint64_t win_base, win_size;
static uint64_t pay_buf_lo, pay_buf_hi;

/* ---- HKLOGO2 boot logo (ported from upstream run.c) ---- */
static uint32_t
boot_logo_bar_y(const uint8_t *logo, uint32_t size)
{
	uint32_t w = 0, h = 0, y0 = 0;
	if (logo == NULL || size < 16u || memcmp(logo, "HKLOGO2", 8) != 0 || SCREEN.base == 0) {
		return 0;
	}
	memcpy(&w, logo + 8, 4);
	memcpy(&h, logo + 12, 4);
	if (w == 0 || h == 0 || w > SCREEN.width || h * 2u > SCREEN.height ||
	    (uint64_t)w * (uint64_t)h * 4ULL > (uint64_t)(size - 16u)) {
		print("DEGAS_BOOTLOGO_SKIP %dx%d screen=%dx%d\n",
		    (uint64_t)w, (uint64_t)h, (uint64_t)SCREEN.width, (uint64_t)SCREEN.height);
		return 0;
	}
	y0 = (SCREEN.height - h) / 2u;
	return y0 + h + h / 3u;
}

static void
draw_boot_logo(const uint8_t *logo, uint32_t size)
{
	uint32_t w = 0, h = 0, x0 = 0, y0 = 0;
	uint8_t *fb = (uint8_t *)(uintptr_t)SCREEN.base;
	if (logo == NULL || size < 16u || memcmp(logo, "HKLOGO2", 8) != 0 || SCREEN.base == 0) {
		return;
	}
	memcpy(&w, logo + 8, 4);
	memcpy(&h, logo + 12, 4);
	if (w == 0 || h == 0 || w > SCREEN.width || h * 2u > SCREEN.height ||
	    (uint64_t)w * (uint64_t)h * 4ULL > (uint64_t)(size - 16u)) {
		return;
	}
	x0 = (SCREEN.width - w) / 2u;
	y0 = (SCREEN.height - h) / 2u;
	screen_quiet = 1;
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		memset(fb + (uint64_t)y * SCREEN.stride, 0, (size_t)SCREEN.width * 4u);
	}
	for (uint32_t y = 0; y < h; y++) {
		memcpy(fb + (uint64_t)(y0 + y) * SCREEN.stride + (uint64_t)x0 * 4u,
		    logo + 16u + (uint64_t)y * (uint64_t)w * 4ULL, (size_t)w * 4u);
	}
	flush_dcache(SCREEN.base, SCREEN.base + (uint64_t)SCREEN.stride * (uint64_t)SCREEN.height);
}


static uint32_t
rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int
guid_eq(const efi_guid *a, const efi_guid *b)
{
	if (a->a != b->a || a->b != b->b || a->c != b->c) {
		return 0;
	}
	for (int i = 0; i < 8; i++) {
		if (a->d[i] != b->d[i]) {
			return 0;
		}
	}
	return 1;
}

static int
str_has_prefix(const char *s, const char *p)
{
	while (*p) {
		if (*s++ != *p++) {
			return 0;
		}
	}
	return 1;
}

static int
str_contains(const char *hay, const char *needle)
{
	size_t nlen = str_len(needle);
	if (nlen == 0) {
		return 1;
	}
	for (const char *c = hay; *c; c++) {
		size_t i = 0;
		while (i < nlen && c[i] == needle[i]) {
			i++;
		}
		if (i == nlen) {
			return 1;
		}
	}
	return 0;
}

static int
has_token_prefix(const char *line, const char *prefix, int exact)
{
	size_t plen = str_len(prefix);
	for (const char *c = line; *c; c++) {
		if (c != line && c[-1] != ' ') {
			continue;
		}
		size_t i = 0;
		while (i < plen && c[i] == prefix[i]) {
			i++;
		}
		if (i == plen) {
			if (!exact || c[plen] == '\0' || c[plen] == ' ') {
				return 1;
			}
		}
	}
	return 0;
}

static uint32_t
parse_token_u32(const char *line, const char *key, uint32_t fallback)
{
	size_t klen = str_len(key);
	for (const char *c = line; *c; c++) {
		if (c != line && c[-1] != ' ') {
			continue;
		}
		size_t i = 0;
		while (i < klen && c[i] == key[i]) {
			i++;
		}
		if (i == klen && c[klen] >= '0' && c[klen] <= '9') {
			uint32_t v = 0;
			const char *d = c + klen;
			while (*d >= '0' && *d <= '9') {
				v = v * 10u + (uint32_t)(*d - '0');
				d++;
			}
			return v;
		}
	}
	return fallback;
}

static int
append_str(char *dst, uint32_t *pos, uint32_t max_len, const char *src)
{
	for (const char *c = src; *c; c++) {
		if (*pos >= max_len - 1) {
			return 0;
		}
		dst[(*pos)++] = *c;
	}
	dst[*pos] = '\0';
	return 1;
}

static unsigned
hex_digit(char c)
{
	if (c >= '0' && c <= '9') return (unsigned)(c - '0');
	if (c >= 'a' && c <= 'f') return (unsigned)(c - 'a' + 10);
	if (c >= 'A' && c <= 'F') return (unsigned)(c - 'A' + 10);
	return 16u;
}

static uint64_t
parse_hex_u64(const char *s)
{
	uint64_t v = 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	for (; *s && hex_digit(*s) < 16u; s++) {
		v = (v << 4) | hex_digit(*s);
	}
	return v;
}

/* ---- Display initialization (live GOP on degas; optional ramfb ONLY in QEMU test) ---- */

static void
connect_all_controllers(void)
{
	uint64_t count = 0;
	efi_handle *handles = NULL;
	connect_controller_fn cc = (connect_controller_fn)BS->connect_controller;

	if (cc == NULL) {
		return;
	}
	if (!EFI_ERROR(BS->locate_handle_buffer(ALL_HANDLES, NULL, NULL, &count, &handles)) && handles != NULL) {
		for (uint64_t i = 0; i < count; i++) {
			cc(handles[i], NULL, NULL, 1);
		}
		BS->free_pool(handles);
	}
}

#if DEGAS_QEMU_TEST
static void
fw_cfg_read(void *buf, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		((uint8_t *)buf)[i] = *(volatile uint8_t *)FW_CFG_BASE;
	}
}

static int
init_ramfb_fwcfg(uint32_t width, uint32_t height)
{
	static struct {
		uint64_t addr;
		uint32_t fourcc, flags, width, height, stride;
	} __attribute__((packed)) cfg;
	static struct {
		uint32_t control, length;
		uint64_t address;
	} dma;
	struct {
		uint32_t size;
		uint16_t select, reserved;
		char name[56];
	} file;
	uint32_t count = 0, sel = 0;
	uint64_t fb = 0;
	uint64_t bytes = (uint64_t)width * 4ULL * (uint64_t)height;

	*(volatile uint16_t *)(FW_CFG_BASE + 8) = __builtin_bswap16(FW_CFG_FILE_DIR);
	fw_cfg_read(&count, sizeof(count));
	count = __builtin_bswap32(count);
	for (uint32_t i = 0; i < count && i < 256 && sel == 0; i++) {
		fw_cfg_read(&file, sizeof(file));
		if (str_eq(file.name, "etc/ramfb")) {
			sel = __builtin_bswap16(file.select);
		}
	}
	if (sel == 0) {
		return 0;
	}
	if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, (bytes + 0xFFFULL) >> 12, &fb))) {
		return 0;
	}
	memset((void *)(uintptr_t)fb, 0, (size_t)bytes);
	cfg.addr = __builtin_bswap64(fb);
	cfg.fourcc = __builtin_bswap32(0x34325258u); /* XR24 */
	cfg.flags = 0;
	cfg.width = __builtin_bswap32(width);
	cfg.height = __builtin_bswap32(height);
	cfg.stride = __builtin_bswap32(width * 4u);
	dma.control = __builtin_bswap32((sel << 16) | FW_CFG_DMA_SELECT | FW_CFG_DMA_WRITE);
	dma.length = __builtin_bswap32(sizeof(cfg));
	dma.address = __builtin_bswap64((uint64_t)(uintptr_t)&cfg);
	*(volatile uint64_t *)(FW_CFG_BASE + 16) = __builtin_bswap64((uint64_t)(uintptr_t)&dma);

	SCREEN.base = fb;
	SCREEN.width = width;
	SCREEN.height = height;
	SCREEN.stride = width * 4u;
	print("DEGAS_RAMFB_OK %dx%d stride=%d fb=%x\n",
	    (uint64_t)SCREEN.width, (uint64_t)SCREEN.height, (uint64_t)SCREEN.stride, SCREEN.base);
	return 1;
}
#endif

static void
init_display(void)
{
	static const efi_guid gop_guid = EFI_GOP_GUID;

	GOP = NULL;
	memset(&SCREEN, 0, sizeof(SCREEN));

	if (EFI_ERROR(BS->locate_protocol(&gop_guid, NULL, (void **)&GOP)) || GOP == NULL) {
		connect_all_controllers();
		if (EFI_ERROR(BS->locate_protocol(&gop_guid, NULL, (void **)&GOP))) {
			GOP = NULL;
		}
	}

	if (GOP != NULL && GOP->mode != NULL && GOP->mode->info != NULL && GOP->mode->fb_base != 0) {
		/* Preserve live Mu GOP mode on degas (e.g. 1220x2712, pitch 4992, 0xfcc2f000) */
		SCREEN.base = GOP->mode->fb_base;
		SCREEN.width = GOP->mode->info->width;
		SCREEN.height = GOP->mode->info->height;
		SCREEN.stride = GOP->mode->info->pixels_per_scanline * 4u;
		print("DEGAS_GOP_OK %dx%d stride=%d fb=%x fmt=%d\n",
		    (uint64_t)SCREEN.width, (uint64_t)SCREEN.height,
		    (uint64_t)SCREEN.stride, SCREEN.base, (uint64_t)GOP->mode->info->pixel_format);
		return;
	}

#if DEGAS_QEMU_TEST
	if (init_ramfb_fwcfg(QEMU_FB_WIDTH, QEMU_FB_HEIGHT)) {
		return;
	}
#endif
	print("DEGAS_DISPLAY_NONE\n");
}

/* ---- Live FDT /reserved-memory parser for runtime ramoops console PA/size override ---- */

#define FDT_MAGIC      0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_NOP        4U
#define FDT_END        9U

static uint64_t
fdt_read_cells(const uint8_t *p, uint32_t cells)
{
	uint64_t v = 0;
	for (uint32_t i = 0; i < cells; i++) {
		v = (v << 32) | (uint64_t)rd_be32(p + i * 4u);
	}
	return v;
}

static int
parse_fdt_ramoops(const uint8_t *fdt, uint64_t *out_pa, uint64_t *out_sz)
{
	if (fdt == NULL) {
		return 0;
	}
	if (rd_be32(fdt + 0) != FDT_MAGIC) {
		return 0;
	}
	uint32_t totalsize = rd_be32(fdt + 4);
	uint32_t off_struct = rd_be32(fdt + 8);
	uint32_t off_strings = rd_be32(fdt + 12);
	uint32_t size_strings = rd_be32(fdt + 32);
	uint32_t size_struct = rd_be32(fdt + 36);

	if (totalsize < 40u || totalsize > 4u * 1024u * 1024u) {
		return 0;
	}
	if (off_struct >= totalsize || off_strings >= totalsize) {
		return 0;
	}
	if (size_struct == 0 || off_struct + size_struct > totalsize) {
		size_struct = totalsize - off_struct;
	}
	if (size_strings == 0 || off_strings + size_strings > totalsize) {
		size_strings = totalsize - off_strings;
	}

	const uint8_t *sp = fdt + off_struct;
	const uint8_t *send = sp + size_struct;
	const char *strtab = (const char *)(fdt + off_strings);

	int depth = 0;
	int in_resmem = 0;
	uint32_t res_ac = 2u, res_sc = 2u;

	int in_cand = 0;
	int cand_matched = 0;
	char cand_name[48];
	uint64_t reg_base = 0, reg_size = 0;
	uint64_t console_sz = 0, ftrace_sz = 0, pmsg_sz = 0;

	cand_name[0] = '\0';

	while (sp + 4 <= send) {
		uint32_t tok = rd_be32(sp);
		sp += 4;
		if (tok == FDT_NOP) {
			continue;
		}
		if (tok == FDT_END) {
			break;
		}
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)sp;
			size_t nlen = 0;
			while (sp + nlen < send && name[nlen] != '\0') {
				nlen++;
			}
			if (sp + nlen >= send) {
				break;
			}
			sp += (nlen + 1u + 3u) & ~3u;
			depth++;
			if (depth == 2 && str_eq(name, "reserved-memory")) {
				in_resmem = 1;
				res_ac = 2u;
				res_sc = 2u;
			} else if (depth == 3 && in_resmem) {
				in_cand = 1;
				cand_matched = (str_has_prefix(name, "ramoops") || str_has_prefix(name, "pstore"));
				reg_base = reg_size = 0;
				console_sz = ftrace_sz = pmsg_sz = 0;
				size_t copy = nlen < sizeof(cand_name) - 1 ? nlen : sizeof(cand_name) - 1;
				memcpy(cand_name, name, copy);
				cand_name[copy] = '\0';
			}
		} else if (tok == FDT_END_NODE) {
			if (depth == 3 && in_cand) {
				if (cand_matched && reg_base != 0 && reg_size >= 0x1000ULL) {
					uint64_t cpa = reg_base;
					uint64_t csz = reg_size;
					if (console_sz >= 0x1000ULL && console_sz <= reg_size &&
					    console_sz + ftrace_sz + pmsg_sz <= reg_size) {
						cpa = reg_base + (reg_size - console_sz - ftrace_sz - pmsg_sz);
						csz = console_sz;
					}
					*out_pa = cpa;
					*out_sz = csz;
					print("DEGAS_FDT_RAMOOPS_OK node=%s pa=%x size=%x\n",
					    cand_name, cpa, csz);
					return 1;
				}
				in_cand = 0;
			} else if (depth == 2 && in_resmem) {
				in_resmem = 0;
			}
			if (depth > 0) {
				depth--;
			}
		} else if (tok == FDT_PROP) {
			if (sp + 8 > send) {
				break;
			}
			uint32_t plen = rd_be32(sp);
			uint32_t nameoff = rd_be32(sp + 4);
			sp += 8;
			const uint8_t *val = sp;
			size_t adv = ((size_t)plen + 3u) & ~3u;
			if (sp + adv > send) {
				break;
			}
			sp += adv;
			if (nameoff >= size_strings) {
				continue;
			}
			const char *pname = strtab + nameoff;
			if (depth == 2 && in_resmem) {
				if (str_eq(pname, "#address-cells") && plen == 4u) {
					uint32_t v = rd_be32(val);
					if (v == 1u || v == 2u) res_ac = v;
				} else if (str_eq(pname, "#size-cells") && plen == 4u) {
					uint32_t v = rd_be32(val);
					if (v == 1u || v == 2u) res_sc = v;
				}
			} else if (depth == 3 && in_cand) {
				if (str_eq(pname, "compatible") && plen > 0) {
					/* compatible is NUL-separated strings */
					for (uint32_t off = 0; off < plen;) {
						const char *s = (const char *)(val + off);
						if (str_contains(s, "ramoops")) {
							cand_matched = 1;
						}
						while (off < plen && val[off] != 0) off++;
						off++;
					}
				} else if (str_eq(pname, "reg") && plen >= (res_ac + res_sc) * 4u) {
					reg_base = fdt_read_cells(val, res_ac);
					reg_size = fdt_read_cells(val + res_ac * 4u, res_sc);
				} else if (str_eq(pname, "console-size") && (plen == 4u || plen == 8u)) {
					console_sz = fdt_read_cells(val, plen / 4u);
				} else if (str_eq(pname, "ftrace-size") && (plen == 4u || plen == 8u)) {
					ftrace_sz = fdt_read_cells(val, plen / 4u);
				} else if (str_eq(pname, "pmsg-size") && (plen == 4u || plen == 8u)) {
					pmsg_sz = fdt_read_cells(val, plen / 4u);
				}
			}
		} else {
			break;
		}
	}
	return 0;
}

static const uint8_t *
find_live_fdt_blob(uint32_t *out_len)
{
	static const efi_guid fdt_guid = EFI_DTB_TABLE_GUID;
	if (ST != NULL && ST->tables != NULL) {
		for (uint64_t i = 0; i < ST->nr_tables; i++) {
			if (guid_eq(&ST->tables[i].guid, &fdt_guid) && ST->tables[i].table != NULL) {
				const uint8_t *t = (const uint8_t *)ST->tables[i].table;
				if (rd_be32(t) == 0xd00dfeedU) {
					uint32_t sz = rd_be32(t + 4);
					if (sz >= 64u && sz <= 0x200000u) {
						if (out_len) *out_len = sz;
						return t;
					}
				}
			}
		}
	}
#if !DEGAS_QEMU_TEST
	/* Mapped in MemoryMapLib.c: LK original merged FDT at 0x47c80000 (512 KiB) */
	{
		const uint8_t *lk = (const uint8_t *)(uintptr_t)0x47c80000ULL;
		if (rd_be32(lk) == 0xd00dfeedU) {
			uint32_t sz = rd_be32(lk + 4);
			if (sz >= 64u && sz <= 0x80000u) {
				if (out_len) *out_len = sz;
				return lk;
			}
		}
	}
#endif
	if (out_len) *out_len = 0;
	return NULL;
}

static int
find_live_fdt_ramoops(uint64_t *out_pa, uint64_t *out_sz)
{
	uint32_t flen = 0;
	const uint8_t *fdt = find_live_fdt_blob(&flen);
	if (fdt != NULL && parse_fdt_ramoops(fdt, out_pa, out_sz)) {
		return 1;
	}
	return 0;
}

/* ---- Payload loading: physical buffer / ESP FAT file / embedded + decompression ---- */

static int
addr_is_mapped_ram(uint64_t addr, uint64_t len)
{
	static uint8_t mbuf[65536];
	uint64_t msz = sizeof(mbuf), mkey = 0, dsz = 0;
	uint32_t dver = 0;

	if (EFI_ERROR(BS->get_memory_map(&msz, mbuf, &mkey, &dsz, &dver)) || dsz < sizeof(efi_memory_descriptor)) {
		return 0;
	}
	for (uint64_t off = 0; off < msz; off += dsz) {
		const efi_memory_descriptor *d = (const efi_memory_descriptor *)(mbuf + off);
		uint64_t lo = d->phys_start;
		uint64_t hi = lo + (d->pages << 12);
		/* Skip MMIO (11), MMIO Port (12), Unusable (8) */
		if (d->type == 8u || d->type == 11u || d->type == 12u) {
			continue;
		}
		if (addr >= lo && addr + len <= hi) {
			return 1;
		}
	}
	return 0;
}

static int
unpack_payload_buffer(const uint8_t *raw, uint64_t raw_len, const uint8_t **out_buf, uint64_t *out_len)
{
	if (raw == NULL || raw_len < 16u) {
		return 0;
	}
	uint32_t magic = rd_le32(raw);

	/* 1. Raw uncompressed XNUP */
	if (magic == PAYLOAD_MAGIC) {
		uint32_t body_sz = rd_le32(raw + 4);
		if (body_sz > PAYLOAD_MAX_SIZE - 8u || (uint64_t)body_sz + 8u > raw_len) {
			print("DEGAS_FAIL_XNUP_LEN body=%x raw=%x\n", (uint64_t)body_sz, raw_len);
			return 0;
		}
		*out_buf = raw;
		*out_len = (uint64_t)body_sz + 8u;
		return 1;
	}

	/* 2. XNUZ (LZ4 raw block + 16-byte header + IEEE CRC32) */
	if (magic == XNUZ_MAGIC) {
		uint32_t uncomp_len = rd_le32(raw + 4);
		uint32_t comp_len = rd_le32(raw + 8);
		uint32_t expect_crc = rd_le32(raw + 12);
		if (uncomp_len < 16u || uncomp_len > PAYLOAD_MAX_SIZE || (uint64_t)comp_len + 16u > raw_len) {
			print("DEGAS_FAIL_XNUZ_HDR uncomp=%x comp=%x raw=%x\n",
			    (uint64_t)uncomp_len, (uint64_t)comp_len, raw_len);
			return 0;
		}
		uint64_t dst_pa = 0;
		uint64_t pages = ((uint64_t)uncomp_len + 0xFFFULL) >> 12;
		if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &dst_pa))) {
			print("DEGAS_FAIL_XNUZ_ALLOC pages=%d\n", pages);
			return 0;
		}
		uint8_t *dst = (uint8_t *)(uintptr_t)dst_pa;
		size_t got = lz4_decompress_block(raw + 16, comp_len, dst, uncomp_len);
		if (got != (size_t)uncomp_len) {
			BS->free_pages(dst_pa, pages);
			print("DEGAS_FAIL_XNUZ_DEC got=%x want=%x\n", (uint64_t)got, (uint64_t)uncomp_len);
			return 0;
		}
		if (expect_crc != 0 && crc32_ieee(dst, got) != expect_crc) {
			BS->free_pages(dst_pa, pages);
			print("DEGAS_FAIL_XNUZ_CRC\n");
			return 0;
		}
		if (rd_le32(dst) != PAYLOAD_MAGIC) {
			BS->free_pages(dst_pa, pages);
			print("DEGAS_FAIL_XNUZ_INNER_MAGIC\n");
			return 0;
		}
		print("DEGAS_XNUZ_DECOMP_OK comp=%d uncomp=%d pa=%x\n",
		    (uint64_t)comp_len, (uint64_t)uncomp_len, dst_pa);
		*out_buf = dst;
		*out_len = uncomp_len;
		return 1;
	}

	/* 3. Standard RFC 1952 Gzip-compressed XNUP */
	if (raw[0] == 0x1Fu && raw[1] == 0x8Bu && raw[2] == 0x08u) {
		size_t doff = 0;
		uint32_t ecrc = 0, esize = 0;
		if (!gzip_parse_header_and_size(raw, (size_t)raw_len, &doff, &ecrc, &esize) ||
		    esize < 16u || esize > PAYLOAD_MAX_SIZE) {
			print("DEGAS_FAIL_GZIP_HDR isize=%x raw=%x\n", (uint64_t)esize, raw_len);
			return 0;
		}
		uint64_t dst_pa = 0;
		uint64_t pages = ((uint64_t)esize + 0xFFFULL) >> 12;
		if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &dst_pa))) {
			print("DEGAS_FAIL_GZIP_ALLOC pages=%d\n", pages);
			return 0;
		}
		uint8_t *dst = (uint8_t *)(uintptr_t)dst_pa;
		size_t got = gzip_decompress(raw, (size_t)raw_len, dst, esize);
		if (got != (size_t)esize) {
			BS->free_pages(dst_pa, pages);
			print("DEGAS_FAIL_GZIP_DEC got=%x want=%x\n", (uint64_t)got, (uint64_t)esize);
			return 0;
		}
		if (rd_le32(dst) != PAYLOAD_MAGIC) {
			BS->free_pages(dst_pa, pages);
			print("DEGAS_FAIL_GZIP_INNER_MAGIC\n");
			return 0;
		}
		print("DEGAS_GZIP_DECOMP_OK comp=%d uncomp=%d pa=%x\n",
		    raw_len, (uint64_t)esize, dst_pa);
		*out_buf = dst;
		*out_len = esize;
		return 1;
	}

	return 0;
}

static int
try_read_file_from_sfs(efi_simple_fs *sfs, const char16 *path, const uint8_t **out_buf, uint64_t *out_len)
{
	static const efi_guid finfo_guid = EFI_FILE_INFO_GUID;
	efi_file_protocol *root = NULL, *file = NULL;

	if (sfs == NULL || sfs->open_volume == NULL) {
		return 0;
	}
	if (EFI_ERROR(sfs->open_volume(sfs, &root)) || root == NULL) {
		return 0;
	}
	if (EFI_ERROR(root->open(root, &file, path, EFI_FILE_MODE_READ, 0)) || file == NULL) {
		root->close(root);
		return 0;
	}

	uint64_t fsize = 0;
	static uint8_t info_buf[512];
	uint64_t info_sz = sizeof(info_buf);
	if (file->get_info != NULL && !EFI_ERROR(file->get_info(file, &finfo_guid, &info_sz, info_buf))) {
		const efi_file_info *fi = (const efi_file_info *)info_buf;
		fsize = fi->file_size;
	} else if (file->set_position != NULL && file->get_position != NULL) {
		if (!EFI_ERROR(file->set_position(file, ~0ULL)) &&
		    !EFI_ERROR(file->get_position(file, &fsize))) {
			file->set_position(file, 0);
		}
	}

	if (fsize < 16u || fsize > PAYLOAD_MAX_SIZE) {
		file->close(file);
		root->close(root);
		return 0;
	}

	uint64_t pages = (fsize + 0xFFFULL) >> 12;
	uint64_t buf_pa = 0;
	if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &buf_pa))) {
		file->close(file);
		root->close(root);
		return 0;
	}

	uint64_t done = 0;
	while (done < fsize) {
		uint64_t chunk = fsize - done;
		efi_status rs = file->read(file, &chunk, (uint8_t *)(uintptr_t)buf_pa + done);
		if (EFI_ERROR(rs) || chunk == 0) {
			BS->free_pages(buf_pa, pages);
			file->close(file);
			root->close(root);
			return 0;
		}
		done += chunk;
	}
	file->close(file);
	root->close(root);

	print("DEGAS_ESP_FILE_READ_OK bytes=%d pa=%x\n", fsize, buf_pa);
	if (!unpack_payload_buffer((const uint8_t *)(uintptr_t)buf_pa, fsize, out_buf, out_len)) {
		BS->free_pages(buf_pa, pages);
		return 0;
	}
	if (*out_buf != (const uint8_t *)(uintptr_t)buf_pa) {
		/* Compressed input was unpacked into a new buffer; free the raw compressed file pages */
		BS->free_pages(buf_pa, pages);
	}
	return 1;
}

static int
load_resident_from_blockio(uint64_t dst_pa, uint64_t want_bytes)
{
	static const efi_guid bio_guid = EFI_BLOCK_IO_GUID;
	static uint8_t hdr[4096] __attribute__((aligned(4096)));

	if (want_bytes < 4096ULL) {
		return 0;
	}
	for (int pass = 0; pass < 2; pass++) {
		if (pass == 1) {
			connect_all_controllers();
		}
		uint64_t count = 0;
		efi_handle *handles = NULL;
		if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &bio_guid, NULL, &count, &handles)) || handles == NULL) {
			continue;
		}
		for (uint64_t i = 0; i < count; i++) {
			efi_block_io *bio = NULL;
			if (EFI_ERROR(BS->handle_protocol(handles[i], &bio_guid, (void **)&bio)) ||
			    bio == NULL || bio->media == NULL || bio->read_blocks == NULL) {
				continue;
			}
			efi_block_media *m = bio->media;
			if (!m->present || m->block_size == 0 || m->block_size > 4096u || (4096u % m->block_size) != 0) {
				continue;
			}
			uint64_t total_bytes = (m->last_block + 1ULL) * (uint64_t)m->block_size;
			if (total_bytes < want_bytes) {
				continue;
			}
			if (EFI_ERROR(bio->read_blocks(bio, m->media_id, 0, sizeof(hdr), hdr))) {
				continue;
			}
			if (rd_le32(hdr + 32u) != 0x4253584Eu) {
				continue;
			}
			print("DEGAS_BLOCKIO_MATCH bs=%d total=%x want=%x dst=%x\n",
			    (uint64_t)m->block_size, total_bytes, want_bytes, dst_pa);
			uint64_t done = 0;
			uint64_t max_chunk = 8ULL * 1024ULL * 1024ULL;
			while (done < want_bytes) {
				uint64_t rem = want_bytes - done;
				uint64_t chunk = rem > max_chunk ? max_chunk : rem;
				chunk = (chunk + (uint64_t)m->block_size - 1ULL) & ~((uint64_t)m->block_size - 1ULL);
				uint64_t lba = done / (uint64_t)m->block_size;
				efi_status rs = bio->read_blocks(bio, m->media_id, lba, chunk, (uint8_t *)(uintptr_t)(dst_pa + done));
				if (EFI_ERROR(rs)) {
					print("DEGAS_BLOCKIO_ERR off=%x st=%x\n", done, rs);
					BS->free_pool(handles);
					return 0;
				}
				done += chunk;
			}
			BS->free_pool(handles);
			print("DEGAS_BLOCKIO_RESIDENT_OK bytes=%x pa=%x\n", want_bytes, dst_pa);
			return 1;
		}
		BS->free_pool(handles);
	}
	return 0;
}

static int
load_payload_from_esp(const uint8_t **out_buf, uint64_t *out_len)
{
	static const efi_guid li_guid = EFI_LOADED_IMAGE_GUID;
	static const efi_guid sfs_guid = EFI_SIMPLE_FS_GUID;
	static const char16 *const paths[] = {
		u"\\hakios\\payload.bin",
		u"\\hakios\\payload.bin.gz",
		u"\\EFI\\hakios\\payload.bin",
	};

	efi_loaded_image *li = NULL;
	if (!EFI_ERROR(BS->handle_protocol(IMAGE, &li_guid, (void **)&li)) && li != NULL && li->device_handle != NULL) {
		efi_simple_fs *sfs = NULL;
		if (!EFI_ERROR(BS->handle_protocol(li->device_handle, &sfs_guid, (void **)&sfs)) && sfs != NULL) {
			for (unsigned p = 0; p < sizeof(paths) / sizeof(paths[0]); p++) {
				if (try_read_file_from_sfs(sfs, paths[p], out_buf, out_len)) {
					return 1;
				}
			}
		}
	}

	for (int pass = 0; pass < 2; pass++) {
		if (pass == 1) {
#ifdef DEGAS_EMBEDDED_PAYLOAD
			break;
#else
			connect_all_controllers();
#endif
		}
		uint64_t count = 0;
		efi_handle *handles = NULL;
		if (!EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &sfs_guid, NULL, &count, &handles)) && handles != NULL) {
			for (uint64_t i = 0; i < count; i++) {
				efi_simple_fs *sfs = NULL;
				if (!EFI_ERROR(BS->handle_protocol(handles[i], &sfs_guid, (void **)&sfs)) && sfs != NULL) {
					for (unsigned p = 0; p < sizeof(paths) / sizeof(paths[0]); p++) {
						if (try_read_file_from_sfs(sfs, paths[p], out_buf, out_len)) {
							BS->free_pool(handles);
							return 1;
						}
					}
				}
			}
			BS->free_pool(handles);
		}
	}
	return 0;
}

static int
load_payload_any(const uint8_t **out_buf, uint64_t *out_len, int *from_fixed_phys)
{
	*from_fixed_phys = 0;

	/* Source 3 (preferred when linked in): Embedded payload inside EFI image (zero extra controller probes) */
	uint64_t emb_len = (uint64_t)(degas_embedded_payload_end - degas_embedded_payload_start);
	if (emb_len >= 16u) {
		if (unpack_payload_buffer(degas_embedded_payload_start, emb_len, out_buf, out_len)) {
			print("DEGAS_PAYLOAD_SOURCE embedded raw=%d unpacked=%d\n", emb_len, *out_len);
			return 1;
		}
	}

	/* Source 1: Runtime-supplied physical buffer at PAYLOAD_BASE (checked via GetMemoryMap first!) */
	if (addr_is_mapped_ram(PAYLOAD_BASE, 0x1000ULL)) {
		const uint8_t *phys = (const uint8_t *)(uintptr_t)PAYLOAD_BASE;
		uint32_t m = rd_le32(phys);
		if (m == PAYLOAD_MAGIC || m == XNUZ_MAGIC ||
		    (phys[0] == 0x1Fu && phys[1] == 0x8Bu && phys[2] == 0x08u)) {
			uint64_t avail = PAYLOAD_MAX_SIZE;
			if (m == PAYLOAD_MAGIC) {
				uint32_t sz = rd_le32(phys + 4);
				if (sz <= PAYLOAD_MAX_SIZE - 8u) {
					avail = (uint64_t)sz + 8u;
				}
			} else if (m == XNUZ_MAGIC) {
				uint32_t csz = rd_le32(phys + 8);
				if (csz <= PAYLOAD_MAX_SIZE - 16u) {
					avail = (uint64_t)csz + 16u;
				}
			}
			if (unpack_payload_buffer(phys, avail, out_buf, out_len)) {
				print("DEGAS_PAYLOAD_SOURCE phys=%x len=%d\n", (uint64_t)PAYLOAD_BASE, *out_len);
				if (*out_buf == phys) {
					*from_fixed_phys = 1;
				}
				return 1;
			}
		}
	}

	/* Source 2: ESP FAT file (\hakios\payload.bin) via EFI_SIMPLE_FILE_SYSTEM_PROTOCOL */
	if (load_payload_from_esp(out_buf, out_len)) {
		print("DEGAS_PAYLOAD_SOURCE esp len=%d\n", *out_len);
		return 1;
	}

	return 0;
}

static int
payload_text_nul(const char *s, uint32_t sz)
{
	for (uint32_t i = 0; i < sz; i++) {
		if (s[i] == '\0') {
			return 1;
		}
	}
	return 0;
}

static int
parse_xnup_buf(const uint8_t *buf, uint64_t buf_len, struct payload_info *pi)
{
	memset(pi, 0, sizeof(*pi));
	pi->cmdline = "";

	if (buf == NULL || buf_len < 8u || rd_le32(buf) != PAYLOAD_MAGIC) {
		return 0;
	}
	uint32_t body_sz = rd_le32(buf + 4);
	if ((uint64_t)body_sz + 8u > buf_len) {
		return 0;
	}

	const uint8_t *p = buf + 8;
	const uint8_t *pend = p + body_sz;

	while ((uint64_t)(pend - p) >= 24u) {
		char name[17];
		memcpy(name, p, 16);
		name[16] = '\0';
		if (name[0] == '\0') {
			break;
		}
		uint32_t esz = rd_le32(p + 16);
		uint64_t left = (uint64_t)(pend - p) - 24u;
		if ((uint64_t)esz > left) {
			return 0;
		}
		const uint8_t *data = p + 24;
		print("DEGAS_XNUP_ENTRY '%s' size=%x\n", name, (uint64_t)esz);

		if (str_eq(name, "kernel")) {
			pi->kernel = data;
			pi->kernel_size = esz;
		} else if (str_eq(name, "ramdisk")) {
			pi->ramdisk = data;
			pi->ramdisk_size = esz;
		} else if (str_eq(name, "cmdline") && payload_text_nul((const char *)data, esz)) {
			pi->cmdline = (const char *)data;
		} else if (str_eq(name, "physbase") && payload_text_nul((const char *)data, esz)) {
			pi->forced_base = parse_hex_u64((const char *)data);
		} else if (str_eq(name, "rdres") && payload_text_nul((const char *)data, esz)) {
			pi->resident_rd = parse_hex_u64((const char *)data);
		} else if (str_eq(name, "resident")) {
			pi->resident = data;
			pi->resident_size = esz;
		} else if (str_eq(name, "identity")) {
			pi->identity = data;
			pi->identity_size = esz;
		} else if (str_eq(name, "bootlogo")) {
			pi->logo = data;
			pi->logo_size = esz;
		} else if (str_eq(name, "firmware")) {
			pi->firmware = (const char *)data;
			pi->firmware_size = esz;
		}
		uint64_t step = 24u + (((uint64_t)esz + 15u) & ~15ULL);
		if (step >= (uint64_t)(pend - p)) {
			break;
		}
		p += step;
	}
	return pi->kernel != NULL;
}

static int
kernel_layout_strict(const uint8_t *k, uint32_t size, uint64_t *vm_lo, uint64_t *vm_hi, uint64_t *entry_va)
{
	struct mach_header_64 mh;
	uint64_t at = sizeof(mh), end;

	*vm_lo = ~0ULL;
	*vm_hi = 0;
	*entry_va = 0;
	if (k == NULL || size < sizeof(mh)) {
		return 0;
	}
	memcpy(&mh, k, sizeof(mh));
	if (mh.magic != MH_MAGIC_64) {
		return 0;
	}
	end = at + mh.sizeofcmds;
	if (end > size) {
		return 0;
	}
	for (uint32_t i = 0; i < mh.ncmds; i++) {
		struct load_command lc;
		if (at + sizeof(lc) > end) {
			return 0;
		}
		memcpy(&lc, k + at, sizeof(lc));
		if (lc.cmdsize < sizeof(lc) || (lc.cmdsize & 7u) != 0 || lc.cmdsize > end - at) {
			return 0;
		}
		if (lc.cmd == LC_SEGMENT_64) {
			struct segment_command_64 sg;
			if (lc.cmdsize < sizeof(sg)) {
				return 0;
			}
			memcpy(&sg, k + at, sizeof(sg));
			if (sg.filesize > sg.vmsize || sg.fileoff > size || sg.filesize > size - sg.fileoff ||
			    sg.vmaddr + sg.vmsize < sg.vmaddr) {
				return 0;
			}
			if (sg.vmsize != 0) {
				if (sg.vmaddr < *vm_lo) *vm_lo = sg.vmaddr;
				if (sg.vmaddr + sg.vmsize > *vm_hi) *vm_hi = sg.vmaddr + sg.vmsize;
			}
		} else if (lc.cmd == LC_UNIXTHREAD) {
			uint64_t pc = 0;
			if (lc.cmdsize < 16u + 33u * 8u) {
				return 0;
			}
			memcpy(&pc, k + at + 16u + 32u * 8u, sizeof(pc));
			*entry_va = pc;
		}
		at += lc.cmdsize;
	}
	return (*vm_hi != 0 && *entry_va >= *vm_lo && *entry_va < *vm_hi);
}

/* ---- Dynamic 32 MiB-aligned EfiConventionalMemory window chooser ---- */

struct excl_span {
	uint64_t lo, hi;
};

static int
choose_window_degas(const struct payload_info *pi, const struct excl_span *excls, unsigned n_excls)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key = 0, desc_size = 0;
	uint32_t desc_ver = 0;
	uint64_t best_base = 0, best_size = 0;

	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver)) ||
	    desc_size < sizeof(efi_memory_descriptor)) {
		print("DEGAS_FAIL_MEMMAP\n");
		return 0;
	}

	for (uint64_t off = 0; off < map_size; off += desc_size) {
		const efi_memory_descriptor *d = (const efi_memory_descriptor *)(map_buf + off);
		if (d->type != EfiConventionalMemory) {
			continue;
		}
		uint64_t lo = d->phys_start;
		uint64_t hi = d->phys_start + (d->pages << 12);

		/* Clip out any exclusion span (fixed payload, framebuffer, ramoops) keeping the larger side */
		for (unsigned e = 0; e < n_excls; e++) {
			uint64_t elo = excls[e].lo;
			uint64_t ehi = excls[e].hi;
			if (elo >= ehi) {
				continue;
			}
			if (lo < ehi && hi > elo) {
				uint64_t below = elo > lo ? elo - lo : 0;
				uint64_t above = hi > ehi ? hi - ehi : 0;
				if (below > above) {
					hi = elo;
				} else {
					lo = ehi;
				}
			}
		}

		lo = (lo + BASE_ALIGN - 1) & ~(BASE_ALIGN - 1);
		hi &= ~(BASE_ALIGN - 1);
		if (hi > lo && hi - lo > best_size) {
			best_base = lo;
			best_size = hi - lo;
		}
	}

	if (pi->forced_base != 0 && (pi->forced_base & (BASE_ALIGN - 1)) == 0) {
		best_base = pi->forced_base;
		if (best_size > MAX_MEM_SIZE) {
			best_size = MAX_MEM_SIZE;
		}
	}
	if (best_size > MAX_MEM_SIZE) {
		best_size = MAX_MEM_SIZE;
	}
	if (best_size == 0) {
		print("DEGAS_FAIL_NO_32M_WINDOW\n");
		return 0;
	}

	uint64_t claim = best_base;
	efi_status s = BS->allocate_pages(AllocateAddress, EfiLoaderData, best_size >> 12, &claim);
	if (EFI_ERROR(s)) {
		print("DEGAS_FAIL_CLAIM base=%x size=%x st=%x\n", best_base, best_size, s);
		return 0;
	}
	win_base = best_base;
	win_size = best_size;
	return 1;
}

static void
fill_entropy(uint8_t *out, unsigned length)
{
	static const efi_guid rng_guid = EFI_RNG_PROTOCOL_GUID;
	efi_rng *rng = NULL;
	uint64_t state = READ_SYSREG(CNTVCT_EL0) ^ 0x44454741535f484BULL;

	if (EFI_ERROR(BS->locate_protocol(&rng_guid, NULL, (void **)&rng)) || rng == NULL ||
	    EFI_ERROR(rng->get_rng(rng, NULL, length, out))) {
		memset(out, 0, length);
	}
	for (unsigned i = 0; i < length; i++) {
		if ((i & 7u) == 0) {
			state ^= READ_SYSREG(CNTVCT_EL0) << 17;
			state = unit_next(&state);
		}
		out[i] ^= (uint8_t)(state >> (8u * (i & 7u)));
	}
}

/* ---- Apple Binary DeviceTree builder (MT6897 real HW / QEMU regression) ---- */

static uint32_t
build_degas_adt(
	uint64_t dt_pa,
	uint64_t dt_max,
	uint64_t phys_base,
	uint64_t rd_pa,
	uint64_t rd_size,
	uint64_t rd1_pa,
	uint64_t rd1_size,
	uint64_t fwpk_pa,
	uint64_t fwpk_size,
	uint64_t pram_base,
	uint64_t this_mpidr,
	uint64_t ramoops_pa,
	uint64_t ramoops_size,
	uint64_t persist_pa,
	uint64_t persist_size,
	const struct identity_view *id,
	const char *cmdline
)
{
	struct dt_writer w = {
		.base = (uint8_t *)(uintptr_t)dt_pa,
		.cur  = (uint8_t *)(uintptr_t)dt_pa,
		.end  = (uint8_t *)(uintptr_t)(dt_pa + dt_max),
		.depth = 0,
		.overflow = 0,
	};
	uint64_t cntfrq = READ_SYSREG(CNTFRQ_EL0);
	uint8_t seed[256];
	uint64_t unit_seed = 0;
	struct unit_identity unit;
	static const uint8_t no_behavior[16];
	static uint8_t nvram_image[NVRAM_BANK_SIZE];

	gamut_p3 = (cmdline != NULL) ? has_token_prefix(cmdline, "gamut=p3", 1) : 0;
	fill_entropy(seed, sizeof(seed));
	if (cmdline == NULL || !unit_seed_from_args(cmdline, &unit_seed)) {
		fill_entropy((uint8_t *)&unit_seed, sizeof(unit_seed));
	}
	unit_from_seed(unit_seed, &unit);
	build_nvram_image(nvram_image);

	dt_begin(&w, "device-tree");
	if (id != NULL && id->given) {
		dt_identity(&w, id->root.props, id->root.count, id->root.data);
		dt_prop_str(&w, "platform-name", id->platform);
	} else {
#if DEGAS_QEMU_TEST
		dt_prop_str(&w, "platform-name", "qemu-virt");
		dt_prop_str(&w, "model", "Xiaomi 14T (degas-qemu-test)");
		dt_prop_str(&w, "compatible", "qemu,virt");
#else
		dt_prop_str(&w, "platform-name", "degas-mt6897");
		dt_prop_str(&w, "model", "Xiaomi 14T (degas, MT6897)");
		dt_prop_str(&w, "compatible", "xiaomi,degas");
#endif
	}
	dt_prop_padded(&w, "serial-number", unit.serial, 32);
	dt_prop_padded(&w, "mlb-serial-number", unit.mlb, 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	/* 1. /chosen */
	dt_begin(&w, "chosen");
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", phys_base);
	dt_prop_u64(&w, "dram-size", win_size);
	dt_prop_u32(&w, "debug-enabled", 1);
	dt_prop_u32(&w, "display-scale", (id != NULL && id->given) ? id->scale : 2u);
	{
		uint32_t disp_size[2] = {
			(id != NULL && id->given) ? id->width : (SCREEN.width ? SCREEN.width : 1220u),
			(id != NULL && id->given) ? id->height : (SCREEN.height ? SCREEN.height : 2712u),
		};
		dt_prop(&w, "display-size", disp_size, sizeof(disp_size));
	}
	dt_prop_u32(&w, "display-rotation", 0);
#if DEGAS_QEMU_TEST
	dt_prop_str(&w, "psci-method", "hvc");
#else
	dt_prop_str(&w, "psci-method", "smc");
#endif
	dt_prop_str(&w, "darwin-board", "degas-mt6897");
	if (ramoops_pa != 0 && ramoops_size >= 0x1000ULL) {
		uint64_t ramoops_prop[2] = { ramoops_pa, ramoops_size };
		dt_prop(&w, "hakios,ramoops-console", ramoops_prop, sizeof(ramoops_prop));
	}
	if (persist_pa != 0 && persist_size >= 0x1000ULL) {
		uint64_t persist_prop[2] = { persist_pa, persist_size };
		dt_prop(&w, "hakios,persist-log", persist_prop, sizeof(persist_prop));
	}
	{
		uint64_t epoch = firmware_epoch();
		if (epoch != 0) {
			dt_prop_u64(&w, "boot-epoch", epoch);
		}
	}
	dt_prop_u64(&w, "unique-chip-id", unit.ecid);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "mac-address-wifi0", unit.wifi_address, sizeof(unit.wifi_address));
	dt_prop(&w, "mac-address-bluetooth0", unit.bluetooth_address, sizeof(unit.bluetooth_address));
	dt_prop(&w, "boot-manifest-hash", unit.manifest_hash, sizeof(unit.manifest_hash));
	dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
	dt_prop_u32(&w, "certificate-production-status", 1);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	dt_prop_str(&w, "crypto-hash-method", "sha2-384");
	dt_prop_u32(&w, "security-domain", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));

	dt_begin(&w, "manifest-properties");
	dt_end(&w);

	dt_begin(&w, "memory-map");
	{
		int pivot_md1 = (cmdline != NULL) && has_token_prefix(cmdline, "root_apfs=md1", 1);
		if (rd_size != 0 && rd1_size != 0 && pivot_md1) {
			uint64_t first[2] = { rd_pa, rd_size };
			uint64_t second[2] = { rd1_pa, rd1_size };
			dt_prop(&w, "RAMDisk", first, sizeof(first));
			dt_prop(&w, "RAMDisk1", second, sizeof(second));
		} else {
			if (rd_size != 0 || rd1_size != 0) {
				uint64_t first[2] = {
					rd1_size != 0 ? rd1_pa : rd_pa,
					rd1_size != 0 ? rd1_size : rd_size,
				};
				dt_prop(&w, "RAMDisk", first, sizeof(first));
			}
			if (rd_size != 0 && rd1_size != 0) {
				uint64_t second[2] = { rd_pa, rd_size };
				dt_prop(&w, "RAMDisk1", second, sizeof(second));
			}
		}
		if (fwpk_pa != 0 && fwpk_size >= 4096ULL) {
			uint64_t fwprop[2] = { fwpk_pa, fwpk_size };
			dt_prop(&w, "FirmwarePack", fwprop, sizeof(fwprop));
		}
	}
	dt_end(&w);

#if DEGAS_QEMU_TEST
	dt_begin(&w, "machine-timeouts");
	dt_prop_u32(&w, "global-scale", QEMU_TIMEOUT_SCALE);
	dt_end(&w);
#else
	dt_begin(&w, "machine-timeouts");
	dt_prop_u32(&w, "global-scale", 2u);
	dt_end(&w);
#endif
	dt_end(&w); /* /chosen */

	/* 2. /defaults */
	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
#if DEGAS_QEMU_TEST && !DEGAS_QEMU_NO_UART
	dt_prop_u32(&w, "serial-device", UART_PHANDLE);
#endif
	dt_end(&w);

	/* 3. /product + /product/haptics */
	dt_begin(&w, "product");
	if (id != NULL && id->given) {
		dt_identity(&w, id->product.props, id->product.count, id->product.data);
		dt_begin(&w, "haptics");
		dt_identity(&w, id->haptics.props, id->haptics.count, id->haptics.data);
		dt_end(&w);
	} else {
#if DEGAS_QEMU_TEST
		dt_prop_str(&w, "product-name", "QEMU-virt");
#else
		dt_prop_str(&w, "product-name", "Xiaomi 14T");
#endif
		dt_begin(&w, "haptics");
		dt_prop_u32(&w, "closed-loop", 1);
		dt_end(&w);
	}
	dt_end(&w);

	/* 4. /buttons */
	dt_begin(&w, "buttons");
	dt_prop_u32(&w, "home-button-type", 2);
	dt_prop_u32(&w, "opposed-power-vol-buttons", 1);
	dt_end(&w);

	/* 5. /options */
	dt_begin(&w, "options");
	dt_end(&w);

	/* 6. /pram */
	{
		uint64_t pram_reg[2] = { pram_base, PANIC_LOG_SIZE };
		dt_begin(&w, "pram");
		dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
		dt_end(&w);
	}

	/* 7. /cpus */
	dt_begin(&w, "cpus");
#if DEGAS_QEMU_TEST
	{
		/* QEMU virt SMP topology: DEGAS_QEMU_CPUS cores (MPIDR 0..N-1), mirroring MT6897 4E+4P when N==8 */
		uint32_t qcount = DEGAS_QEMU_CPUS;
		uint32_t order[8];
		uint32_t n = 0;
		uint32_t boot_mpidr = (uint32_t)(this_mpidr & 0xFFFFFFu);
		if (qcount < 1u) qcount = 1u;
		if (qcount > 8u) qcount = 8u;
		order[n++] = (boot_mpidr < qcount) ? boot_mpidr : 0u;
		for (uint32_t c = 0; c < qcount; c++) {
			if (c != order[0]) {
				order[n++] = c;
			}
		}
		for (uint32_t i = 0; i < qcount; i++) {
			char name[5] = { 'c', 'p', 'u', (char)('0' + i), '\0' };
			int is_small = (qcount >= 8u) && (order[i] < 4u);
			dt_begin(&w, name);
			dt_prop_str(&w, "device_type", "cpu");
			dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
			dt_prop_u32(&w, "reg", order[i]);
			dt_prop_u32(&w, "cpu-id", i);
			dt_prop_u64(&w, "timebase-frequency", cntfrq);
			dt_prop_u64(&w, "fixed-frequency", cntfrq);
			dt_prop_u64(&w, "clock-frequency", is_small ? 2200000000ULL : 3350000000ULL);
			dt_prop_u64(&w, "bus-frequency", 100000000ULL);
			dt_prop_u64(&w, "memory-frequency", 100000000ULL);
			dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
			if (is_small) {
				dt_prop_u32(&w, "small-core", 1);
				dt_prop_u32(&w, "cluster-type", 'E');
			} else {
				dt_prop_u32(&w, "cluster-type", 'P');
			}
			dt_end(&w);
		}
	}
#else
	{
		/* Exact MT6897 topology: 8 cores MPIDR 0x000..0x700 (core_shift=8), 4x A510 (E) + 4x A715 (P) */
		uint32_t order[MT6897_CPU_COUNT];
		uint32_t n = 0;
		uint32_t boot_mpidr = (uint32_t)(this_mpidr & 0xFFFFFFu);
		int boot_in_list = 0;
		for (uint32_t c = 0; c < MT6897_CPU_COUNT; c++) {
			if ((c << MT6897_CORE_SHIFT) == boot_mpidr) {
				boot_in_list = 1;
				break;
			}
		}
		order[n++] = boot_in_list ? boot_mpidr : 0x000u;
		for (uint32_t c = 0; c < MT6897_CPU_COUNT; c++) {
			uint32_t m = c << MT6897_CORE_SHIFT;
			if (m != order[0]) {
				order[n++] = m;
			}
		}
		for (uint32_t i = 0; i < MT6897_CPU_COUNT; i++) {
			char name[5] = { 'c', 'p', 'u', (char)('0' + i), '\0' };
			uint32_t core_idx = (order[i] >> MT6897_CORE_SHIFT) & 0xFFu;
			int is_small = (core_idx < 32u) && ((MT6897_SMALL_CORES_MASK & (1u << core_idx)) != 0);

			dt_begin(&w, name);
			dt_prop_str(&w, "device_type", "cpu");
			dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
			dt_prop_u32(&w, "reg", order[i]);
			dt_prop_u32(&w, "cpu-id", i);
			dt_prop_u64(&w, "timebase-frequency", cntfrq);
			dt_prop_u64(&w, "fixed-frequency", cntfrq);
			dt_prop_u64(&w, "clock-frequency", is_small ? 2200000000ULL : 3350000000ULL);
			dt_prop_u64(&w, "bus-frequency", 100000000ULL);
			dt_prop_u64(&w, "memory-frequency", 100000000ULL);
			dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
			if (is_small) {
				dt_prop_u32(&w, "small-core", 1);
				dt_prop_u32(&w, "cluster-type", 'E');
			} else {
				dt_prop_u32(&w, "cluster-type", 'P');
			}
			dt_end(&w);
		}
	}
#endif
	dt_end(&w); /* /cpus */

	/* 8. /arm-io */
	dt_begin(&w, "arm-io");
#if DEGAS_QEMU_TEST
	dt_prop_str(&w, "device_type", "qemu-virt");
	{
		uint64_t ranges[3] = { 0ULL, QEMU_IO_BASE, QEMU_IO_SIZE };
		dt_prop(&w, "ranges", ranges, sizeof(ranges));
	}
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	{
		uint64_t gic_reg[4] = {
			QEMU_GIC_DIST - QEMU_IO_BASE, 0x10000ULL,
			QEMU_GIC_REDIST - QEMU_IO_BASE, 0x200000ULL,
		};
		dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	}
	dt_end(&w);

#if !DEGAS_QEMU_NO_UART
	dt_begin(&w, "uart0");
	dt_prop_str(&w, "device_type", "uart");
	dt_prop_str(&w, "compatible", "arm,pl011");
	dt_prop_u32(&w, "AAPL,phandle", UART_PHANDLE);
	{
		uint64_t uart_reg[2] = { QEMU_UART_BASE - QEMU_IO_BASE, 0x1000ULL };
		dt_prop(&w, "reg", uart_reg, sizeof(uart_reg));
	}
	dt_prop_u32(&w, "boot-console", 1);
	dt_end(&w);
#endif
#else
	dt_prop_str(&w, "device_type", "degas-mt6897");
	{
		uint64_t ranges[3] = { 0ULL, MT6897_IO_BASE, MT6897_IO_SIZE };
		dt_prop(&w, "ranges", ranges, sizeof(ranges));
	}
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	{
		uint64_t gic_reg[4] = {
			MT6897_GICD_OFF, MT6897_GICD_SIZE,
			MT6897_GICR_OFF, MT6897_GICR_SIZE,
		};
		dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	}
	dt_end(&w);

	dt_begin(&w, "ufs");
	dt_prop_str(&w, "device_type", "ufshci");
	dt_prop_str(&w, "compatible", "mediatek,mt6897-ufshci");
	{
		uint64_t ufs_reg[2] = { 0x052b0000ULL, 0x00003000ULL };
		dt_prop(&w, "reg", ufs_reg, sizeof(ufs_reg));
	}
	dt_prop_u32(&w, "ufs-irq", 200u);
	{
		uint64_t ufs_dma[2] = { 0x44470000ULL, 0x00010000ULL };
		dt_prop(&w, "dma-region", ufs_dma, sizeof(ufs_dma));
	}
	dt_prop_u32(&w, "read-only", 1u);
	dt_end(&w);
#endif
	dt_end(&w); /* /arm-io */
	dt_end(&w); /* /device-tree */

	if (w.overflow || w.depth != 0) {
		return 0;
	}
	return (uint32_t)(w.cur - w.base);
}


#if !DEGAS_QEMU_TEST
/* Hardware-verified MT6897 PMIF SWINF2 read-only byte helper (matches PmicRead.h) */
static int
degas_pmic_read_keys(uint32_t *out_val)
{
	const uint64_t pmif = 0x1cc04000ULL;
	if ((*(volatile uint32_t *)(uintptr_t)(pmif + 0u) & 1u) == 0) {
		return 0;
	}
	for (unsigned i = 0; i < 500; i++) {
		if (((*(volatile uint32_t *)(uintptr_t)(pmif + 0x8a8u) >> 1) & 7u) == 0) break;
		BS->stall(10);
		if (i == 499) return 0;
	}
	*(volatile uint32_t *)(uintptr_t)(pmif + 0x880u) = 0xc0000000u | (4u << 24) | 0x1eu;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (unsigned i = 0; i < 500; i++) {
		if (((*(volatile uint32_t *)(uintptr_t)(pmif + 0x8a8u) >> 1) & 7u) == 6u) break;
		BS->stall(10);
		if (i == 499) return 0;
	}
	uint32_t v = *(volatile uint32_t *)(uintptr_t)(pmif + 0x894u) & 0xffu;
	*(volatile uint32_t *)(uintptr_t)(pmif + 0x8a4u) = 1u;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (unsigned i = 0; i < 500; i++) {
		if (((*(volatile uint32_t *)(uintptr_t)(pmif + 0x8a8u) >> 1) & 7u) == 0) {
			*out_val = v;
			return 1;
		}
		BS->stall(10);
	}
	return 0;
}

/* Volume key pressed check (GPIO 0x10005210 bit 0 == 0 OR PMIC key bit 3 == 0) */
static int
degas_hw_vol_held(void)
{
	uint32_t gpio_in = *(volatile uint32_t *)(uintptr_t)0x10005210ULL;
	if ((gpio_in & 1u) == 0) {
		return 1;
	}
	uint32_t pmic_k = 0xffu;
	if (degas_pmic_read_keys(&pmic_k) && ((pmic_k & 0x08u) == 0)) {
		return 1;
	}
	return 0;
}

/* Power key pressed check (PMIC SID4 0x1e bit 1 == 0) */
static int
degas_hw_pwr_held(void)
{
	uint32_t pmic_k = 0xffu;
	return degas_pmic_read_keys(&pmic_k) && ((pmic_k & 0x02u) == 0);
}

static const char *
degas_adb_cb_log(uint32_t *out_len)
{
	*out_len = log_len;
	return log_buf;
}

static const uint8_t *
degas_adb_cb_fdt(uint32_t *out_len)
{
	return find_live_fdt_blob(out_len);
}

static void
degas_adb_cb_memmap(void (*emit)(const char *s, uint32_t len))
{
	static uint8_t mbuf[65536];
	uint64_t msz = sizeof(mbuf), mkey = 0, dsz = 0;
	uint32_t dver = 0;
	if (EFI_ERROR(BS->get_memory_map(&msz, mbuf, &mkey, &dsz, &dver)) || dsz == 0) {
		static const char err[] = "get_memory_map failed\n";
		emit(err, sizeof(err) - 1);
		return;
	}
	for (uint64_t off = 0; off + dsz <= msz; off += dsz) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(mbuf + off);
		char line[96];
		format_into(line, sizeof(line), "type=%d pa=0x%x pages=0x%x (%d MB)\n",
		    (uint64_t)d->type, d->phys_start, d->pages, (d->pages << 12) >> 20);
		uint32_t l = 0;
		while (line[l]) l++;
		emit(line, l);
	}
}

static void
degas_adb_cb_reboot(const char *mode)
{
	degas_usb_stop();
	if (ST != NULL && ST->rt != NULL && ST->rt->reset_system != NULL) {
		int rtype = (mode != NULL && str_eq(mode, "off")) ? 2 : 0; /* 2=EfiResetShutdown, 0=EfiResetCold */
		ST->rt->reset_system(rtype, EFI_SUCCESS, 0, NULL);
	}
}

static int
degas_adb_cb_start_key(void)
{
	static uint32_t pwr_ticks = 0;
	if (degas_hw_pwr_held()) {
		if (++pwr_ticks >= 40u) {
			pwr_ticks = 0;
			return 1;
		}
	} else {
		pwr_ticks = 0;
	}
	return 0;
}


#if !DEGAS_QEMU_TEST
/* Print live FDT USB / T-PHY nodes (from LK FDT at 0x47c80000) for hardware diagnostics */
static void
degas_print_live_usb_fdt(void)
{
	uint32_t flen = 0;
	const uint8_t *fdt = find_live_fdt_blob(&flen);
	if (fdt == NULL || flen < 40u || rd_be32(fdt) != 0xd00dfeedU) {
		print("DEGAS_USB_FDT none\n");
		return;
	}
	uint32_t off_struct = rd_be32(fdt + 8);
	uint32_t off_strings = rd_be32(fdt + 12);
	uint32_t size_strings = rd_be32(fdt + 32);
	uint32_t size_struct = rd_be32(fdt + 36);
	if ((uint64_t)off_struct + size_struct > flen || (uint64_t)off_strings + size_strings > flen) {
		return;
	}
	const uint8_t *sp = fdt + off_struct;
	const uint8_t *send = sp + size_struct;
	const char *strtab = (const char *)(fdt + off_strings);

	int depth = 0;
	int match_depth = 0;
	char node_name[64];
	char compat[48];
	uint64_t reg0 = 0, reg1 = 0;
	uint32_t phandle = 0, phys0 = 0, phys1 = 0;
	unsigned printed = 0;
	node_name[0] = 0;
	compat[0] = 0;

	while (sp + 4 <= send && printed < 8u) {
		uint32_t tok = rd_be32(sp);
		sp += 4;
		if (tok == FDT_NOP) continue;
		if (tok == FDT_END) break;
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)sp;
			size_t nlen = 0;
			while (sp + nlen < send && name[nlen] != 0) nlen++;
			if (sp + nlen >= send) break;
			sp += (nlen + 1u + 3u) & ~3u;
			depth++;
			if (str_contains(name, "usb0@") || str_contains(name, "t-phy") ||
			    str_contains(name, "u2phy") || str_contains(name, "usb-phy") ||
			    str_contains(name, "ssusb")) {
				if (match_depth != 0 && printed < 8u) {
					print("USB_DT %s reg=%x/%x ph=%x phys=%x/%x %s\n",
					    node_name, reg0, reg1, (uint64_t)phandle,
					    (uint64_t)phys0, (uint64_t)phys1, compat);
					printed++;
				}
				match_depth = depth;
				size_t cp = nlen < sizeof(node_name) - 1 ? nlen : sizeof(node_name) - 1;
				memcpy(node_name, name, cp);
				node_name[cp] = 0;
				compat[0] = 0;
				reg0 = reg1 = 0;
				phandle = phys0 = phys1 = 0;
			}
		} else if (tok == FDT_END_NODE) {
			if (match_depth != 0 && depth == match_depth) {
				print("USB_DT %s reg=%x/%x ph=%x phys=%x/%x %s\n",
				    node_name, reg0, reg1, (uint64_t)phandle,
				    (uint64_t)phys0, (uint64_t)phys1, compat);
				printed++;
				match_depth = 0;
			}
			if (depth > 0) depth--;
		} else if (tok == FDT_PROP) {
			if (sp + 8 > send) break;
			uint32_t plen = rd_be32(sp);
			uint32_t nameoff = rd_be32(sp + 4);
			sp += 8;
			const uint8_t *val = sp;
			size_t adv = ((size_t)plen + 3u) & ~3u;
			if (sp + adv > send) break;
			sp += adv;
			if (match_depth == 0 || depth != match_depth || nameoff >= size_strings) continue;
			const char *pname = strtab + nameoff;
			if (str_eq(pname, "reg") && plen >= 16u) {
				reg0 = fdt_read_cells(val, 2u);
				reg1 = fdt_read_cells(val + 8u, 2u);
			} else if (str_eq(pname, "reg") && plen == 8u) {
				reg0 = rd_be32(val);
				reg1 = rd_be32(val + 4u);
			} else if (str_eq(pname, "phandle") && plen == 4u) {
				phandle = rd_be32(val);
			} else if (str_eq(pname, "phys") && plen >= 4u) {
				phys0 = rd_be32(val);
				if (plen >= 12u) phys1 = rd_be32(val + 8u);
			} else if (str_eq(pname, "compatible") && plen > 0u) {
				size_t cp = plen < sizeof(compat) - 1 ? plen : sizeof(compat) - 1;
				memcpy(compat, val, cp);
				compat[cp] = 0;
			}
		} else {
			break;
		}
	}
}
#endif

static void
degas_adb_cb_ui(const char *msg)
{
	print("%s\n", msg);
}
#endif

efi_status EFIAPI
efi_main(efi_handle image, efi_system_table *st)
{
	static uint8_t ebs_map_buf[65536];
	static struct handoff_params hp;
	struct payload_info pi;
	const uint8_t *xnu_payload = NULL;
	uint64_t xnu_payload_len = 0;
	int from_fixed_phys = 0;
	uint64_t vm_lo = ~0ULL, vm_hi = 0, entry_va = 0;
	uint64_t ramoops_pa = 0, ramoops_size = 0;
	uint64_t persist_pa = 0, persist_size = 0;

	if (st == NULL || st->bs == NULL || st->con_out == NULL) {
		return EFI_ERROR_BIT | 21;
	}

	ST = st;
	BS = st->bs;
	IMAGE = image;

	BS->set_watchdog_timer(0, 0, 0, NULL);
	print("DEGAS_LOADER_START CurrentEL=%d CNTFRQ=%d\n",
	    READ_SYSREG(CurrentEL) >> 2, READ_SYSREG(CNTFRQ_EL0));

	/* 1. Discover live UEFI GOP display (never alter Mu mode on degas) */
	init_display();

	/* 2. Determine ramoops console PA & size (live FDT /reserved-memory override -> default) */
#if DEGAS_QEMU_TEST
	if (find_live_fdt_ramoops(&ramoops_pa, &ramoops_size)) {
		/* FDT explicitly provided ramoops */
	} else if (DEGAS_QEMU_RAMOOPS) {
		/*
		 * Carve 256 KiB + 16 KiB pad in QEMU DRAM and pick a 4 KiB-aligned PA
		 * with sub-16K offset 0x3000 (matching real degas 0x480af000 alignment!).
		 */
		uint64_t raw_pa = 0;
		uint64_t alloc_sz = MT6897_RAMOOPS_SIZE_DEF + 0x4000ULL;
		if (!EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, alloc_sz >> 12, &raw_pa))) {
			memset((void *)(uintptr_t)raw_pa, 0, (size_t)alloc_sz);
			uint64_t base16k = (raw_pa + 0x3FFFULL) & ~0x3FFFULL;
			ramoops_pa = (base16k - raw_pa >= 0x1000ULL) ? (base16k - 0x1000ULL) : (base16k + 0x3000ULL);
			if (ramoops_pa + MT6897_RAMOOPS_SIZE_DEF > raw_pa + alloc_sz) {
				ramoops_pa = raw_pa;
			}
			ramoops_size = MT6897_RAMOOPS_SIZE_DEF;
		}
	}
#else
	ramoops_pa = MT6897_RAMOOPS_PA_DEF;
	ramoops_size = MT6897_RAMOOPS_SIZE_DEF;
	(void)find_live_fdt_ramoops(&ramoops_pa, &ramoops_size);
#endif
#if DEGAS_QEMU_TEST
	{
		uint64_t p_raw = 0;
		uint64_t p_sz = 0x40000ULL;
		if (!EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, p_sz >> 12, &p_raw))) {
			memset((void *)(uintptr_t)p_raw, 0, (size_t)p_sz);
			persist_pa = p_raw;
			persist_size = p_sz;
		}
	}
#else
	persist_pa = MT6897_PERSIST_PA_DEF;
	persist_size = MT6897_PERSIST_SIZE_DEF;
#endif
	print("DEGAS_RAMOOPS_CFG pa=%x size=%x persist=%x+%x\n", ramoops_pa, ramoops_size, persist_pa, persist_size);

	/* 2b. Scan read-only GPT partitions (whole-disk LUN2 UFS or QEMU test disk) */
	unsigned gpt_n = degas_gpt_scan_efi();
#if DEGAS_QEMU_TEST
	if (gpt_n == 0) {
		connect_all_controllers();
		gpt_n = degas_gpt_scan_efi();
	}
#endif
	const char *active_slot = degas_detect_slot("");
	print("DEGAS_GPT_SCAN parts=%d slot=%s\n", (uint64_t)gpt_n, active_slot[0] ? active_slot : "none");

	static char adb_extra_args[256];
	adb_extra_args[0] = 0;
#if !DEGAS_QEMU_TEST
	/* 2c. Enter native UEFI ADB over MT6897 MTU3 PIO when Volume key is held */
	if (degas_hw_vol_held()) {
		static struct degas_adb_env env;
		memset(&env, 0, sizeof(env));
		env.get_log = degas_adb_cb_log;
		env.get_fdt = degas_adb_cb_fdt;
		env.print_memmap = degas_adb_cb_memmap;
		env.reboot = degas_adb_cb_reboot;
		env.check_start_key = degas_adb_cb_start_key;
		env.status_ui = degas_adb_cb_ui;
		env.slot = active_slot;
		env.fb_w = SCREEN.width;
		env.fb_h = SCREEN.height;
		env.ramoops_base = ramoops_pa;
		env.ramoops_size = ramoops_size;
		env.persist_base = persist_pa;
		env.persist_size = persist_size;

		uint64_t push_pa = 0, fw_pa = 0;
		uint64_t push_pages = (32ULL << 20) >> 12;
		if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, push_pages, &push_pa))) {
			push_pages = (16ULL << 20) >> 12;
			if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, push_pages, &push_pa))) {
				push_pa = 0;
				push_pages = 0;
			}
		}
		env.push_buf = (uint8_t *)(uintptr_t)push_pa;
		env.push_cap = push_pages << 12;

		uint64_t fw_pages = (16ULL << 20) >> 12;
		if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, fw_pages, &fw_pa))) {
			fw_pages = (8ULL << 20) >> 12;
			if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, fw_pages, &fw_pa))) {
				fw_pages = (2ULL << 20) >> 12;
				if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, fw_pages, &fw_pa))) {
					fw_pa = 0;
					fw_pages = 0;
				}
			}
		}
		if (fw_pa != 0) {
			env.fs_work = (uint8_t *)(uintptr_t)fw_pa;
			env.fs_work_size = fw_pages << 12;
		}

		degas_print_live_usb_fdt();
		print("DEGAS_UEFI_ADB_ENTER push_mb=%d gpt=%d slot=%s\n",
		    env.push_cap >> 20, (uint64_t)gpt_n, active_slot[0] ? active_slot : "none");
		(void)degas_adb_run(&env);

		if (env.extra_boot_args[0] != 0) {
			memcpy(adb_extra_args, env.extra_boot_args, sizeof(adb_extra_args));
		}
		if (env.pushed_size > 0 && env.push_buf != NULL) {
			if (unpack_payload_buffer(env.push_buf, env.pushed_size, &xnu_payload, &xnu_payload_len)) {
				print("DEGAS_ADB_PUSH_PAYLOAD_OK bytes=%x\n", xnu_payload_len);
			}
		}
		if (fw_pa != 0) {
			BS->free_pages(fw_pa, fw_pages);
		}
	}
#endif

	/* 3. Load payload (pushed RAM / physical buffer / ESP FAT \hakios\payload.bin / embedded; raw/XNUZ/gzip) */
	if (xnu_payload == NULL && !load_payload_any(&xnu_payload, &xnu_payload_len, &from_fixed_phys)) {
		print("DEGAS_FAIL_NO_PAYLOAD\n");
		return EFI_ERROR_BIT | 14;
	}
	if (!parse_xnup_buf(xnu_payload, xnu_payload_len, &pi)) {
		print("DEGAS_FAIL_XNUP_PARSE\n");
		return EFI_ERROR_BIT | 2;
	}
	if (!kernel_layout_strict(pi.kernel, pi.kernel_size, &vm_lo, &vm_hi, &entry_va) ||
	    vm_lo < KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET || entry_va == 0) {
		print("DEGAS_FAIL_MACHO_LAYOUT\n");
		return EFI_ERROR_BIT | 2;
	}
	print("DEGAS_PAYLOAD_OK va=%x..%x entry=%x kern=%d rd=%d rdres=%x id=%d logo=%d\n",
	    vm_lo, vm_hi, entry_va, (uint64_t)pi.kernel_size, (uint64_t)pi.ramdisk_size,
	    pi.resident_rd, (uint64_t)pi.identity_size, (uint64_t)pi.logo_size);

	struct identity_view id;
	memset(&id, 0, sizeof(id));
	if (pi.identity != NULL && pi.identity_size != 0) {
		if (identity_from_blob(pi.identity, pi.identity_size, &id)) {
			print("DEGAS_IDENTITY_OK platform=%s disp=%dx%d scale=%d root=%d prod=%d\n",
			    id.platform, (uint64_t)id.width, (uint64_t)id.height, (uint64_t)id.scale,
			    (uint64_t)id.root.count, (uint64_t)id.product.count);
		} else {
			print("DEGAS_FAIL_IDENTITY_BAD size=%d\n", (uint64_t)pi.identity_size);
			return EFI_ERROR_BIT | 2;
		}
	}

#if DEGAS_QEMU_TEST
	if (id.given) {
		uint32_t rfb_w = id.width;
		uint32_t rfb_h = id.height <= 2048u ? id.height : 2048u;
		if (rfb_w > 0 && rfb_h > 0 && rfb_w <= 2048u && init_ramfb_fwcfg(rfb_w, rfb_h)) {
			GOP = NULL;
		}
	}
#endif

	pay_buf_lo = (uint64_t)(uintptr_t)xnu_payload;
	pay_buf_hi = pay_buf_lo + xnu_payload_len;

	uint64_t fb_lo = SCREEN.base;
	uint64_t fb_hi = SCREEN.base != 0 ? SCREEN.base + (uint64_t)SCREEN.stride * (uint64_t)SCREEN.height : 0;

	/* 4. Choose largest 32 MiB-aligned EfiConventionalMemory window clear of payload/FB/ramoops/UFS DMA */
	struct excl_span excls[8];
	unsigned n_excls = 0;
	if (from_fixed_phys) {
		excls[n_excls++] = (struct excl_span){ PAYLOAD_BASE, PAYLOAD_BASE + PAYLOAD_MAX_SIZE };
	} else {
		excls[n_excls++] = (struct excl_span){ pay_buf_lo & ~0xFFFULL, (pay_buf_hi + 0xFFFULL) & ~0xFFFULL };
	}
	if (fb_lo != 0 && fb_hi > fb_lo) {
		excls[n_excls++] = (struct excl_span){ fb_lo & ~0xFFFULL, (fb_hi + 0xFFFULL) & ~0xFFFULL };
	}
	if (ramoops_pa != 0 && ramoops_size != 0) {
		excls[n_excls++] = (struct excl_span){ ramoops_pa & ~0xFFFULL, (ramoops_pa + ramoops_size + 0xFFFULL) & ~0xFFFULL };
	}
	if (persist_pa != 0 && persist_size != 0) {
		excls[n_excls++] = (struct excl_span){ persist_pa & ~0xFFFULL, (persist_pa + persist_size + 0xFFFULL) & ~0xFFFULL };
	}
	excls[n_excls++] = (struct excl_span){ 0x44470000ULL, 0x44480000ULL };

	if (!choose_window_degas(&pi, excls, n_excls) || (win_base & (BASE_ALIGN - 1)) != 0 ||
	    win_size <= PANIC_LOG_RESERVE) {
		print("DEGAS_FAIL_WINDOW\n");
		return EFI_ERROR_BIT | 9;
	}

	uint64_t phys_base = win_base;
	uint64_t slide = phys_base - KERNEL_VIRT_BASE;
	uint64_t kern_lo = vm_lo + slide;
	uint64_t kern_hi = (vm_hi + slide + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t entry_pa = entry_va + slide;
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t rd1_pa = 0, rd1_size = 0;
	int rd_resident = 0;
	uint64_t resident_rd_size = 0;

	if (pi.resident_rd != 0) {
		if (pi.resident_rd > win_size || RESIDENT_RD_OFFSET + pi.resident_rd > win_size) {
			print("DEGAS_FAIL_RDRES_FIT rdres=%x win=%x\n", pi.resident_rd, win_size);
			return EFI_ERROR_BIT | 9;
		}
		resident_rd_size = pi.resident_rd;
	} else if (pi.resident != NULL && pi.resident_size != 0) {
		if (RESIDENT_RD_OFFSET + (uint64_t)pi.resident_size > win_size) {
			print("DEGAS_FAIL_RESIDENT_FIT size=%x win=%x\n", (uint64_t)pi.resident_size, win_size);
			return EFI_ERROR_BIT | 9;
		}
		uint64_t dst = phys_base + RESIDENT_RD_OFFSET;
		uint64_t dst_sz = ((uint64_t)pi.resident_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		memcpy((void *)(uintptr_t)dst, pi.resident, (size_t)pi.resident_size);
		flush_dcache(dst, dst + dst_sz);
		resident_rd_size = pi.resident_size;
	}

	if (resident_rd_size != 0) {
		uint64_t res_pa = phys_base + RESIDENT_RD_OFFSET;
		uint64_t res_size = (resident_rd_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		if (kern_hi + rd_size > res_pa) {
			print("DEGAS_FAIL_RESIDENT_OVERLAP kern_rd_end=%x res_pa=%x\n", kern_hi + rd_size, res_pa);
			return EFI_ERROR_BIT | 9;
		}
		uint32_t apfs_magic = rd_le32((const uint8_t *)(uintptr_t)(res_pa + 32u));
		if (apfs_magic != 0x4253584Eu && pi.resident_rd != 0) {
			if (load_resident_from_blockio(res_pa, pi.resident_rd)) {
#if !DEGAS_QEMU_TEST
				flush_dcache(res_pa, res_pa + res_size);
#endif
				apfs_magic = rd_le32((const uint8_t *)(uintptr_t)(res_pa + 32u));
			}
		}
		print("DEGAS_RESIDENT_OK pa=%x size=%x apfs_magic=%x\n", res_pa, res_size, (uint64_t)apfs_magic);
		if (apfs_magic != 0x4253584Eu) {
			print("DEGAS_FAIL_RESIDENT_MAGIC pa=%x magic=%x\n", res_pa, (uint64_t)apfs_magic);
			return EFI_ERROR_BIT | 2;
		}
		if (rd_size == 0) {
			rd_pa = res_pa;
			rd_size = res_size;
			rd_resident = 1;
		} else {
			rd1_pa = res_pa;
			rd1_size = res_size;
		}
	}

	uint64_t pram_base = PANIC_LOG_BASE;
	uint64_t fwpk_pa = rd1_size != 0 ? (rd1_pa + rd1_size) : (rd_pa + rd_size);
	uint64_t fwpk_size = 0;
	if (degas_gpt_count() > 0 && fwpk_pa + DEGAS_FW_WORK_SIZE + 0x100000ULL + 0x4000000ULL < pram_base) {
		uint64_t avail = pram_base - 0x4000000ULL - 0x100000ULL - fwpk_pa;
		uint64_t fwpk_room = avail > (32ULL << 20) ? (32ULL << 20) : avail;
		uint64_t got_fw = degas_fwpack_collect((uint8_t *)(uintptr_t)fwpk_pa, fwpk_room,
		    pi.cmdline, pi.firmware, pi.firmware_size);
		if (got_fw >= 4096ULL) {
			fwpk_size = (got_fw + PAGE_SIZE_MAX - 1ULL) & ~(PAGE_SIZE_MAX - 1ULL);
			print("DEGAS_FWPACK_OK files=%d bytes=%x pa=%x slot=%s\n",
			    (uint64_t)degas_fw.packed_files, fwpk_size, fwpk_pa,
			    degas_fw.slot && degas_fw.slot[0] ? degas_fw.slot : "none");
		}
	}

	uint64_t dt_pa = fwpk_pa + fwpk_size;
	uint64_t dt_max = 0x10000ULL;
	uint64_t ba_pa = dt_pa + dt_max;
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	if (kern_lo < phys_base || (!rd_resident && kern_hi > rd_pa) || top > pram_base ||
	    win_size < (top - phys_base) + 0x4000000ULL) {
		print("DEGAS_FAIL_FIT win_size=%x kern=%x..%x top=%x pram=%x\n",
		    win_size, kern_lo, kern_hi, top, pram_base);
		return EFI_ERROR_BIT | 9;
	}
	print("DEGAS_WINDOW_OK win=%x size=%x kern=%x..%x rd=%x+%x rd1=%x+%x pram=%x\n",
	    win_base, win_size, kern_lo, kern_hi, rd_pa, rd_size, rd1_pa, rd1_size, pram_base);

	/* 5. Load Mach-O64 LC_SEGMENT_64 segments (strict-align safe memcpy) */
	{
		struct mach_header_64 mh;
		memcpy(&mh, pi.kernel, sizeof(mh));
		uint64_t at = sizeof(mh);
		for (uint32_t i = 0; i < mh.ncmds; i++) {
			struct load_command lc;
			memcpy(&lc, pi.kernel + at, sizeof(lc));
			if (lc.cmd == LC_SEGMENT_64) {
				struct segment_command_64 sg;
				memcpy(&sg, pi.kernel + at, sizeof(sg));
				if (sg.vmsize != 0) {
					memset((void *)(uintptr_t)(sg.vmaddr + slide), 0, (size_t)sg.vmsize);
					memcpy((void *)(uintptr_t)(sg.vmaddr + slide), pi.kernel + sg.fileoff, (size_t)sg.filesize);
				}
			}
			at += lc.cmdsize;
		}
	}

	/* 6. Place payload APFS ramdisk (if not resident-only) and zero /pram reserve */
	if (!rd_resident && rd_size != 0) {
		memset((void *)(uintptr_t)rd_pa, 0, (size_t)rd_size);
		memcpy((void *)(uintptr_t)rd_pa, pi.ramdisk, (size_t)pi.ramdisk_size);
	}
	memset((void *)(uintptr_t)pram_base, 0, (size_t)PANIC_LOG_RESERVE);

#if DEGAS_QEMU_TEST
	const char *effective_cmd = (pi.cmdline != NULL && pi.cmdline[0] != 0) ? pi.cmdline : QEMU_DEFAULT_CMDLINE;
#else
	const char *effective_cmd = (pi.cmdline != NULL && pi.cmdline[0] != 0) ? pi.cmdline : MT6897_DEFAULT_CMDLINE;
#endif

	/* 7. Build Apple Binary DeviceTree */
	memset((void *)(uintptr_t)dt_pa, 0, (size_t)dt_max);
	uint64_t this_mpidr = READ_SYSREG(MPIDR_EL1) & 0xFFFFFFULL;
	uint32_t dt_len = build_degas_adt(dt_pa, dt_max, phys_base, rd_pa, rd_size, rd1_pa, rd1_size,
	    fwpk_pa, fwpk_size, pram_base, this_mpidr, ramoops_pa, ramoops_size, persist_pa, persist_size, &id, effective_cmd);
	if (dt_len < 64u || dt_len > dt_max) {
		print("DEGAS_FAIL_ADT len=%x\n", (uint64_t)dt_len);
		return EFI_ERROR_BIT | 2;
	}

	/* 8. Fill 1152-byte Darwin 27 struct boot_args */
	struct boot_args *ba = (struct boot_args *)(uintptr_t)ba_pa;
	memset(ba, 0, PAGE_SIZE_MAX);
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->physBase = phys_base;
	ba->memSize = win_size - PANIC_LOG_RESERVE;
	ba->memSizeActual = win_size - PANIC_LOG_RESERVE;
	ba->topOfKernelData = top;
	ba->deviceTreeP = dt_pa - slide;
	ba->deviceTreeLength = dt_len;
	ba->bootFlags = 0;

	int verbose = has_token_prefix(effective_cmd, "-v", 1);
	uint32_t bar_y = (!verbose && pi.logo != NULL) ? boot_logo_bar_y(pi.logo, pi.logo_size) : 0;

	uint32_t n = 0;
	ba->commandLine[0] = 0;
	if ((rd_size != 0 || rd1_size != 0) && !has_token_prefix(effective_cmd, "rd=", 0)) {
		if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, "rd=md0 ")) {
			print("DEGAS_FAIL_CMDLINE_LEN\n");
			return EFI_ERROR_BIT | 2;
		}
	}
	if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, effective_cmd)) {
		print("DEGAS_FAIL_CMDLINE_LEN\n");
		return EFI_ERROR_BIT | 2;
	}
	if (adb_extra_args[0] != 0) {
		if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, " ") ||
		    !append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, adb_extra_args)) {
			print("DEGAS_FAIL_CMDLINE_LEN\n");
			return EFI_ERROR_BIT | 2;
		}
	}
	if (bar_y != 0 && !has_token_prefix(ba->commandLine, "hakios_bar_y=", 0)) {
		char bar_arg[32];
		format_into(bar_arg, sizeof(bar_arg), " hakios_bar_y=%d", (uint64_t)bar_y);
		if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, bar_arg)) {
			print("DEGAS_FAIL_CMDLINE_LEN\n");
			return EFI_ERROR_BIT | 2;
		}
	}

	uint32_t cscale = parse_token_u32(ba->commandLine, "console_scale=", 1u);
	if (cscale < 1u) cscale = 1u;
	if (cscale > 4u) cscale = 4u;

	if (SCREEN.base != 0) {
		ba->video.v_baseAddr = SCREEN.base;
		ba->video.v_display = verbose ? 0 : 1;
		ba->video.v_rowBytes = SCREEN.stride;
		ba->video.v_width = SCREEN.width;
		ba->video.v_height = SCREEN.height;
		ba->video.v_depth = (!verbose || bar_y != 0) ? 32ULL : (32ULL | ((uint64_t)(cscale - 1u) << 16));
	}

	if (bar_y != 0) {
		print("DEGAS_BOOTLOGO_OK bar_y=%d v_display=%d screen=%dx%d\n",
		    (uint64_t)bar_y, (uint64_t)ba->video.v_display,
		    (uint64_t)SCREEN.width, (uint64_t)SCREEN.height);
	}
	print("DEGAS_CMDLINE %s\n", ba->commandLine);
	print("DEGAS_PRE_EBS physBase=%x winSize=%x entry=%x ba=%x dt=%x dtLen=%x pram=%x ramoops=%x+%x persist=%x+%x fb=%x %dx%d\n",
	    phys_base, win_size, entry_pa, ba_pa, dt_pa, (uint64_t)dt_len, pram_base,
	    ramoops_pa, ramoops_size, persist_pa, persist_size, ba->video.v_baseAddr, ba->video.v_width, ba->video.v_height);

	hp.entry_pa = entry_pa;
	hp.ba_pa = ba_pa;
	hp.kern_lo = phys_base;
	hp.kern_hi = rd_resident ? kern_hi : (rd_pa + rd_size);
	hp.pram_lo = pram_base;
	hp.pram_hi = pram_base + PANIC_LOG_RESERVE;
	hp.fb_lo = fb_lo;
	hp.fb_hi = fb_hi;
	hp.ramoops_lo = ramoops_pa;
	hp.ramoops_hi = (ramoops_pa != 0 && ramoops_size != 0) ? (ramoops_pa + ramoops_size) : 0;
	hp.dt_lo = (fwpk_size != 0) ? fwpk_pa : dt_pa;
	hp.dt_hi = top;

	/* 8b. Draw HKLOGO2 boot logo (when non-verbose) or clear framebuffer to black via GOP->Blt before ExitBootServices */
	if (bar_y != 0) {
		draw_boot_logo(pi.logo, pi.logo_size);
	} else if (GOP != NULL && SCREEN.width != 0 && SCREEN.height != 0) {
		efi_gop_blt_pixel black = { 0, 0, 0, 0xFF };
		int cleared = 0;
		if (GOP->blt != NULL) {
			efi_gop_blt_fn blt = (efi_gop_blt_fn)GOP->blt;
			if (!EFI_ERROR(blt(GOP, &black, 0u /* EfiBltVideoFill */, 0, 0, 0, 0, SCREEN.width, SCREEN.height, 0))) {
				cleared = 1;
			}
		}
		if (!cleared && ST->con_out != NULL && ST->con_out->clear_screen != NULL) {
			ST->con_out->clear_screen(ST->con_out);
		}
	}

	/* 9. GetMemoryMap + ExitBootServices retry loop */
	uint64_t map_size = 0, map_key = 0, desc_size = 0;
	uint32_t desc_ver = 0;
	efi_status ebs_status = EFI_ERROR_BIT | 2;
	for (int attempt = 0; attempt < 8; attempt++) {
		map_size = sizeof(ebs_map_buf);
		efi_status ms = BS->get_memory_map(&map_size, ebs_map_buf, &map_key, &desc_size, &desc_ver);
		if (EFI_ERROR(ms)) {
			ebs_status = ms;
			break;
		}
		ebs_status = BS->exit_boot_services(IMAGE, map_key);
		if (!EFI_ERROR(ebs_status)) {
			break;
		}
	}
	if (EFI_ERROR(ebs_status)) {
		print("DEGAS_FAIL_EBS status=%x\n", ebs_status);
		return ebs_status;
	}

	/* 10. Post-EBS bare-metal EL1 MMU-off handoff */
	handoff_el1(&hp);
}
