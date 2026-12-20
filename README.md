# HakiOS on Xiaomi 14T (`degas` / MT6897)

Experimental port of Apple's open-source **XNU 12377.121.6 (Darwin 27)** kernel and **iOS 27.2 (`24B119`)** userland onto the **Xiaomi 14T** (`degas`, MediaTek Dimensity 8300-Ultra / **MT6897**, Arm **Mali-G615 MC6** Valhall v11 CSF GPU, On-SoC **MT6637** Connac 2.x Wi-Fi/BT).

> **Disclaimer & Copyright Notice**
> This repository contains **only original drivers, UEFI loader code, Mesa/Panfrost/AIR patches, Metal bridge sources, host tests, and build tooling**. It does **not** distribute any Apple copyrighted material (IPSW, APFS system images, dyld shared cache, frameworks, or `.metallib` archives) nor any MediaTek / Xiaomi proprietary firmware binaries (`.bin`, `.ko`, `.img`, `.dtb`). Users must supply legally obtained system images and extract firmware blobs from their own device.
>
> This port is experimental research software and is **not** intended for daily-driver use.

---

## Current Status (Run 10C)

Booting all the way into **iOS 27.2 SpringBoard + Liquid Glass** on real Xiaomi 14T hardware via **Slot B (`boot_b`)**, while keeping Slot A (Android / HyperOS / ColorOS) and LK untouched.

### Hardware Support Matrix

| Subsystem | Status | Notes |
| --- | --- | --- |
| **Boot Chain (LK -> Project Mu UEFI -> XNU)** | Working | Android boot header v4 (`pack_degas_v4.py`), `degas_boot_stub.S`, `SILICIUM_UEFI_HAKIOS` + `degas_xnu_loader.efi` |
| **UEFI ADB & On-Device Firmware Reader** | Working | Native MT6897 **MTU3 USB** ADB shell/push/pull inside UEFI (`uefi/loader/v080/usb/`), read-only EROFS/Ext4 Android partition reader (`uefi/loader/v080/fs/`) with 16 MiB `fs_work` and priority-sorted `FWPK` (`soc7_0_ram_wmmcu_*`, `soc7_0_patch_*`, GPU/Wi-Fi blobs ahead of `>1 MiB` BT blobs), and persistent `HKLG` console log (`0x137000000 + 1 MiB`) immune to LK `expdb`/`pstore` restore |
| **Display (`CSOT panel36` 1220x2712)** | Working | Inherited LK framebuffer (`0xFCC2F000`), write-combining (`fb_nc=1`), row-wise dirty-skip shadow (`fb_dirty=1`) across both `fBackBuffer` (`bl_backend=soft`) and direct paths, plus RO MT6897 DVFSRC telemetry (`0x1c00f000`) |
| **UFS Storage (`darwin` partition)** | Working | Native MT6897 UFSHCI driver (`mtk_ufs.c`), mounts iOS 27.2 APFS root from UFS |
| **Touchscreen (`FocalTech FT3683`)** | Working | Native SPI/I2C touch driver (`mtk_ft3683.c`) |
| **Hardware Buttons & Clean Return** | Working | Volume/Power keys (`mtk_buttons.c`), warm return/quiesce with dual `DBGC` + `HKLG` (`0x137000000`) persistent log ring (`ramoops`, `ramoops ring`, `ramoops pstore`, `ramoops info`) |
| **CPUFreq / PMIF** | Working | MT6897 CPU frequency scaling (`mtk_cpufreq.c`) and SPMI/PMIF (`mtk_pmif.c`) |
| **Mali-G615 MC6 GPU (Panthor CSF)** | Working (10C 60 FPS overhaul) | GPUEB power/OPP (`1.077 GHz` verified), CSF MCU firmware boot, 48-bit LPAE MMU, Panthor UAPI (`BoardPanthor.cpp`). Run 10C disables XNU single-threaded `IOUserClient` default locking (replaced by fine-grained `fStateLock` + atomic `uc_refs`), implements true async `DRM_PANTHOR_VM_BIND_ASYNC` (`0x43`) with deferred unmaps and targeted overlap drain, coalesces multi-op `VM_BIND` into 1 hardware MMU flush per batch, and eliminates the unconditional `wb_bos_head` cache-flush storm on `GROUP_SUBMIT` (`0x49`) and `HAKIOS_WAIT` (`0x7d`) |
| **Metal + AIR -> Panfrost Valhall v11** | Working (10C CC R32F fix) | Mesa 26.2.5 Panfrost v11 + AIR-to-NIR (`mesa/overlay/src/compiler/air/`) + `HakiosMetal.bundle` (`metal/`). Run 10C fixes Valhall v11 `R32_FLOAT` (`MTLPixelFormatR32Float = 55`) blend-shader `num_comps` (`pan_blend.c:989`, `0x00020019` instead of `0x00020001`), removes EL0 `mrs ctr_el0` traps on Darwin (`cache_ops_aarch64.c`), adds per-batch `WB_MMAP` sync (`pan_csf.c`), and expands `HakiosMetal` path diagnostics (`_pathName[128]`, `rfail=%u`, cumulative blend-shader totals) |
| **Wi-Fi (`MT6637` Connac 2.x `soc7_0`)** | Phase 2 (WFSYS bring-up + FWPK readiness) | `mtk_conninfra.{h,c}` supports `mtk_wifi=1` (default Phase 1 ConnInfra + EL3 ATF `0xc2000534` A-die `0x66378a01`), `mtk_wifi=2` (Phase 2 RO MT6368 `VCN33_2` + EMI preload audit), and `mtk_wifi=3` (active WFSYS bring-up `0x5746` -> WF-M1/M2 `0x1D1E`/M3 `BN0_LPCTL DRV_OWN` + WFDMA telemetry with mandatory full reverse unwind). Run 10C adds `soc7_0_ram_wmmcu_*` + `soc7_0_patch_*` + priority-sorted FWPK packing and 16 MiB UEFI `fs_work` |
| **Bluetooth / Audio / Modem / Camera** | Not started | Planned after Wi-Fi Phase 3 |

### Run 10C Highlights & Known Issues

- **60 FPS GPU & Panthor pipeline (Run 10C):** Removed `IOUserClient` single-thread serialization on `HakiosPanthorUserClient`, implemented true async `VM_BIND` (`0x43`) with deferred unmaps and non-blocking `WAIT`/race-free `SIGNAL`, added batch MMU flush coalescing (`MTK_PANTHOR_OPS_FLAG_BATCH_VM_FLUSH`), and replaced the per-submit/per-wait `wb_bos_head` flush storm with per-batch `batch->bos` `BO_SYNC` + `wb_gpu_written` tracking (0 flushes on `0x7d` for read-only UI frames). Verified across 738/738 `BoardPanthor` ASan/UBSan/LSan host assertions.
- **Control Center hollow `CAShapeLayer` icons (Run 10C):** Fixed `pan_blend_get_internal_desc_v11()` setting `num_comps = desc->nr_channels` (`1`) instead of `4` for `PIPE_FORMAT_R32_FLOAT` (`MTLPixelFormatR32Float = 55`, QuartzCore `_lpf` path winding shaders), which produced invalid Valhall v11 `BLEND` descriptor word0 `0x00020001` instead of `0x00020019`. Verified in `mesa/tests/test_path_rect_10c.c` (both `R16_FLOAT` and `R32_FLOAT` sparse MRT renders) and 13/13 `HakiosMetal` ASan/UBSan/LSan suites.
- **Persistent boot log immune to LK `expdb`/`pstore` restore (Run 10C):** Added a secondary 1 MiB `HKLG` ring buffer at fixed high DRAM PA `0x137000000` (above 4 GiB, inside Mu UEFI `RAM candidate 14`, zero overlap with all 51 LK reserved regions) mirrored on every `ramoops_console_putc`, published via `/chosen/hakios,persist-log`, and auto-selected by UEFI ADB `ramoops` (with `ramoops ring`, `ramoops pstore`, `ramoops info`, and automatic `DBGC` fallback). Verified byte-for-byte identical to `DBGC` across all 38/38 QEMU proof gates.
- **Wi-Fi data plane (`en0`):** Phase 1 (`mtk_wifi=1`), Phase 2 WFSYS bring-up (`mtk_wifi=2`/`3`), and Run 10C FWPK priority packing (`soc7_0_ram_wmmcu_*`, `soc7_0_patch_*`) are verified across 21 `mtk_conninfra` + `test_gpt_fwpack` ASan/UBSan suites; 802.11 management/data rings and Darwin `en0` interface binding remain for Phase 3.

---

## Boot Architecture

```text
MT6897 BootROM -> Preloader -> Xiaomi LK (untouched)
  -> Slot B boot_b (Android Boot Header v4, packed by pack_degas_v4.py)
       -> degas_boot_stub.S
            -> Project Mu UEFI (mu-silicium-degas-fork + hakios patch)
                 -> degas_xnu_loader.efi
                      ├─ Read-only EROFS/Ext4 vendor firmware probe (v080/fs/)
                      ├─ Optional UEFI MTU3 USB ADB console (v080/usb/)
                      └─ Hand off DTB + FirmwarePack + payload to XNU 12377.121.6
                           ├─ MT6897 platform drivers (UFS, Mali-G615 CSF, FT3683, CPUFreq, PMIF, ConnInfra)
                           ├─ BoardPanthor + MiniIOMobileFramebuffer + MiniIOSurface
                           └─ /sbin/launchd -> iOS 27.2 (24B119) + HakiosMetal.bundle + Mesa 26.2.5 Panfrost v11
```

**Safety invariant:** Slot A (Android), `lk_a`/`lk_b`, `preloader`, and `misc` are never modified by this port.

---

## Repository Layout

```text
hakios-degas/
├── patches/
│   ├── xnu-12377-degas.patch              # Unified diff against XNU 12377.121.6 + HakiOS
│   ├── mesa-26.2.5-degas-panfrost-air.patch # Unified diff against upstream Mesa 26.2.5
│   └── mu-silicium-degas-hakios.patch     # Unified diff against mu-silicium-degas-fork
├── xnu/
│   ├── bsd/dev/board/                     # MT6897 kernel drivers (Mali CSF/MMU/Sched, ConnInfra, UFS, FT3683, CPUFreq, PMIF, Buttons)
│   ├── iokit/Kernel/                      # BoardPanthor IOKit user client & Panthor UAPI headers
│   ├── host-tests/                        # Host ASan/UBSan test suites (BoardPanthor, mtk_conninfra, mtu3_adb, EROFS/Ext4, GPT fwpack)
│   └── qemu-proof/                        # 38-gate automated QEMU verification harness (includes HKLG persist-log gate)
├── uefi/
│   └── loader/                            # degas_xnu_loader.c, handoff.S, v080/fs (EROFS/Ext4/GPT), v080/usb (MTU3 ADB)
├── bootimg/                               # degas_boot_stub.S, assemble_degas_hakios.py, pack_degas_v4.py, Stage 0 probe
├── mesa/
│   ├── overlay/                           # AIR->NIR compiler (src/compiler/air/), hakios-drm shim, Valhall v11 genxml & compiler
│   ├── scripts/                           # Mesa run patch helpers
│   ├── tests/                             # Host AIR/Panfrost shader & format tests
│   ├── cross-darwin-arm64e.ini            # Meson cross file for Darwin arm64e
│   └── exported-symbols.txt               # libhakiosair.dylib export list
├── metal/
│   ├── src/                               # HakiosMetal.bundle Objective-C/C++ Metal runtime & AIR bridge
│   ├── sb/                                # SpringBoard / StatusBar / HEIC hooks
│   ├── host-tests/                        # Host Metal runtime unit tests + Darwin shims
│   └── scripts/                           # Bundle build scripts
├── userland/                              # iOS 27 userland injectors (inject_mad, inject_quiesce) & tests
├── devices/degas/                         # Device metadata & input checksum manifest
├── soc/                                   # MT6897 SoC definition (mt6897.toml)
├── experiments/                           # Milestone M1-M12 bring-up prototypes & DTS experiments
├── reports/                               # M1-M12 verification JSON/SHA-256 manifests & QEMU boot captures
├── tools/                                 # Inspection, verification, and firmware header generator (mk_mali_csffw.py)
├── tests/                                 # Python static model & verification tests (100 tests)
├── docs/                                  # Platform notes and Panthor/Metal architecture notes
└── upstream.lock.json                     # Pinned upstream revisions
```

---

## Building & Running Host Tests

### 1. Generate the Mali CSF firmware C array (from your own device)

Extract `/vendor/firmware/mali_csffw.bin` from your Xiaomi 14T (HyperOS OS3.0.306 EEA) and run:

```bash
python3 tools/mk_mali_csffw.py /path/to/mali_csffw.bin xnu/bsd/dev/board/mtk_mali_csffw_blob.c
```

### 2. Run host unit tests (no phone required)

```bash
# Python static platform & verification tests (100 tests)
python3 -B -m unittest discover -s tests -v

# MT6897 Connsys / MT6637 Phase 1 + Phase 2 WFSYS driver test suite (21 suites, ASan + UBSan)
cc -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
   -I xnu/bsd/dev/board \
   xnu/host-tests/test_mtk_conninfra.c \
   -o /tmp/test_mtk_conninfra && /tmp/test_mtk_conninfra

# UEFI MTU3 USB ADB state machine tests (pass a test GPT/super disk image)
cc -O2 -g -Wall -Wextra -fsanitize=address,undefined \
   -I uefi/loader/v080/usb \
   xnu/host-tests/test_mtu3_adb.c \
   -o /tmp/test_mtu3_adb && /tmp/test_mtu3_adb /path/to/test_gpt_super.img
```

### 3. Apply patches to upstream trees

- **XNU 12377.121.6 + HakiOS** (`oosexgang/hakios-xnu-kernel`, `darwin` branch):
  Apply `patches/xnu-12377-degas.patch` and copy `xnu/bsd/` + `xnu/iokit/` (plus your locally generated `mtk_mali_csffw_blob.c`) into the tree.
- **Mesa 26.2.5**:
  Apply `patches/mesa-26.2.5-degas-panfrost-air.patch` and overlay `mesa/overlay/` onto upstream Mesa 26.2.5, then cross-compile with `mesa/cross-darwin-arm64e.ini`.
- **Project Mu UEFI** (`sigmapro555eshkere/mu-silicium-degas-fork`):
  Apply `patches/mu-silicium-degas-hakios.patch`.

---

## Credits & References

- [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) & [oosexgang/xnu-uefi](https://github.com/oosexgang/xnu-uefi) for upstream HakiOS XNU, AIR compiler, Metal runtime, and UEFI v0.8.0 architecture
- [sigmapro555eshkere/mu-silicium-degas-fork](https://github.com/sigmapro555eshkere/mu-silicium-degas-fork) for Xiaomi 14T (`degas`) Project Mu UEFI bring-up and MT6897 Connsys/ATF hardware documentation
- [lizi600jin/hakios-xaga](https://github.com/lizi600jin/hakios-xaga) for MediaTek MT6895 + MT6637 CONNSYS & Mali CSF reference patterns
- Mesa / Collabora Panfrost & Panthor developers
