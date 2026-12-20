/*
 * HakiOS M12 degas-mt6897 Minimal Darwin 27 XNU SMP Diskless UEFI Loader:
 * Diskless QEMU ARM64 UEFI (-smp 2) -> GOP/ramfb 800x600 -> zero BlockIo check ->
 * XNUP payload at 0xF0000000 -> degas-mt6897 Mach-O64 (native EOImode clear +
 * mtk-bringup.config) + APFS ramdisk + Apple DeviceTree (/chosen/darwin-board =
 * "degas-mt6897", /chosen/machine-timeouts/global-scale = 20, /cpus/{cpu0,cpu1}) ->
 * 1152-byte struct boot_args -> ExitBootServices() -> EL1 MMU-off handoff.
 */
#include "efi.h"
#include "src/xnu.h"
#include "src/base.c"

#define PAYLOAD_BASE     0xF0000000ULL
#define PAYLOAD_MAX_SIZE 0x04000000ULL
#include "src/conventions.h"
#include "src/console.c"

struct identity_prop {
	const char *name;
	unsigned offset, length;
};

#include "src/payload.c"
#include "src/devicetree.c"
#include "src/nvram.c"
#include "src/unit.c"
#include "src/window.c"

_Static_assert(BOOT_LINE_LENGTH == 1024, "Darwin 27 BOOT_LINE_LENGTH");
_Static_assert(sizeof(struct boot_args) == 1152, "Darwin 27 struct boot_args size");
_Static_assert(offsetof(struct boot_args, video) == 40, "video offset");
_Static_assert(offsetof(struct boot_args, deviceTreeP) == 96, "deviceTreeP offset");
_Static_assert(offsetof(struct boot_args, deviceTreeLength) == 104, "deviceTreeLength offset");
_Static_assert(offsetof(struct boot_args, commandLine) == 108, "commandLine offset");
_Static_assert(offsetof(struct boot_args, bootFlags) == 1136, "bootFlags offset");
_Static_assert(offsetof(struct boot_args, memSizeActual) == 1144, "memSizeActual offset");

#define EFI_NOT_FOUND   (EFI_ERROR_BIT | 14)
#define ALL_HANDLES     0
#define UART_PHANDLE    0x75617274u

#define QEMU_IO_BASE    0x08000000ULL
#define QEMU_IO_SIZE    0x08000000ULL
#define QEMU_GIC_DIST   0x08000000ULL
#define QEMU_GIC_REDIST 0x080A0000ULL
#define QEMU_UART_BASE  0x09000000ULL

#define FW_CFG_BASE       0x09020000ULL
#define FW_CFG_FILE_DIR   0x19
#define FW_CFG_DMA_SELECT 0x08
#define FW_CFG_DMA_WRITE  0x10

#define TARGET_FB_WIDTH   800u
#define TARGET_FB_HEIGHT  600u
#define SMP_CPU_COUNT     2u
#define TCG_TIMEOUT_SCALE 20u

typedef efi_status (EFIAPI *connect_controller_fn)(
	efi_handle controller,
	efi_handle *driver_image,
	void *remaining_device_path,
	uint8_t recursive
);

__attribute__((noreturn)) extern void handoff_el1(
	uint64_t entry_pa,
	uint64_t ba_pa,
	uint64_t kern_lo,
	uint64_t kern_hi,
	uint64_t pram_lo,
	uint64_t pram_hi,
	uint64_t fb_lo,
	uint64_t fb_hi
);

static uint32_t
be32(uint32_t v)
{
	return __builtin_bswap32(v);
}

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
	uint32_t count, sel = 0;
	uint64_t fb = 0;
	uint64_t bytes = (uint64_t)width * 4ULL * (uint64_t)height;

	*(volatile uint16_t *)(FW_CFG_BASE + 8) = __builtin_bswap16(FW_CFG_FILE_DIR);
	fw_cfg_read(&count, sizeof(count));
	count = be32(count);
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
	cfg.fourcc = be32(0x34325258u); /* XR24 (BGRX8888) */
	cfg.flags = 0;
	cfg.width = be32(width);
	cfg.height = be32(height);
	cfg.stride = be32(width * 4u);
	dma.control = be32((sel << 16) | FW_CFG_DMA_SELECT | FW_CFG_DMA_WRITE);
	dma.length = be32(sizeof(cfg));
	dma.address = __builtin_bswap64((uint64_t)(uintptr_t)&cfg);
	*(volatile uint64_t *)(FW_CFG_BASE + 16) = __builtin_bswap64((uint64_t)(uintptr_t)&dma);

	SCREEN.base = fb;
	SCREEN.width = width;
	SCREEN.height = height;
	SCREEN.stride = width * 4u;
	print("M12_RAMFB_FWCFG_OK %dx%d stride=%d fb=%x\n",
	    (uint64_t)SCREEN.width, (uint64_t)SCREEN.height, (uint64_t)SCREEN.stride, SCREEN.base);
	return 1;
}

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

	if (GOP != NULL && GOP->mode != NULL && GOP->mode->info != NULL) {
		if ((GOP->mode->info->width != TARGET_FB_WIDTH || GOP->mode->info->height != TARGET_FB_HEIGHT) &&
		    GOP->query_mode != NULL && GOP->set_mode != NULL) {
			for (uint32_t m = 0; m < GOP->mode->max_mode; m++) {
				uint64_t info_sz = 0;
				efi_gop_mode_info *info = NULL;
				if (!EFI_ERROR(GOP->query_mode(GOP, m, &info_sz, &info)) && info != NULL) {
					if (info->width == TARGET_FB_WIDTH && info->height == TARGET_FB_HEIGHT) {
						GOP->set_mode(GOP, m);
						BS->free_pool(info);
						break;
					}
					BS->free_pool(info);
				}
			}
		}
		if (GOP->mode->fb_base != 0 && GOP->mode->info != NULL) {
			SCREEN.base = GOP->mode->fb_base;
			SCREEN.width = GOP->mode->info->width;
			SCREEN.height = GOP->mode->info->height;
			SCREEN.stride = GOP->mode->info->pixels_per_scanline * 4u;
			print("M12_GOP_OK %dx%d stride=%d fb=%x fmt=%d\n",
			    (uint64_t)SCREEN.width, (uint64_t)SCREEN.height,
			    (uint64_t)SCREEN.stride, SCREEN.base, (uint64_t)GOP->mode->info->pixel_format);
			return;
		}
	}

	if (!init_ramfb_fwcfg(TARGET_FB_WIDTH, TARGET_FB_HEIGHT)) {
		print("M12_DISPLAY_NONE\n");
	}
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

static void
fill_entropy(uint8_t *out, unsigned length)
{
	static const efi_guid rng_guid = EFI_RNG_PROTOCOL_GUID;
	efi_rng *rng = NULL;
	uint64_t state = READ_SYSREG(CNTVCT_EL0) ^ 0x4d31325f48414b49ULL;

	if (EFI_ERROR(BS->locate_protocol(&rng_guid, NULL, (void **)&rng)) || rng == NULL ||
	    EFI_ERROR(rng->get_rng(rng, NULL, length, out))) {
		memset(out, 0, length);
	}
	for (unsigned i = 0; i < length; i++) {
		if (i % 8 == 0) {
			state ^= READ_SYSREG(CNTVCT_EL0) << 17;
			state = unit_next(&state);
		}
		out[i] ^= (uint8_t)(state >> (8 * (i % 8)));
	}
}

static int
verify_zero_block_io(void)
{
	static const efi_guid bio_guid = EFI_BLOCK_IO_GUID;
	static const efi_guid bio2_guid = EFI_BLOCK_IO2_GUID;
	uint64_t count = 0;
	efi_handle *handles = NULL;
	efi_status st;

	st = BS->locate_handle_buffer(ByProtocol, &bio_guid, NULL, &count, &handles);
	if (st != EFI_NOT_FOUND) {
		if (!EFI_ERROR(st) && handles != NULL) {
			BS->free_pool(handles);
		}
		if (EFI_ERROR(st) || count != 0) {
			print("M12_FAIL_BLOCK_IO status=%x count=%d\n", st, count);
			return 0;
		}
	}

	count = 0;
	handles = NULL;
	st = BS->locate_handle_buffer(ByProtocol, &bio2_guid, NULL, &count, &handles);
	if (st != EFI_NOT_FOUND) {
		if (!EFI_ERROR(st) && handles != NULL) {
			BS->free_pool(handles);
		}
		if (EFI_ERROR(st) || count != 0) {
			print("M12_FAIL_BLOCK_IO2 status=%x count=%d\n", st, count);
			return 0;
		}
	}

	print("M12_NO_BLOCK_IO\n");
	return 1;
}

static uint32_t
build_darwin27_adt(
	uint64_t dt_pa,
	uint64_t dt_max,
	uint64_t phys_base,
	uint64_t rd_pa,
	uint64_t rd_size,
	uint64_t pram_base,
	uint64_t this_mpidr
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

	fill_entropy(seed, sizeof(seed));
	fill_entropy((uint8_t *)&unit_seed, sizeof(unit_seed));
	unit_from_seed(unit_seed, &unit);
	build_nvram_image(nvram_image);

	dt_begin(&w, "device-tree");
	dt_prop_str(&w, "platform-name", "qemu-virt");
	dt_prop_str(&w, "model", "QEMU-virt");
	dt_prop_str(&w, "compatible", "qemu,virt");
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
	dt_prop_u32(&w, "display-scale", 3);
	{
		uint32_t disp_size[2] = { 1125, 2436 };
		dt_prop(&w, "display-size", disp_size, sizeof(disp_size));
	}
	dt_prop_u32(&w, "display-rotation", 0);
	dt_prop_str(&w, "psci-method", "hvc");
	dt_prop_str(&w, "darwin-board", "degas-mt6897");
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
	if (rd_size != 0) {
		uint64_t rd_desc[2] = { rd_pa, rd_size };
		dt_prop(&w, "RAMDisk", rd_desc, sizeof(rd_desc));
	}
	dt_end(&w);

	dt_begin(&w, "machine-timeouts");
	dt_prop_u32(&w, "global-scale", TCG_TIMEOUT_SCALE);
	dt_end(&w);
	dt_end(&w);

	/* 2. /defaults */
	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	dt_prop_u32(&w, "serial-device", UART_PHANDLE);
	dt_end(&w);

	/* 3. /product + /product/haptics */
	dt_begin(&w, "product");
	dt_prop_str(&w, "product-name", "QEMU-virt");
	dt_begin(&w, "haptics");
	dt_prop_u32(&w, "closed-loop", 1);
	dt_end(&w);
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

	/* 7. /cpus/{cpu0, cpu1} */
	{
		uint32_t cpu_mpidr[SMP_CPU_COUNT] = {
			(uint32_t)this_mpidr,
			(uint32_t)(this_mpidr == 0 ? 1u : 0u),
		};

		dt_begin(&w, "cpus");
		for (uint32_t i = 0; i < SMP_CPU_COUNT; i++) {
			char name[5] = { 'c', 'p', 'u', (char)('0' + i), '\0' };

			dt_begin(&w, name);
			dt_prop_str(&w, "device_type", "cpu");
			dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
			dt_prop_u32(&w, "reg", cpu_mpidr[i]);
			dt_prop_u32(&w, "cpu-id", i);
			dt_prop_u64(&w, "timebase-frequency", cntfrq);
			dt_prop_u64(&w, "fixed-frequency", cntfrq);
			dt_prop_u64(&w, "clock-frequency", 1800000000ULL);
			dt_prop_u64(&w, "bus-frequency", 100000000ULL);
			dt_prop_u64(&w, "memory-frequency", 100000000ULL);
			dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
			dt_prop_u32(&w, "cluster-type", 'P');
			dt_end(&w);
		}
		dt_end(&w);
	}

	/* 8. /arm-io/{gic, uart0} */
	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", "qemu-virt");
	{
		uint64_t ranges[3] = { 0, QEMU_IO_BASE, QEMU_IO_SIZE };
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
			QEMU_GIC_REDIST - QEMU_IO_BASE, 0x100000ULL,
		};
		dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	}
	dt_end(&w);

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

	dt_end(&w); /* /arm-io */
	dt_end(&w); /* /device-tree */

	if (w.overflow || w.depth != 0) {
		return 0;
	}
	return (uint32_t)(w.cur - w.base);
}

efi_status EFIAPI
efi_main(efi_handle image, efi_system_table *st)
{
	static uint8_t ebs_map_buf[65536];
	struct payload_info pi;
	uint64_t vm_lo = ~0ULL, vm_hi = 0, entry_va = 0;

	if (st == NULL || st->bs == NULL || st->con_out == NULL) {
		return EFI_ERROR_BIT | 21;
	}

	ST = st;
	BS = st->bs;
	IMAGE = image;

	BS->set_watchdog_timer(0, 0, 0, NULL);
	print("M12_LOADER_START CurrentEL=%d CNTFRQ=%d payloadBase=%x\n",
	    READ_SYSREG(CurrentEL) >> 2, READ_SYSREG(CNTFRQ_EL0), (uint64_t)PAYLOAD_BASE);

	/* 1. Discover GOP / ramfb display BEFORE choosing XNU RAM window */
	init_display();

	/* 2. Verify zero BlockIo handles (diskless invariant, post-driver-connect) */
	if (!verify_zero_block_io()) {
		return EFI_ERROR_BIT | 21;
	}

	/* 3. Parse XNUP payload at 0xF0000000 and validate Mach-O64 layout */
	if (!parse_payload(&pi, 1) || pi.kernel == NULL) {
		print("M12_FAIL_PAYLOAD\n");
		return EFI_ERROR_BIT | 2;
	}
	if (!kernel_layout(pi.kernel, pi.kernel_size, &vm_lo, &vm_hi, &entry_va) ||
	    vm_lo < KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET || entry_va == 0) {
		print("M12_FAIL_MACHO_LAYOUT\n");
		return EFI_ERROR_BIT | 2;
	}
	print("M12_PAYLOAD_OK va=%x..%x entry=%x kern_bytes=%d rd_bytes=%d\n",
	    vm_lo, vm_hi, entry_va, (uint64_t)pi.kernel_size, (uint64_t)pi.ramdisk_size);

	/* 4. Choose and claim 32 MiB-aligned EfiLoaderData window via GetMemoryMap */
	if (!choose_window(&pi) || (win_base & (BASE_ALIGN - 1)) != 0 || win_size <= PANIC_LOG_RESERVE) {
		print("M12_FAIL_WINDOW\n");
		return EFI_ERROR_BIT | 9;
	}

	uint64_t phys_base = win_base;
	uint64_t slide = phys_base - KERNEL_VIRT_BASE;
	uint64_t kern_lo = vm_lo + slide;
	uint64_t kern_hi = (vm_hi + slide + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t entry_pa = entry_va + slide;
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t dt_pa = rd_pa + rd_size;
	uint64_t dt_max = 0x10000ULL;
	uint64_t ba_pa = dt_pa + dt_max;
	uint64_t top = ba_pa + PAGE_SIZE_MAX;
	uint64_t pram_base = PANIC_LOG_BASE;

	uint64_t fb_lo = SCREEN.base;
	uint64_t fb_hi = SCREEN.base != 0 ? SCREEN.base + (uint64_t)SCREEN.stride * (uint64_t)SCREEN.height : 0;

	if (kern_lo < phys_base || kern_hi > rd_pa || top > pram_base || win_size < (top - phys_base) + 0x4000000ULL) {
		print("M12_FAIL_FIT win_size=%x kern=%x..%x top=%x pram=%x\n", win_size, kern_lo, kern_hi, top, pram_base);
		return EFI_ERROR_BIT | 9;
	}
	if (fb_lo != 0 && fb_lo < win_base + win_size && fb_hi > win_base) {
		print("M12_FAIL_FB_OVERLAP fb=%x..%x win=%x..%x\n", fb_lo, fb_hi, win_base, win_base + win_size);
		return EFI_ERROR_BIT | 9;
	}
	if (PAYLOAD_BASE < win_base + win_size && PAYLOAD_BASE + PAYLOAD_MAX_SIZE > win_base) {
		print("M12_FAIL_PAYLOAD_OVERLAP pay=%x..%x win=%x..%x\n",
		    (uint64_t)PAYLOAD_BASE, (uint64_t)(PAYLOAD_BASE + PAYLOAD_MAX_SIZE), win_base, win_base + win_size);
		return EFI_ERROR_BIT | 9;
	}
	print("M12_WINDOW_OK win_base=%x win_size=%x kern=%x..%x rd=%x..%x pram=%x\n",
	    win_base, win_size, kern_lo, kern_hi, rd_pa, rd_pa + rd_size, pram_base);

	/* 5. Load real Darwin 27 degas-mt6897 Mach-O64 LC_SEGMENT_64 segments */
	const struct mach_header_64 *mh = (const struct mach_header_64 *)pi.kernel;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		const struct segment_command_64 *sg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || sg->vmsize == 0) {
			continue;
		}
		memset((void *)(uintptr_t)(sg->vmaddr + slide), 0, (size_t)sg->vmsize);
		memcpy((void *)(uintptr_t)(sg->vmaddr + slide), pi.kernel + sg->fileoff, (size_t)sg->filesize);
	}

	/* 6. Place APFS ramdisk at kern_hi and zero full 1 MiB /pram reserve */
	if (rd_size != 0) {
		memset((void *)(uintptr_t)rd_pa, 0, (size_t)rd_size);
		memcpy((void *)(uintptr_t)rd_pa, pi.ramdisk, (size_t)pi.ramdisk_size);
	}
	memset((void *)(uintptr_t)pram_base, 0, (size_t)PANIC_LOG_RESERVE);

	/* 7. Build full Darwin 27 Apple Binary DeviceTree at dt_pa */
	memset((void *)(uintptr_t)dt_pa, 0, (size_t)dt_max);
	uint64_t this_mpidr = READ_SYSREG(MPIDR_EL1) & 0xFFFFFFULL;
	uint32_t dt_len = build_darwin27_adt(dt_pa, dt_max, phys_base, rd_pa, rd_size, pram_base, this_mpidr);
	if (dt_len < 64 || dt_len > dt_max) {
		print("M12_FAIL_ADT len=%x\n", (uint64_t)dt_len);
		return EFI_ERROR_BIT | 2;
	}

	/* 8. Fill 1152-byte Darwin 27 struct boot_args (including boot_video) at ba_pa */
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

	int verbose = has_token_prefix(pi.cmdline, "-v", 1);
	int has_serial = has_token_prefix(pi.cmdline, "serial=", 0);
	int has_console_screen = has_token_prefix(pi.cmdline, "console_screen=", 0);

	if (SCREEN.base != 0) {
		ba->video.v_baseAddr = SCREEN.base;
		ba->video.v_display = verbose ? 0 : 1;
		ba->video.v_rowBytes = SCREEN.stride;
		ba->video.v_width = SCREEN.width;
		ba->video.v_height = SCREEN.height;
		ba->video.v_depth = 32;
	}

	uint32_t n = 0;
	ba->commandLine[0] = '\0';
	if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, pi.cmdline)) {
		print("M12_FAIL_CMDLINE_LEN\n");
		return EFI_ERROR_BIT | 2;
	}
	if (SCREEN.base != 0 && verbose && has_serial && !has_console_screen) {
		if (n > 0 && ba->commandLine[n - 1] != ' ') {
			if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, " ")) {
				print("M12_FAIL_CMDLINE_LEN\n");
				return EFI_ERROR_BIT | 2;
			}
		}
		if (!append_str(ba->commandLine, &n, BOOT_LINE_LENGTH, "console_screen=1")) {
			print("M12_FAIL_CMDLINE_LEN\n");
			return EFI_ERROR_BIT | 2;
		}
	}

	print("M12_CMDLINE %s\n", ba->commandLine);

	/* 9. Emit M12_PRE_EBS marker before final GetMemoryMap + ExitBootServices loop */
	print("M12_PRE_EBS physBase=%x winSize=%x entry=%x ba=%x dt=%x dtLen=%x pram=%x fb=%x fbW=%d fbH=%d vdisp=%d\n",
	    phys_base, win_size, entry_pa, ba_pa, dt_pa, (uint64_t)dt_len, pram_base,
	    ba->video.v_baseAddr, ba->video.v_width, ba->video.v_height, ba->video.v_display);

	/* 10. GetMemoryMap + ExitBootServices retry loop (zero BS calls between the two) */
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
		print("M12_FAIL_EBS status=%x\n", ebs_status);
		return ebs_status;
	}

	/* 11. Post-EBS bare-metal EL1 MMU-off handoff to real Darwin 27 degas-mt6897 XNU */
	handoff_el1(entry_pa, ba_pa, phys_base, top, pram_base, pram_base + PANIC_LOG_RESERVE, fb_lo, fb_hi);
}
