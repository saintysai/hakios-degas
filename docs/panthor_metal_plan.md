# Userland Metal -> AIR -> NIR -> Arm Valhall (Mali-G615) Mesa Panfrost/Panthor Audit & Prototype Plan

**Target Platform:** Xiaomi 14T (`degas`) / MediaTek MT6897 (Dimensity 8300-Ultra) — **Arm Mali-G615 MC6** (`0x13000000`) running Darwin 27 (iOS 27.2) on XNU 12377  
**Workspace:** `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/` on `degas-build-vm.boxd`  
**Date:** 2026-12-15  

---

## 0. Executive Summary & Critical Hardware Architecture Finding

### CRITICAL CORRECTION: Mali-G615 Is Valhall **v11** (`arch 11.8`, `0xb8a3`), NOT Valhall v10 (`arch 10.8`, `0xa867`)

Direct verification against `upstream/linux-degas-01/drivers/gpu/drm/panthor/panthor_hw.c`, `panthor_fw.c`, Mesa 25.0.7 `src/panfrost/lib/pan_props.c`, and Mesa 26.2.5 `src/panfrost/model/pan_model.c` + `src/panfrost/compiler/bifrost/` proves:

| Hardware Model | `GPU_PROD_ID` (`arch_major, prod_major`) | Hex `gpu_id` prefix | Arch | Generation / Frontend | CSF Firmware Path |
| --- | --- | --- | --- | --- | --- |
| Mali-G52 (Helio G85 / `mtk-helio`) | `(7, 2)` | `0x7212` / `0x7402` | `7.x` | Bifrost **v7** (JM) | None (Job Manager) |
| **Mali-G610** (RK3588 etc.) | `(10, 7)` | **`0xa867`** | **`10.8`** | Valhall **v10** (CSF) | `arm/mali/arch10.8/mali_csffw.bin` |
| **Mali-G615 MC6 (Xiaomi 14T `degas` / MT6897)** | **`(11, 3)`** (or `(11, 2)` < 7 cores) | **`0xb8a3`** (e.g. `0xb8a31030` r1p3) | **`11.8`** | **Valhall v11 (CSF)** | **`arm/mali/arch11.8/mali_csffw.bin`** |

**Why this matters (verified in Mesa 25.0.7 vs Mesa 26.2.5 source & live disassembly):**
1. **Mesa 25.0.7** (pinned by `mtk-helio/tools/mk-mesa.sh` and `darwin27/graphics/arcturus/tools/mk-mesa.sh`) **supports up to Valhall v10 (`0xa867`, Mali-G610) ONLY**. Its `panfrost_model_list[]` stops at `0xa867` / `0xac74`, `pan_screen.c` calls `unreachable()` for `arch == 11`, and its Valhall compiler backend has **zero `arch >= 11` ISA fixes**.
2. **Valhall v11 (`Mali-G615`) has breaking ISA differences from v10 (`Mali-G610`)**, explicitly implemented in **Mesa 26.2.5** (`src/panfrost/compiler/bifrost/`):
   - **Removed v10 instructions:** `V2F32_TO_V2F16` (packed F16 conversions), `FROUND.v2s16`, `IABS.v4s8`, `IADD.v4s8`, `ISUB.v4s8`, 16-bit `frexp_*`, and `hadd` (`bifrost_nir.c:59-164`, `bifrost_compile.h:86,149`, `bifrost_nir_algebraic.py:59-66`).
   - **Changed instruction bitfield:** `LD_VAR_BUF_IMM_F16` / `LD_VAR_BUF_IMM_F32` moved its immediate index field from bit **16** (v10) to bit **8** (v11+) (`va_pack.c:556`).
   - **Changed preload semantics:** `load_front_face` (`BI_PRELOAD_PRIMITIVE_FLAGS`) must mask `& 1` on `arch >= 11` because v11 added upper status bits (`bifrost_compile.c:2022`).
   - **Changed TLS scratch alignment:** `scratch_access_size_align_v11()` replaces `scratch_access_size_align_v9()` (`bifrost_nir.c:795`).
   - **CSF command stream builder:** `src/panfrost/genxml/cs_builder.h` has explicit `#if PAN_ARCH >= 11` scoreboard wait & `CS_RUN_FULLSCREEN_SR_COUNT` paths (while reusing `v10.xml` descriptor structures — upstream Mesa 26.2.5 skips `11` in `pan_model_list[]` and `pan_screen.c`, so adding `VALHALL_MODEL(PAN_PROD_ID(11, 8, 3), 0, "G615", ...)` + `case 11:` dispatching v10 descriptors with `PAN_ARCH=11` / v11 compiler is small and clean).
3. **Live Proof:** Compiling real iOS 27 `QuartzCore.framework/default.metallib` shaders with Mesa 26.2.5 for `0xa8670000` (v10) vs `0xb8a31030` (v11 Mali-G615) produced **different machine code on 20 / 195 shaders** (including `glass_background_all_lpf/lph`, `glass_background_sdf_*`, `variable_blur_frag_lph`, `home_affordance_base_lph`, `luma_boost_lph`). In `luma_boost_lph`, v10 emitted `V2F32_TO_V2F16` whereas v11 lowered it to scalar `FADD.f32 rN.h0, rN^, 0x0.neg`. Emitting v10 bytecode onto real Mali-G615 v11 silicon would fault or corrupt rendering.

### Summary of Hands-On Prototypes Verified in `work/degas-mali-mesa-01/`

| Prototype | Target | Result |
| --- | --- | --- |
| **1. Host `air2valhall` (Mesa 25.0.7 + `darwin27` AIR)** | Valhall v10 (`0xa867`, Mali-G610) | **179 / 203 (88.2%)** non-tile iOS 27 QuartzCore shaders compiled (471,168 B); full Valhall disasm verified on `std_vert0_lpf`, `glass_background_minimal_lpf`, `dynamic_system_ootf_decimate`. |
| **2. Host `air2valhall26` (Mesa 26.2.5 + ported `darwin27` AIR)** | **TRUE Mali-G615 Valhall v11 (`0xb8a31030`, arch 11.8)** | **195 / 203 (96.1%)** iOS 27 QuartzCore shaders compiled (**155/156 = 99.4% fragment**, **32/32 = 100% Liquid Glass**, 498,688 B); **274 / 274 (100%)** `AppleMetalGLRenderer` (95,872 B); **43 / 44 (97.7%)** `RenderBox` (62,464 B). Porting `darwin27` AIR frontend to Mesa 26.2.5 took only **7 mechanical NIR API edits**. |
| **3. Cross-compiled `libOSMesa.8.dylib` / `libhakiosair.dylib` (Mesa 25.0.7)** | **Darwin 27 `arm64e`** (`panfrost` v10 + `panthor` CSF + `softpipe` + `air_metal.c`) | Built cleanly (**`11658176` B**, `pacstrip` 0 unsupported insns, `ldid -S` signed, SHA-256 `e25198a3384cb2963e1ca705133f818bea28df15b11347be9b89c406056ce804`); exports **42 `_rwa_*`** Metal runtime symbols + **1,296 `_gl*`** symbols; links `_panfrost_cmdstream_screen_init_v10`, `_csf_init_batch_v10`, `_panthor_kmod_ops`, `_bifrost_compile_shader_nir`, `_air_to_nir`. |

---

## 1. Inventory of Existing Mesa / Metal / Panfrost Assets on `degas-build-vm.boxd`

### 1.1 Host Environment & Toolchains
- **Host:** `degas-build-vm` (`Linux 6.18.0+ x86_64`, Ubuntu 24.04), `gcc 13.3.0`, `clang 18.1.3` (`/usr/bin`) + **LLVM/Clang 20** (`/usr/lib/llvm-20/bin/{clang,clang++,ld64.lld,llvm-ar,llvm-ranlib,llvm-strip,llvm-nm,llvm-otool,llvm-install-name-tool}`), `bison 3.8.2`, `flex 2.6.4`, `python3 3.12.3`, `uv`.
- **Disk Space:** `/dev/vda` 98G total, 27G free after our prototype builds (all prototype files total ~1.9 GB inside `work/degas-mali-mesa-01/`).
- **Pre-existing iOS Cross Toolchain & SDK (read-only, untouched):**
  - Cross compiler wrappers: `/home/boxd/HakiOS-degas/work/xnu-degas-01/deps/host/bin/{xnu-clang,xnu-clang++,ld64,strip,nm,otool,install_name_tool}`
  - iOS SDK: `/home/boxd/HakiOS-degas/work/xnu-sdk-01/iPhoneOS16.5.sdk`
  - Darwin 27 arm64e tools: `/home/boxd/HakiOS-degas/work/ios27-rootfs-01/hostbin/{pacstrip,ldid}`
- **No pre-existing Mesa source trees or tarballs** were present in `/home/boxd` prior to this work; both `mesa-25.0.7.tar.xz` (44.6 MiB) and `mesa-26.2.5.tar.xz` (65.4 MiB) were fetched cleanly from `https://archive.mesa3d.org/` into `work/degas-mali-mesa-01/`.

### 1.2 `upstream/mtk-helio` Assets (HEAD `fa0e15f`, XNU 8796 / iOS 16.5 / Helio G85 Mali-G52)
- **Mesa Build & Patches (targets Mesa `25.0.7`, SHA-256 `592272df...`):**
  - `upstream/mtk-helio/tools/mk-mesa.sh` — cross-builds `libOSMesa.8.dylib` (+ optional `air_run`) with `DRIVERS=softpipe,panfrost` (`-Doptimization=s`).
  - `upstream/mtk-helio/tools/air/mk-host.sh` & `tools/mesa/host-air.sh` — host x86_64/macOS test builds.
  - `upstream/mtk-helio/tools/mesa/air-frontend.patch` (574 B) — adds `subdir('air')` to `src/compiler/meson.build`.
  - `upstream/mtk-helio/tools/mesa/air-metal.patch` (3,310 B) — builds standalone `libhakiosair.dylib` + `air_metal_test` (under freedreno dir).
  - `upstream/mtk-helio/tools/mesa/air-panfrost.patch` (1,490 B) — builds `air_run` against `driver_panfrost` + `driver_softpipe` on Darwin.
  - `upstream/mtk-helio/tools/mesa/panfrost-darwin.patch` (10,506 B) — wires `src/hakios-drm/hakios_drm.c` into `libpankmod_lib`, redirects `pan_kmod.h` mmap & `pan_bo.c` unmap to `hakios_drm_map`/`hakios_drm_unmap`, maps IOSurface IDs in `pan_kmod.c`, hooks `panfrost_drm_screen_create()` in `osmesa_target.c`, **restricts Darwin Panfrost builds to Bifrost `['7']` alone** (`src/panfrost/lib/meson.build`, `src/gallium/drivers/panfrost/meson.build`, `pan_shader.c`, `pan_screen.c`), adds 256 B transient pool overrun slack (`pan_mempool.c`), and adds submit/blend perf counters.
  - `upstream/mtk-helio/tools/mesa/panfrost-hakios-perf.patch` (13,848 B) — pushes all UBOs (`pushable_ubos = ~0u`, boot-arg `pushubo=0`), adds `hakios_widen_ubo16()` (widens 16-bit constant UBO loads to 32-bit so `bi_opt_push_ubo` promotes Metal `half` uniforms into FAU registers), adds `hakios_scratch_to_regs()` (promotes small private arrays up to 64 words out of TLS scratch into SSA registers), and disables Transaction Elimination (`pan_resource.c`) because IOSurface backing memory mutates behind Panfrost's CRC cache.
  - `upstream/mtk-helio/tools/mesa/panfrost-osmesa-air.patch` (2,111 B) — compiles `src/compiler/air/air_metal.c` + `idep_air` directly into `libOSMesa.8.dylib` on Darwin+Panfrost so `libhakiosair.dylib` is a symlink to `libOSMesa.8.dylib`.
  - `upstream/mtk-helio/tools/mesa/hakios-drm/{hakios_drm.c,xf86drm.h}` — IOKit `IOConnectCallStructMethod` / `IOConnectMapMemory64` libdrm shim targeting `HakiosMali` (hardcoded to `"panfrost"` JM ioctl numbers `0x40..0x48`).
- **Metal Runtime & Gallium Bridge:**
  - `upstream/mtk-helio/tools/mesa/air/{air_metal.c,air_metal.h,air_metal_test.c}` — **ONLY present in `mtk-helio`!** Complete Gallium `pipe_screen`/`pipe_context` implementation of the `rwa_*` C ABI supporting `GALLIUM_PANFROST`, `GALLIUM_FREEDRENO`, and `GALLIUM_SOFTPIPE`.
  - `upstream/mtk-helio/userland/src/hakiosmetal.m` + `userland/src/metal/{air,argenc,blit,buffer,cmdbuf,command,compute,draw,drawable,import,log,perf,pipeline,plib,recipes,render,run,shape,surfaces,texture,worker}.cpp` + `rwm.h` — ObjC `HakiosMetalDevice` (`_MTLDevice` / `MTLDeviceSPI`) + C++20 command/resource/pipeline layer loading `/hakios/lib/libhakiosair.dylib` via `dlopen`.
  - Kernel side: `upstream/mtk-helio/kernel/overlay/iokit/Kernel/HakiosMali.cpp` & `bsd/dev/mtk_mali.c` (Mali-G52 JM hardware driver).

### 1.3 `upstream/darwin27` Assets (HEAD `e0a081a`, XNU 12377 / iOS 27.2)
- `components/metal/` no longer exists at HEAD — it was superseded by `upstream/darwin27/graphics/arcturus/` (**ArcturusEngine**, direct Adreno A6xx/A7xx PM4 command-stream compiler without Gallium/OSMesa).
- **Crucial Upgraded AIR Frontend in `upstream/darwin27/graphics/arcturus/tools/mesa/air/`:**
  Compared against `mtk-helio/tools/mesa/air/`, the `darwin27` AIR frontend is substantially newer and REQUIRED for iOS 27 Liquid Glass:
  - `air_to_nir.c`: **8,740 lines** vs 4,644 lines in `mtk-helio` (+4,096 lines: AIR 2.7, `air.global_bindings`, linked functions, control-byte constant folding, tessellation eval, SIMD group ops, cube face reads/writes, `interface_only` reflection).
  - `air_intrinsics.c`: **2,975 lines** vs 1,996 lines (+979 lines: `llvm.minnum`/`maxnum`, `llvm.abs`, `llvm.bitreverse`, `sincos`, etc.).
  - `air_stitch.c`: **224 lines** (Darwin 27 only: `MTLFunctionStitchingGraph` support).
  - `nir_air.h`: **689 lines** vs 392 lines.
  - `runtime/hakios_metallib.c` & `src/metallib.cpp`: universal fat metallib (`0xcafebabe`) unwrapper selecting `CPU_TYPE_AIR64 = 0x01000017`.
- `upstream/darwin27/darwin/userland/mesa26e.sh`: cross-build script already targeting **Mesa `26.2.5`** (`arm64e`, `pacstrip`, `ldid`) for OSMesa+freedreno.
- `upstream/darwin27/Documentation/{metal-plugin.md,metal-glass.md}`: documents Darwin 27 Liquid Glass bring-up, backboardd `MetalPluginName`/`MetalPluginClassName` registration, and iOS 27 QuartzCore shader coverage.

### 1.4 Real iOS 27 Metallib Corpus on `degas-build-vm.boxd`
- `/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib` (**8,682,464 bytes**):
  - Fat universal container (`0xcafebabe`, 2 slices):
    - Slice 0: `CPU_TYPE_AIR64 (0x01000017)`, subtype `0xd`, offset `0x30`, size **2,711,492 bytes** (`MTLB` header, **249 functions**: 203 standard vertex/fragment/compute + 46 Apple-tile-memory `air.imageblock` shaders).
    - Slice 1: `0x01000013` (Apple GPU binary), offset `0x296000`, size 5,970,912 bytes.
- Plus dozens of other real iOS 27 metallibs (`AppleMetalGLRenderer.bundle/default.metallib` 274 funcs, `RenderBox.framework/default.metallib` 109 funcs, `CoreImage`, `ARKit`, `VideoProcessors`, `ShaderGraph`, `MercuryPosterExtension`).

---

## 2. Metal Runtime Architecture for Mali-G615

### 2.1 `ArcturusEngine` vs Gallium `hakiosmetal.m + libhakiosair.dylib`

| Layer | (a) `ArcturusEngine` (`darwin27/graphics/arcturus/`) | (b) `hakiosmetal.m` + `userland/src/metal/` + `air_metal.c` (`mtk-helio`) |
| --- | --- | --- |
| **Target GPU** | **Adreno A6xx/A7xx ONLY** (hand-written PM4 Type 4/7 packet emitter, GMEM tile planner, `fdl6_layout` UBWC, `ir3` ISA linker). | **GPU-agnostic via Mesa Gallium3D** (`pipe_screen` / `pipe_context`): runs on **Panfrost (Mali)**, **Freedreno (Adreno)**, AND **Softpipe (CPU)**. |
| **Shader Backend** | Direct `libair.a` -> NIR -> Mesa `ir3` static archives (`compiler.cpp`). | `air_metal.c` (`libhakiosair.dylib`) -> `libair.a` -> NIR -> `pipe->create_{vs,fs,compute}_state()` -> **Panfrost Valhall compiler**. |
| **Command Submission** | Direct `CP_DRAW_INDX_OFFSET` / `LOAD_STATE6` PM4 streams over `HakiosGPU` (msm). | Mesa Gallium Panfrost `pan_csf.c` builds **Valhall CSF command streams** and submits via `panthor_kmod.c` -> `hakios-drm` -> XNU IOKit. |
| **iOS 27 Readiness** | Has iOS 27 `ArcturusEngineCA.m` SPIs, fat metallib unwrapping, control-byte uber-shader folding, persistent `.stage`/`.kernel` cache. | Written for iOS 16.5 (`hakiosmetal.m`), already proven on real Mali-G52 hardware (CoreAnimation + Metal with `camtl=1`, `rwm-recipes.txt`), needs iOS 27 SPI updates & `darwin27` AIR frontend merged in. |
| **Verdict for Mali-G615** | **Do NOT port `ArcturusEngine`'s PM4 backend to Mali** (100% Adreno-specific). Reuse its **iOS 27 ObjC SPI overrides, fat-metallib parser, and shader-cache/folding ideas** only! | **PRIMARY ARCHITECTURE FOR DEGAS MALI-G615:** Run **Mesa 26.2.5+ Panfrost Gallium (Valhall v11 CSF)** behind `air_metal.c` (`libhakiosair.dylib`) + upgraded `hakiosmetal.m` (with iOS 27 Metal SPIs from `ArcturusEngineCA.m` + `darwin27` AIR frontend). |

### 2.2 Verification: Did `mtk-helio` Already Run Metal / CoreAnimation on Mali?
**YES — verified in `mtk-helio` source:**
- `mtk-helio/tools/mk-mesa.sh` builds Mesa 25.0.7 with `DRIVERS=softpipe,panfrost` and `panfrost-osmesa-air.patch`, embedding `air_metal.c` + `libair.a` inside `libOSMesa.8.dylib`.
- `mtk-helio/userland/build.sh:347-363` installs `HakiosMetal.bundle` (`hakiosmetal.m` + 21 `userland/src/metal/*.cpp` modules) and symlinks `/hakios/lib/libhakiosair.dylib -> libOSMesa.8.dylib`.
- `mtk-helio/tools/mesa/air/air_metal.c` explicitly supports `#elif defined(GALLIUM_PANFROST)` in `rwa_device_open()`, sets `screen_lowers_io(screen)` for `"Panfrost"` (leaving I/O lowering to `pan_shader_preprocess` so `nir_lower_viewport_transform` transforms vertex `gl_Position`), caches `pipe_surface *rt` per texture so `panfrost_get_batch` merges draws into a single tile pass, and carries Panfrost performance telemetry (`hakios_pan_submit_ns`, `hakios_pan_blend_compiles`, `hakios_pan_variant_compiles`).
- `mtk-helio/userland/src/inject.c` supports `boot-arg camtl=1` + `QuartzCore-default.metallib` + `rwm-recipes.txt` warm-start to drive CoreAnimation's Metal renderer in `backboardd` directly on Mali-G52 (Helio G85).

### 2.3 Required Changes: Bifrost v7 JM (Mali-G52) -> Valhall v11 CSF (Mali-G615) + iOS 27

1. **Upgrade Mesa base from `25.0.7` to `26.2.5` (or `26.3.x`)** for native **Valhall v11 (`arch 11.8`) ISA compiler support** + SSA register allocator + improved NIR lowering (takes only 7 mechanical NIR API edits in `darwin27`'s `air/` frontend, already verified in Prototype 2!).
2. **Add Mali-G615 (`v11`) model + dispatch entry in Mesa 26.2.5:**
   - `src/panfrost/model/pan_model.c`: add `VALHALL_MODEL(PAN_PROD_ID(11, 8, 3), 0, "G615", "G715", MODEL_ANISO(ALL), MODEL_TB_SIZES(32768, 16384), MODEL_RATES_X(4, 8, 16, 64, 64, 16))` (and `PAN_PROD_ID(11, 8, 2)` variant if needed after live hardware `GPU_ID` read).
   - `src/gallium/drivers/panfrost/pan_screen.c`: add `case 11:` (either invoking `panfrost_cmdstream_screen_init_v10(screen)` if reusing v10 descriptors, or building `panfrost-v11` using `v10.xml` with `PAN_ARCH=11` so `cs_builder.h` enables its `#if PAN_ARCH >= 11` scoreboard/fullscreen paths — **note:** verify `v10.xml` + `PAN_ARCH=11` compilation cleanly in Meson).
   - `src/panfrost/lib/meson.build` & `src/gallium/drivers/panfrost/meson.build`: change Darwin's `['7']` to `['10']` (or `['11']` once `v11` build target is added) so binary size stays ~11–12 MB.
3. **Merge `darwin27` AIR frontend + `air_metal.c` fixes:**
   - Use `darwin27/graphics/arcturus/tools/mesa/air/` (with the 7 Mesa 26.2.5 API fixes) instead of `mtk-helio`'s older `air/`.
   - Unwrap universal fat metallibs (`0xcafebabe`, `CPU_TYPE_AIR64 = 0x01000017`) in `air_metallib_parse()` / `hakiosmetal.m`.
   - Add 3 tiny NIR passes in `air_metal.c` for Panfrost/Valhall:
     - Rewrite `nir_intrinsic_demote` / `demote_if` -> `nir_intrinsic_terminate` / `terminate_if` (mandatory for iOS 27 Liquid Glass `glass_background_*` shaders!).
     - Widen 16-bit `image_store` values to 32-bit (`pan_nir_lower_image.c:200` asserts `orig_type == 32` on `read_write_surf_compute`, `rgb_to_420f`, `inplace_copy_lph`).
     - Handle dynamic `workgroup_size_variable` for `load_num_subgroups` (for `compute_apl_fast`).
   - Port `panfrost-hakios-perf.patch` (`hakios_widen_ubo16`, `hakios_scratch_to_regs`, `pushable_ubos = ~0u`, disable Transaction Elimination on IOSurfaces) to Mesa 26.2.5.
4. **Replace Panfrost JM `hakios-drm` shim with Panthor CSF `hakios-drm` + `panthor_kmod.c` Darwin patches** (detailed in Section 3 below).
5. **Upgrade `hakiosmetal.m` ObjC plugin to iOS 27 Metal SPIs:**
   - Port the Darwin 27 SPI methods, `productName = "Paravirtual device"` (for MPS blurs), `MTLGPUFamilyApple2` cap (prevents CA from picking unsupported `air.imageblock` tile shaders), and `default.metallib` / `default.pipelinelib` handling from `ArcturusEngineCA.m` onto the Gallium `rwa_*` backend.
   - Note on Mesa 26.2.5 OSMesa removal check: verify whether Mesa 26.2.5 still ships `src/gallium/targets/osmesa` (in Mesa 25.1+ OSMesa was deprecated/removed upstream!). On iOS 27 CoreAnimation has **NO OpenGL ES renderer left** (`Documentation/metal-plugin.md`), so we do **NOT** need OSMesa at all — build a standalone `libhakiosair.dylib` target directly in `src/gallium/drivers/panfrost/meson.build` (just like `air-metal.patch` does for freedreno!), which shrinks the dylib even further by dropping all of `libmesa`/`libglsl`/`libglapi`!

---

## 3. Panthor CSF Kmod & `hakios-drm` XNU IOKit Contract

Auditing `src/panfrost/lib/kmod/pan_kmod.c`, `panthor_kmod.c`, `src/gallium/drivers/panfrost/pan_csf.c`, and `include/drm-uapi/panthor_drm.h` yields the exact kernel/userland boundary:

### 3.1 Driver Discovery & Version
- `pan_kmod_dev_create()` dispatches on `drmGetVersion(fd)->name`:
  - `"panfrost"` -> `panfrost_kmod_ops` (JM: v4–v9)
  - **`"panthor"`** -> `panthor_kmod_ops` (CSF: v10–v14)
- `hakios_drm.c` MUST return `version->name = "panthor"`, `version_major = 1`, `version_minor = 0` (or `1.2` if `TIMESTAMP_INFO` & `GROUP_PRIORITIES_INFO` queries are implemented).

### 3.2 Complete Panthor Ioctl Table (13 ioctls, selectors `0x40..0x4c`)

| Selector | DRM Ioctl | Direction / Role in Mesa Panfrost CSF |
| --- | --- | --- |
| `0x40` | `DRM_IOCTL_PANTHOR_DEV_QUERY` | Queries `GPU_INFO` (`gpu_id=0xb8a3xxxx`, `shader_present`, `tiler_features`, `mmu_features`, `l2_features`), `CSIF_INFO` (CSF iface regs/slots), optional `TIMESTAMP_INFO` (v1.1+), `GROUP_PRIORITIES_INFO` (v1.2+). |
| `0x41` | `DRM_IOCTL_PANTHOR_VM_CREATE` | Creates an Arm Mali LPAE 48-bit GPU address space (`vm_id`) for the context/screen. |
| `0x42` | `DRM_IOCTL_PANTHOR_VM_DESTROY` | Destroys a GPU VM. |
| `0x43` | `DRM_IOCTL_PANTHOR_VM_BIND` | **Key CSF difference vs JM:** Userland chooses GPU VAs (`util_vma_heap`) and issues explicit `MAP` / `UNMAP` / `SYNC_ONLY` operations (sync or async) binding BO handles to GPU VAs with `READONLY` / `NOEXEC` / `UNCACHED` flags. |
| `0x44` | `DRM_IOCTL_PANTHOR_VM_GET_STATE` | Checks `USABLE` vs `UNUSABLE` (page fault / GPU reset detection). |
| `0x45` | `DRM_IOCTL_PANTHOR_BO_CREATE` | Allocates a GPU buffer object (`size`, `flags`, `exclusive_vm_id` -> `handle`). |
| `0x46` | `DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET` | Returns mmap cookie for BO (mapped via `hakios_drm_map(fd, handle, size)` on Darwin). |
| `0x47` | `DRM_IOCTL_PANTHOR_GROUP_CREATE` | Creates a CSF scheduling group + command stream queues (`queues[]` ringbuffers, priority, core masks) -> `group_handle`. |
| `0x48` | `DRM_IOCTL_PANTHOR_GROUP_DESTROY` | Destroys CSF scheduling group. |
| `0x49` | `DRM_IOCTL_PANTHOR_GROUP_SUBMIT` | Submits CSF command stream slices (`queue_index`, `stream_addr`, `stream_size`, `latest_flush`, `syncs[]` wait/signal timeline syncobjs) to the MCU CSF firmware. |
| `0x4a` | `DRM_IOCTL_PANTHOR_GROUP_GET_STATE` | Queries `TIMEDOUT` / `FATAL_FAULT`. |
| `0x4b` | `DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE` | Allocates dynamically growable Valhall CSF tiler heap chunks + header VA (for tiler OOM handling). |
| `0x4c` | `DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY` | Frees tiler heap. |
| `0x09` | `DRM_IOCTL_GEM_CLOSE` | Releases BO handle. |
| `0x7c`–`0x7e` | HakiOS custom selectors | `0x7e` IOSurface describe/import (`drmPrimeFDToHandle`), `0x7d` `HAKIOS_WAIT` fence wait, `0x7c` `hakios_drm_surface_seq` display sync. |

### 3.3 Three Darwin Runtime Traps Audited in `panthor_kmod.c` & `hakios_drm.c`
All three compile without warnings on Darwin (as verified in Prototype 3) yet **would fail at runtime on XNU** unless explicitly patched:
1. **`LATEST_FLUSH_ID` MMIO `os_mmap()` (`panthor_kmod.c:153,197`):** Calls `os_mmap(0, getpagesize(), PROT_READ, MAP_SHARED, fd, DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET)`. Since `fd` is `/dev/null` on Darwin, this fails immediately at device init. **Fix:** Guard with `#ifdef __APPLE__` and call `hakios_drm_map_flush_id(fd)` (mapping a dedicated read-only page via `IOConnectMapMemory64` with sentinel memory type, e.g. `0xfffffffe`, exposing the kernel's flush-ID counter or GPU `LATEST_FLUSH_ID` page).
2. **Ioctl Low-Byte Collisions in `hakios_drm.c:391-438`:** Existing `hakios_drm.c` intercepts low bytes `0x40` (panfrost SUBMIT), `0x42` (panfrost CREATE_BO), `0x43` (panfrost MMAP_BO), `0x48` (panfrost MADVISE) assuming JM structs. Under Panthor those exact low bytes are `DEV_QUERY` (`0x40`), `VM_DESTROY` (`0x42`), `VM_BIND` (`0x43`), and `GROUP_DESTROY` (`0x48`)! **Fix:** Add a separate `panthor` mode flag in `hakios_drm.c` (`drmOpenWithType("panthor", ...)`) that dispatches Panthor selectors cleanly without applying JM `parked_take`/`MADVISE` shortcuts to the wrong ioctl numbers, and tracks timeline syncobj points (`drmSyncobjTimelineWait`, `drmSyncobjTransfer`) accurately on `GROUP_SUBMIT` (`0x49`).
3. **`DMA_BUF_IOCTL_{EXPORT,IMPORT}_SYNC_FILE` on Imported IOSurfaces (`panthor_kmod.c:434-664`):** On shared/imported BOs, `panthor_kmod_bo_wait()` and `panthor_kmod_bo_get_sync_file()` call `drmPrimeHandleToFD()` + `DMA_BUF_IOCTL_*`, which always return `ENOSYS` on Darwin. **Fix:** Under `#ifdef __APPLE__`, keep BO synchronization on the BO's own syncobj / `hakios_drm_wait_seq()` path without calling `drmPrimeHandleToFD()`.

---

## 4. Hands-On Prototype Build & Test Results (Exact Observed Outputs)

All work was performed strictly inside `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/`. Zero existing repositories or directories were modified.

### 4.1 Prototype 1 — Host `air2valhall` on Mesa 25.0.7 + `darwin27` AIR Frontend (Valhall v10, `0xa867`)
- **Build:** `build-host-25/src/panfrost/air2valhall` (25 MB x86_64 host binary, Meson + Ninja `[412/412]` + `air2valhall`, 0 errors).
- **Pipeline:** Fat `0xcafebabe` AIR64 unwrap -> `air_to_nir` (with default 0 function constants via `air_module_function_constants`) -> `nir_lower_system_values` -> `nir_lower_compute_system_values` -> `bifrost_preprocess_nir` -> `pan_nir_lower_static_noperspective` -> `demote`->`terminate` -> sysval UBO lowering -> Valhall resource-table index lowering -> `bifrost_compile_shader_nir(gpu_id=0xa867)` -> `disassemble_valhall()`.
- **Full Corpus Result on iOS 27 `QuartzCore.framework/default.metallib`:**
  ```
  SUMMARY (QuartzCore.framework/default.metallib, gpu_id=0xa867 arch=10):
    total=249 entry_points=249 air_to_nir=203 valhall_compiled=179 backend_crashes=24 total_code_bytes=471168
    Stage breakdown (valhall=ok): 146 fragment, 28 vertex, 5 compute
    AIR refusals (46): 100% Apple-GPU tile shaders ("interface: an imageblock input"), never requested when MTLGPUFamily <= Apple2.
  ```
- **Report saved:** `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/quartzcore-valhall-v10-report.txt`

### 4.2 Prototype 2 — Host `air2valhall26` on Mesa 26.2.5 + Ported `darwin27` AIR Frontend (TRUE Mali-G615 Valhall v11, `0xb8a31030`)
- **Porting `darwin27` AIR frontend to Mesa 26.2.5 required only 7 mechanical NIR API updates:**
  1. `gl_shader_stage` -> `mesa_shader_stage` (`nir_air.h`) and `gl_shader_stage_name` -> `mesa_shader_stage_name`.
  2. `nir_copy_prop` -> `nir_opt_copy_prop` (`air2nir.c`).
  3. `def->parent_instr` -> `nir_def_instr(def)` (`air_to_nir.c`).
  4. `b.exact` -> `b.fp_math_ctrl` (`nir_fp_exact` / `nir_fp_fast_math`) (`air_to_nir.c`, `air_intrinsics.c`).
  5. `nir_eval_const_opcode(..., NULL, ...)` (added `uint16_t *poison` arg) (`air_to_nir.c`).
  6. `nir_get_ssbo_size(&c->b, 32, src)` and `nir_f2f32(..., nir_unpack_32_2x16_split_x(...))` (`air_to_nir.c`).
  7. `nir_block_create(c->b.impl)` and 3-arg `nir_shader_create(mem_ctx, stage, nir_options)` (`air_to_nir.c`).
- **Build:** `build-host-26/src/panfrost/air2valhall26` (36 MB x86_64 host binary, Meson + Ninja, 0 errors). Uses Mesa 26.2.5's official `pan_get_nir_shader_compiler_options(11, stage, false)` (`&bifrost_nir_options_v11`) -> `pan_preprocess_nir` -> `nir_lower_io` -> `pan_varying_collect_formats` / `pan_build_varying_layout_compact` -> `pan_postprocess_nir` -> `pan_shader_compile` -> `disassemble_valhall`.
- **Verified Multi-Library Corpus Results targeting TRUE Mali-G615 Valhall v11 (`gpu_id=0xb8a31030`, `arch=11`):**

| iOS 27 Metallib | Total Funcs | Entry Points | AIR -> NIR | **Valhall v11 Compiled** | Backend Crashes | Valhall v11 Code Bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `QuartzCore.framework/default.metallib` | 249 | 249 | 203 | **195 (96.1%)** | 8 | **498,688 B** |
| `AppleMetalGLRenderer.bundle/default.metallib` | 274 | 274 | 274 | **274 (100.0%)** | **0** | **95,872 B** |
| `RenderBox.framework/default.metallib` | 109 | 82 | 44 | **43 (97.7%)** | 1 | **62,464 B** |
| `CoreUI.framework/default.metallib` | 17 | 0 (all `air.visible`) | 0 | 0 | 0 | 0 B |

- **QuartzCore Stage & Register Breakdown (Mesa 26.2.5, Valhall v11 `0xb8a31030`):**
  - Stages compiled: **155 / 156 fragment (99.4%)**, **35 / 39 vertex (89.7%)**, **5 / 8 compute (62.5%)**.
  - **All 32 / 32 iOS 27 Liquid Glass shaders** (`glass_background_{minimal,e,r,re,c,ce,cr,all}_{lpf,lph}` and `glass_background_sdf_*_{lpf,lph}`) compiled cleanly!
  - Register pressure: **167 / 195 shaders fit in 32 work registers** (maximum Valhall thread occupancy); 28 large Liquid Glass SDF shaders (up to 8,481 NIR instrs -> 22,272 B) use 64 work registers.
- **Exact Diagnosis of the Only 8 Remaining QuartzCore Backend Crashes on Mesa 26.2.5 v11:**
  1. **3 shaders (`read_write_surf_compute`, `rgb_to_420f`, `inplace_copy_lph`):** `pan_nir_lower_image.c:200: lower_image_store: Assertion 'nir_alu_type_get_type_size(orig_type) == 32' failed` — Metal `air.write_texture_2d.v4f16` emits 16-bit `image_store`; needs a ~10-line NIR pass widening 16-bit `image_store` values to 32-bit before `pan_postprocess_nir`.
  2. **4 shaders (`fixed_vert_{lph,lpf}_{spc,gen}`):** `pan_nir_collect_varyings.c:191: walk_varyings: Assertion 'slots[location].index == index' failed` — specialized vertex shaders with function constants defaulted to 0 emit two `store_output` intrinsics targeting the same varying slot with different `driver_location` indices.
  3. **1 shader (`compute_apl_fast`):** `bifrost_nir.c:551: bi_lower_subgroups: Assertion '!b->shader->info.workgroup_size_variable' failed` — Metal compute shaders take dynamic threadgroup dimensions at dispatch time; `load_num_subgroups` requires dynamic lowering or dispatch-time specialization.
- **Verified Live Valhall v10 (`0xa8670000`) vs Valhall v11 (`0xb8a31030`) Machine Code Diff (`luma_boost_lph`):**
  ```diff
  -=== luma_boost_lph (stage=MESA_SHADER_FRAGMENT, gpu_id=0xa8670000, arch=10, bytes=256, regs=32) ===
  +=== luma_boost_lph (stage=MESA_SHADER_FRAGMENT, gpu_id=0xb8a31030, arch=11, bytes=384, regs=32) ===
      LD_TILE.v4.f32.slot0.wait0 @r0:r1:r2:r3, r1^, r0^, u2.w0
  -   V2F32_TO_V2F16 r0, r0^, r1^
  -   V2F32_TO_V2F16 r1, r2^, r3^
  +   FADD.f32 r0.h0, r0^, 0x0.neg
  +   FADD.f32 r1.h0, r1^, 0x0.neg
  +   FADD.f32 r2.h0, r2^, 0x0.neg
  +   FADD.f32 r3.h0, r3^, 0x0.neg
  ```
- **Sample Real Mali-G615 Valhall v11 Disassembly (`glass_background_minimal_lpf`, 2,048 B, 32 regs, 0 TLS):**
  ```asm
  LD_VAR_IMM.slot0.v2.f32.center.store @r0:r1, r61, table:0x0, index:0x1
  IADD_IMM.i32 r2, 0x0, #0x10041801
  MOV.i32.wait0 r3, 0x0
  TEX_SINGLE.slot1.reserved.32.ra.2d.computed.wait1 @r2:r3, @r0:r1, [r2^:r3^]
  CLPER.i32.subgroup4.xor r4, r2, 0x3020100.b22
  FADD.f32 r4, r4^, r2.neg
  ...
  FMA.v2f16.clamp_0_1 r0, r0^.h00, 0x34000000.h11, 0x38000000.h11
  ...
  DISCARD.f32.eq 0x0, 0x0
  ```
- **Reports saved:**
  - `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/quartzcore-mesa26-v10-report.txt`
  - `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/quartzcore-mesa26-v11-g615-report.txt`

### 4.3 Prototype 3 — Cross-Compiled Darwin 27 `arm64e` `libOSMesa.8.dylib` / `libhakiosair.dylib` (Panfrost Valhall v10 + Panthor CSF + Softpipe + AIR)
- **Toolchain:** `work/xnu-degas-01/deps/host/bin/xnu-clang{,++}` + `ld64` (LLVM 20 `ld64.lld`) + `work/xnu-sdk-01/iPhoneOS16.5.sdk` + `pacstrip` + `ldid -S`.
- **Patches Applied:** All `upstream/mtk-helio/tools/mesa/*.patch` + `upstream/darwin27/graphics/arcturus/tools/mesa/darwin-sdk.patch` + 4-file Valhall v10 switch (`['7']` -> `['10']`, `panfrost_cmdstream_screen_init_v10`).
- **Build Result:** `[1086/1086]` succeeded cleanly in 57 seconds!
- **Artifact Verification:**
  - Path: `/home/boxd/HakiOS-degas/work/degas-mali-mesa-01/out-darwin-v10/libOSMesa.8.dylib` (and symlink `libhakiosair.dylib`)
  - Size: **`11658176` bytes** (11.0 MiB)
  - SHA-256: `e25198a3384cb2963e1ca705133f818bea28df15b11347be9b89c406056ce804`
  - Format: `Mach-O 64-bit arm64e (caps: PAC00) dynamically linked shared library` (`MH_MAGIC_64 ARM64 E PAC00 DYLIB`, `pacstrip` verified 0 unsupported ARMv8.2/PAC instructions, ad-hoc signed via `ldid -S`)
  - Linked dylibs: `libz.1.dylib`, `libSystem.B.dylib`, `IOKit.framework`, `libc++.1.dylib`
  - Exported API: **42 `_rwa_*` Metal runtime symbols** + **1,296 `_gl*` symbols**
  - Verified compiled Panfrost/Panthor/Valhall/AIR symbols inside build: `_air_to_nir`, `_bifrost_compile_shader_nir`, `_disassemble_valhall`, `_csf_init_batch_v10`, `_panfrost_cmdstream_screen_init_v10`, `_panthor_kmod_ops`.

---

## 5. Step-by-Step Roadmap to Live Mali-G615 Metal & Liquid Glass on `degas`

1. **Stage 1 — Software Metal Proof on Darwin 27 (`RWA_SOFTWARE=1` softpipe, zero GPU hardware needed):**
   - Port `air_metal.c` + `darwin27` AIR frontend to a standalone `libhakiosair.dylib` target in **Mesa 26.2.5** (dropping OSMesa/GLSL/GLAPI completely, keeping only `softpipe` + `panfrost` v11 + `air`).
   - Add the 3 verified Valhall NIR passes (`demote->terminate`, 16-bit `image_store` widening, dynamic `workgroup_size` subgroup lowering).
   - Port `mtk-helio`'s `hakiosmetal.m` + `userland/src/metal/*.cpp` to iOS 27 Metal SPIs (borrowing Darwin 27 SPI overrides & fat-metallib unwrapping from `ArcturusEngineCA.m`) and validate `metal_drv_test` + `backboardd` under QEMU with `RWA_SOFTWARE=1`.
2. **Stage 2 — Mesa 26.2.5 Mali-G615 (`v11`) Driver & Darwin `panthor` Shim:**
   - Add `VALHALL_MODEL(PAN_PROD_ID(11, 8, 3), 0, "G615", ...)` (and verify exact live `GPU_ID` / `shader_present` / `tiler_features` from MT6897 hardware once XNU reaches `0x13000000`).
   - Enable `PAN_ARCH=11` in `src/gallium/drivers/panfrost/pan_screen.c` & `meson.build` (reusing `v10.xml` descriptors + `cs_builder.h` `PAN_ARCH >= 11` + `bifrost_nir_options_v11`).
   - Implement Panthor mode in `hakios_drm.c` (`"panthor"`, selectors `0x40..0x4c`, timeline syncobjs, `hakios_drm_map_flush_id()`) and apply the 3 audited `#ifdef __APPLE__` fixes to `panthor_kmod.c`.
   - Port `panfrost-hakios-perf.patch` (`hakios_widen_ubo16`, `hakios_scratch_to_regs`, `pushable_ubos = ~0u`, disable Transaction Elimination on IOSurfaces) onto Mesa 26.2.5.
3. **Stage 3 — XNU Kernel `HakiosPanthor` Driver for MT6897 Mali-G615 (`0x13000000`):**
   - Bring up MT6897 GPU power domain / GPUEB / `gpufreq` + Mali MMIO (`0x13000000`), load Arm `arm/mali/arch11.8/mali_csffw.bin` onto the CSF MCU, implement LPAE 48-bit GPU page tables (`VM_CREATE`/`VM_BIND`), CSF group scheduling (`GROUP_CREATE`/`GROUP_SUBMIT`), tiler heap management (`TILER_HEAP_CREATE`), and IOSurface import (`0x7e`).
   - Validate first triangle + compute readback via `air_run`, then `metal_drv_test`, then full iOS 27 `backboardd` Liquid Glass on real `degas` silicon.
