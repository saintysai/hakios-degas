#!/usr/bin/env python3
"""Assemble flat ARM64 Image (degas_hakios_flat.bin) for Xiaomi 14T (degas) — Run 10C (MT6897 Wi-Fi Phase 1 + Run 9I Mali/FPS) (Mali-G615 Metal + Mesa 26.2.5 + Panthor)."""
from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

IMAGE_BASE = 0x40000000
FD_BASE = 0x40200000
FD_SIZE = 0x00200000
GCE_BASE = 0x44440000
GCE_END = 0x44470000
UFS_DMA_BASE = 0x44470000
UFS_DMA_END = 0x44480000
HAKIOS_BASE = 0x44600000
HAKIOS_END = 0x46A00000
HAKIOS_EFI_OFFSET = 0x00001000
MB_KERNEL_END = 0x47C80000
RAMOOPS_BASE = 0x48090000
RAMOOPS_END = 0x48170000
FB_BASE = 0xFCC2F000
FB_END = 0xFD919000

ENTRY_OFFSET = 0x10000
EXPECTED_EFI_SIZE = 10152960
EXPECTED_EFI_SHA256 = "30afee6e345ee7592793dcfe0f95fc6619e07c742912f3566a1ba7d03072e90f"

WORK = Path("/home/boxd/HakiOS-degas/work/degas-hakios-bootimg-10c")
STUB_SRC = WORK / "degas_boot_stub.S"
FD_PATH = WORK / "SILICIUM_UEFI_HAKIOS.fd"
DXE_PATH = WORK / "DegasCheckpointDxe.efi"
EFI_PATH = WORK / "degas_xnu_loader_embedded.efi"
FLAT_OUT = WORK / "degas_hakios_flat.bin"
MANIFEST_OUT = WORK / "degas_hakios_flat.manifest.json"


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def align_up(v: int, a: int = 4096) -> int:
    return (v + a - 1) & ~(a - 1)


def main() -> None:
    dxe = DXE_PATH.read_bytes()
    assert b"DEGAS WINDOWS WATCHDOG DISABLED AT EBS" in dxe, "Missing watchdog-disabled-at-EBS string!"
    assert b"DEGAS DIAGNOSTIC EBS RESET ARMED" not in dxe, "Unexpected 30s diagnostic EBS watchdog string!"
    assert b"DEGAS DIAGNOSTIC EBS RESET ARMED seconds=30" not in dxe, "Unexpected seconds=30 EBS watchdog string!"
    assert b"DEGAS HAKIOS UFS BLOCKIO install=%r" in dxe, "Missing UFS BlockIO string!"
    assert b"DEGAS HAKIOS UFS READY" in dxe, "Missing HakiOsUfsPrepare READY string!"
    assert b"DEGAS UFS OS HANDOFF live link idle queues no firmware DMA" in dxe, "Missing DegasOsHandoff UFS live-link handoff string!"

    fd = FD_PATH.read_bytes()
    assert len(fd) == FD_SIZE, f"FD size {len(fd)} != {FD_SIZE}"
    fd_w0 = struct.unpack_from("<I", fd, 0)[0]
    assert (fd_w0 >> 26) == 0b000101, f"FD word0 not branch: 0x{fd_w0:08x}"
    assert fd[0x28:0x2C] == b"_FVH", "FD missing _FVH"

    efi = EFI_PATH.read_bytes()
    assert len(efi) == EXPECTED_EFI_SIZE, f"EFI size {len(efi)} != {EXPECTED_EFI_SIZE}"
    efi_sha = sha256_bytes(efi)
    assert efi_sha == EXPECTED_EFI_SHA256, f"EFI sha256 mismatch: {efi_sha}"
    assert efi[:2] == b"MZ", "EFI missing MZ"
    pe_off = struct.unpack_from("<I", efi, 0x3C)[0]
    assert efi[pe_off:pe_off + 4] == b"PE\0\0", "EFI missing PE signature"
    assert struct.unpack_from("<H", efi, pe_off + 4)[0] == 0xAA64, "EFI not AARCH64"
    assert struct.unpack_from("<H", efi, pe_off + 0x5C)[0] == 10, "EFI subsystem != 10"
    efi_crc32 = zlib.crc32(efi) & 0xFFFFFFFF

    hakios_off = HAKIOS_BASE - IMAGE_BASE
    efi_off = hakios_off + HAKIOS_EFI_OFFSET
    efi_end_pa = HAKIOS_BASE + HAKIOS_EFI_OFFSET + len(efi)
    image_size = align_up(efi_off + len(efi), 4096)
    image_end_pa = IMAGE_BASE + image_size

    assert efi_end_pa <= HAKIOS_END, f"EFI end {efi_end_pa:#x} exceeds mapped window {HAKIOS_END:#x}"
    assert image_end_pa <= HAKIOS_END, f"Image end {image_end_pa:#x} exceeds mapped window {HAKIOS_END:#x}"
    assert image_end_pa <= MB_KERNEL_END, f"Image end {image_end_pa:#x} exceeds mb_kernel {MB_KERNEL_END:#x}"
    assert image_end_pa < RAMOOPS_BASE, f"Image end {image_end_pa:#x} overlaps ramoops {RAMOOPS_BASE:#x}"
    assert image_end_pa < FB_BASE, f"Image end {image_end_pa:#x} overlaps FB {FB_BASE:#x}"

    with tempfile.TemporaryDirectory(prefix="degas-hakios-stub-") as td:
        tdir = Path(td)
        elf = tdir / "stub.elf"
        raw = tdir / "stub.bin"
        subprocess.run(
            [
                "/usr/lib/llvm-18/bin/clang",
                "--target=aarch64-none-elf",
                "-march=armv8-a",
                "-c",
                str(STUB_SRC),
                "-o",
                str(elf),
                f"-DIMAGE_SIZE={image_size}",
                f"-DENTRY_OFFSET={ENTRY_OFFSET}",
            ],
            check=True,
        )
        subprocess.run(
            ["/usr/lib/llvm-18/bin/llvm-objcopy", "-O", "binary", str(elf), str(raw)],
            check=True,
        )
        stub = raw.read_bytes()

    assert len(stub) == ENTRY_OFFSET + 8, f"Unexpected stub len {len(stub)}"
    w0 = struct.unpack_from("<I", stub, 0)[0]
    assert w0 == 0x14004000, f"Stub word0 {w0:#x} != 0x14004000"
    ins0, ins1 = struct.unpack_from("<II", stub, ENTRY_OFFSET)
    assert ins0 == 0xD2A80410, f"Stub entry ins0 {ins0:#x} != movz x16, #0x4020, lsl #16"
    assert ins1 == 0xD61F0200, f"Stub entry ins1 {ins1:#x} != br x16"
    assert struct.unpack_from("<Q", stub, 0x10)[0] == image_size
    assert stub[0x38:0x3C] == b"ARMd"

    image = bytearray(image_size)
    image[0:len(stub)] = stub
    fd_off = FD_BASE - IMAGE_BASE
    image[fd_off:fd_off + len(fd)] = fd
    hkb4_hdr = struct.pack("<4sIII", b"HKB4", len(efi), efi_crc32, HAKIOS_EFI_OFFSET)
    assert len(hkb4_hdr) == 16
    image[hakios_off:hakios_off + 16] = hkb4_hdr
    image[efi_off:efi_off + len(efi)] = efi

    gce_slice = image[GCE_BASE - IMAGE_BASE:GCE_END - IMAGE_BASE]
    ufs_slice = image[UFS_DMA_BASE - IMAGE_BASE:UFS_DMA_END - IMAGE_BASE]
    assert not any(gce_slice), "Non-zero bytes in GCE arena before UEFI starts!"
    assert not any(ufs_slice), "Non-zero bytes in UFS DMA before UEFI starts!"
    assert image[hakios_off:hakios_off + 4] == b"HKB4"
    assert image[efi_off:efi_off + len(efi)] == efi

    FLAT_OUT.write_bytes(bytes(image))
    flat_sha = sha256_bytes(bytes(image))

    manifest = {
        "flat_image": str(FLAT_OUT),
        "flat_bytes": len(image),
        "flat_mib": round(len(image) / (1024 * 1024), 4),
        "flat_sha256": flat_sha,
        "load_base_pa": f"0x{IMAGE_BASE:08x}",
        "end_pa": f"0x{image_end_pa:08x}",
        "mb_kernel_ceiling_pa": f"0x{MB_KERNEL_END:08x}",
        "mb_kernel_headroom_bytes": MB_KERNEL_END - image_end_pa,
        "mapped_window_end_pa": f"0x{HAKIOS_END:08x}",
        "mapped_window_headroom_bytes": HAKIOS_END - image_end_pa,
        "regions": {
            "stub": {"pa": f"0x{IMAGE_BASE:08x}", "bytes": len(stub), "word0": f"0x{w0:08x}", "entry_insns": [f"0x{ins0:08x}", f"0x{ins1:08x}"]},
            "uefi_fd": {"pa": f"0x{FD_BASE:08x}", "bytes": len(fd), "sha256": sha256_bytes(fd), "word0": f"0x{fd_w0:08x}"},
            "gce_arena_pre_uefi": {"pa": f"0x{GCE_BASE:08x}..0x{GCE_END:08x}", "all_zero_in_flat": True, "overlap": False},
            "ufs_dma_pre_uefi": {"pa": f"0x{UFS_DMA_BASE:08x}..0x{UFS_DMA_END:08x}", "all_zero_in_flat": True, "overlap": False},
            "hkb4_header": {"pa": f"0x{HAKIOS_BASE:08x}", "magic": "HKB4", "efi_size": len(efi), "crc32": f"0x{efi_crc32:08x}", "efi_offset": f"0x{HAKIOS_EFI_OFFSET:x}"},
            "xnu_loader_efi": {"pa": f"0x{HAKIOS_BASE + HAKIOS_EFI_OFFSET:08x}..0x{efi_end_pa:08x}", "bytes": len(efi), "sha256": efi_sha, "crc32": f"0x{efi_crc32:08x}"},
        },
        "checks": {
            "ebs_watchdog_disabled_at_ebs": True,
            "ebs_watchdog_30s_diagnostic_absent": True,
            "ufs_prepare_and_live_handoff_present": True,
            "zero_gce_overlap": True,
            "zero_ufs_dma_overlap": True,
            "zero_ramoops_overlap": True,
            "zero_fb_overlap": True,
        },
    }
    MANIFEST_OUT.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    main()
