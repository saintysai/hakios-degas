/*
 * HakiOS M10 UEFI loader:
 * Diskless QEMU ARM64 UEFI -> ExitBootServices() -> Mach-O64 + Darwin 27
 * 1152-byte struct boot_args + Apple Binary DeviceTree -> EL1 MMU-off handoff.
 */
#include "efi.h"
#include "src/xnu.h"
#include "src/base.c"
#include "payload.inc"

#define PAYLOAD_BASE     ((uintptr_t)embedded_payload)
#define PAYLOAD_MAX_SIZE ((uint64_t)sizeof(embedded_payload))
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
_Static_assert(offsetof(struct boot_args, deviceTreeP) == 96, "deviceTreeP offset");
_Static_assert(offsetof(struct boot_args, deviceTreeLength) == 104, "deviceTreeLength offset");
_Static_assert(offsetof(struct boot_args, commandLine) == 108, "commandLine offset");
_Static_assert(offsetof(struct boot_args, bootFlags) == 1136, "bootFlags offset");
_Static_assert(offsetof(struct boot_args, memSizeActual) == 1144, "memSizeActual offset");

#define EFI_NOT_FOUND   (EFI_ERROR_BIT | 14)
#define UART_PHANDLE    0x75617274u

#define QEMU_IO_BASE    0x08000000ULL
#define QEMU_IO_SIZE    0x08000000ULL
#define QEMU_GIC_DIST   0x08000000ULL
#define QEMU_GIC_REDIST 0x080A0000ULL
#define QEMU_UART_BASE  0x09000000ULL

__attribute__((noreturn)) extern void handoff_el1(
	uint64_t entry_pa,
	uint64_t ba_pa,
	uint64_t kern_lo,
	uint64_t kern_hi,
	uint64_t pram_lo,
	uint64_t pram_hi
);

static void
fill_entropy(uint8_t *out, unsigned length)
{
	static const efi_guid rng_guid = EFI_RNG_PROTOCOL_GUID;
	efi_rng *rng = NULL;
	uint64_t state = READ_SYSREG(CNTVCT_EL0) ^ 0x4d31305f48414b49ULL;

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
			print("M10_FAIL_BLOCK_IO status=%x count=%d\n", st, count);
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
			print("M10_FAIL_BLOCK_IO2 status=%x count=%d\n", st, count);
			return 0;
		}
	}

	print("M10_NO_BLOCK_IO\n");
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
	dt_prop_str(&w, "darwin-board", "qemu-virt");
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

	/* 7. /cpus/cpu0 */
	dt_begin(&w, "cpus");
	dt_begin(&w, "cpu0");
	dt_prop_str(&w, "device_type", "cpu");
	dt_prop_str(&w, "state", "running");
	dt_prop_u32(&w, "reg", (uint32_t)this_mpidr);
	dt_prop_u32(&w, "cpu-id", 0);
	dt_prop_u64(&w, "timebase-frequency", cntfrq);
	dt_prop_u64(&w, "fixed-frequency", cntfrq);
	dt_prop_u64(&w, "clock-frequency", 1800000000ULL);
	dt_prop_u64(&w, "bus-frequency", 100000000ULL);
	dt_prop_u64(&w, "memory-frequency", 100000000ULL);
	dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
	dt_prop_u32(&w, "cluster-type", 'P');
	dt_end(&w);
	dt_end(&w);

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
	print("M10_LOADER_START CurrentEL=%d CNTFRQ=%d\n",
	    READ_SYSREG(CurrentEL) >> 2, READ_SYSREG(CNTFRQ_EL0));

	/* 1. Verify zero BlockIo handles (diskless invariant) */
	if (!verify_zero_block_io()) {
		return EFI_ERROR_BIT | 21;
	}

	/* 2. Parse embedded XNUP payload and validate Mach-O64 layout */
	if (!parse_payload(&pi, 1) || pi.kernel == NULL) {
		print("M10_FAIL_PAYLOAD\n");
		return EFI_ERROR_BIT | 2;
	}
	if (!kernel_layout(pi.kernel, pi.kernel_size, &vm_lo, &vm_hi, &entry_va) ||
	    vm_lo < KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET || entry_va == 0) {
		print("M10_FAIL_MACHO_LAYOUT\n");
		return EFI_ERROR_BIT | 2;
	}
	print("M10_PAYLOAD_OK va=%x..%x entry=%x rd_bytes=%d\n",
	    vm_lo, vm_hi, entry_va, (uint64_t)pi.ramdisk_size);

	/* 3. Choose and claim 32 MiB-aligned EfiLoaderData window via GetMemoryMap */
	if (!choose_window(&pi) || (win_base & (BASE_ALIGN - 1)) != 0 || win_size <= PANIC_LOG_RESERVE) {
		print("M10_FAIL_WINDOW\n");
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

	if (kern_lo < phys_base || kern_hi > rd_pa || top > pram_base || win_size < (top - phys_base) + 0x4000000ULL) {
		print("M10_FAIL_FIT win_size=%x kern=%x..%x top=%x pram=%x\n", win_size, kern_lo, kern_hi, top, pram_base);
		return EFI_ERROR_BIT | 9;
	}
	print("M10_WINDOW_OK win_base=%x win_size=%x kern=%x..%x pram=%x\n", win_base, win_size, kern_lo, kern_hi, pram_base);

	/* 4. Load Mach-O64 LC_SEGMENT_64 segments (poison BSS tails first to prove zero-fill) */
	const struct mach_header_64 *mh = (const struct mach_header_64 *)pi.kernel;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		const struct segment_command_64 *sg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || sg->vmsize == 0) {
			continue;
		}
		if (sg->vmsize > sg->filesize) {
			memset((void *)(uintptr_t)(sg->vmaddr + slide + sg->filesize), 0xA5,
			    (size_t)(sg->vmsize - sg->filesize));
		}
	}
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		const struct segment_command_64 *sg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || sg->vmsize == 0) {
			continue;
		}
		memset((void *)(uintptr_t)(sg->vmaddr + slide), 0, (size_t)sg->vmsize);
		memcpy((void *)(uintptr_t)(sg->vmaddr + slide), pi.kernel + sg->fileoff, (size_t)sg->filesize);
	}

	/* 5. Place ramdisk at kern_hi and zero full 1 MiB /pram reserve */
	if (rd_size != 0) {
		memset((void *)(uintptr_t)rd_pa, 0, (size_t)rd_size);
		memcpy((void *)(uintptr_t)rd_pa, pi.ramdisk, (size_t)pi.ramdisk_size);
	}
	memset((void *)(uintptr_t)pram_base, 0, (size_t)PANIC_LOG_RESERVE);

	/* 6. Build full Darwin 27 Apple Binary DeviceTree at dt_pa */
	memset((void *)(uintptr_t)dt_pa, 0, (size_t)dt_max);
	uint64_t this_mpidr = READ_SYSREG(MPIDR_EL1) & 0xFFFFFFULL;
	uint32_t dt_len = build_darwin27_adt(dt_pa, dt_max, phys_base, rd_pa, rd_size, pram_base, this_mpidr);
	if (dt_len < 64 || dt_len > dt_max) {
		print("M10_FAIL_ADT len=%x\n", (uint64_t)dt_len);
		return EFI_ERROR_BIT | 2;
	}

	/* 7. Fill 1152-byte Darwin 27 struct boot_args at ba_pa */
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

	uint32_t n = 0;
	for (const char *c = pi.cmdline; *c; c++) {
		if (n >= BOOT_LINE_LENGTH - 1) {
			print("M10_FAIL_CMDLINE_LEN\n");
			return EFI_ERROR_BIT | 2;
		}
		ba->commandLine[n++] = *c;
	}
	ba->commandLine[n] = '\0';

	/* 8. Emit M10_PRE_EBS marker before final GetMemoryMap + ExitBootServices loop */
	print("M10_PRE_EBS physBase=%x winSize=%x entry=%x ba=%x dt=%x dtLen=%x pram=%x\n",
	    phys_base, win_size, entry_pa, ba_pa, dt_pa, (uint64_t)dt_len, pram_base);

	/* 9. GetMemoryMap + ExitBootServices retry loop (zero BS calls between the two) */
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
		print("M10_FAIL_EBS status=%x\n", ebs_status);
		return ebs_status;
	}

	/* 10. Post-EBS bare-metal EL1 MMU-off handoff */
	handoff_el1(entry_pa, ba_pa, phys_base, top, pram_base, pram_base + PANIC_LOG_RESERVE);
}
