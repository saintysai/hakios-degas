#!/usr/bin/env python3
"""Measure exact gzip-9 and legacy-LZ4 sizes for HakiOS-degas boot_b budget."""
import ctypes
import gzip
import hashlib
import json
import os
import struct
from pathlib import Path

ROOT = Path("/home/boxd/HakiOS-degas")
BOOT_PARTITION_LIMIT = 67_108_864       # 64 MiB
BOOT_V4_HEADER_PAGE = 4096
BOOT_PAYLOAD_MAX = BOOT_PARTITION_LIMIT - BOOT_V4_HEADER_PAGE
MB_KERNEL_LIMIT = 0x7c80000             # 130,547,712 B = 124.5 MiB ([0x40000000, 0x47c80000))
LZ4_LEGACY_MAGIC = 0x184C2102
LZ4_LEGACY_BLOCK = 8 * 1024 * 1024      # 8 MiB blocks (matches OS306 m1-os306.json)

liblz4 = ctypes.CDLL("/usr/lib/x86_64-linux-gnu/liblz4.so.1")
liblz4.LZ4_compressBound.argtypes = [ctypes.c_int]
liblz4.LZ4_compressBound.restype = ctypes.c_int
liblz4.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
liblz4.LZ4_compress_default.restype = ctypes.c_int
liblz4.LZ4_compress_HC.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int]
liblz4.LZ4_compress_HC.restype = ctypes.c_int
liblz4.LZ4_decompress_safe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
liblz4.LZ4_decompress_safe.restype = ctypes.c_int


def lz4_legacy_compress(data: bytes, hc_level: int = 0) -> bytes:
    out = bytearray(struct.pack("<I", LZ4_LEGACY_MAGIC))
    pos = 0
    n = len(data)
    while pos < n:
        chunk = data[pos:pos + LZ4_LEGACY_BLOCK]
        pos += len(chunk)
        bound = liblz4.LZ4_compressBound(len(chunk))
        dst = ctypes.create_string_buffer(bound)
        if hc_level > 0:
            clen = liblz4.LZ4_compress_HC(chunk, dst, len(chunk), bound, hc_level)
        else:
            clen = liblz4.LZ4_compress_default(chunk, dst, len(chunk), bound)
        if clen <= 0:
            raise RuntimeError(f"LZ4 compress failed: {clen}")
        out.extend(struct.pack("<I", clen))
        out.extend(dst.raw[:clen])
    return bytes(out)


def lz4_legacy_decompress(blob: bytes, expected_size: int) -> bytes:
    magic = struct.unpack_from("<I", blob, 0)[0]
    assert magic == LZ4_LEGACY_MAGIC, f"bad magic {magic:#x}"
    pos = 4
    out = bytearray()
    while pos < len(blob):
        clen = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        if clen == 0 or pos + clen > len(blob):
            raise RuntimeError("truncated lz4 legacy block")
        comp = blob[pos:pos + clen]
        pos += clen
        dst = ctypes.create_string_buffer(LZ4_LEGACY_BLOCK)
        dlen = liblz4.LZ4_decompress_safe(comp, dst, clen, LZ4_LEGACY_BLOCK)
        if dlen < 0:
            raise RuntimeError(f"LZ4 decompress failed: {dlen}")
        out.extend(dst.raw[:dlen])
    assert len(out) == expected_size, f"size mismatch {len(out)} != {expected_size}"
    return bytes(out)


def measure_bytes(name: str, data: bytes) -> dict:
    sha = hashlib.sha256(data).hexdigest()
    gz9 = gzip.compress(data, compresslevel=9, mtime=0)
    assert gzip.decompress(gz9) == data
    lz4_def = lz4_legacy_compress(data, hc_level=0)
    assert lz4_legacy_decompress(lz4_def, len(data)) == data
    lz4_hc9 = lz4_legacy_compress(data, hc_level=9)
    assert lz4_legacy_decompress(lz4_hc9, len(data)) == data
    return {
        "name": name,
        "raw_bytes": len(data),
        "raw_mib": round(len(data) / (1024 * 1024), 4),
        "sha256": sha,
        "gzip9_bytes": len(gz9),
        "gzip9_mib": round(len(gz9) / (1024 * 1024), 4),
        "gzip9_ratio_pct": round(100.0 * len(gz9) / len(data), 2) if data else 0.0,
        "lz4_legacy_default_bytes": len(lz4_def),
        "lz4_legacy_default_mib": round(len(lz4_def) / (1024 * 1024), 4),
        "lz4_legacy_hc9_bytes": len(lz4_hc9),
        "lz4_legacy_hc9_mib": round(len(lz4_hc9) / (1024 * 1024), 4),
        "fits_boot_b_gzip9": (BOOT_V4_HEADER_PAGE + len(gz9)) <= BOOT_PARTITION_LIMIT,
        "fits_boot_b_lz4_def": (BOOT_V4_HEADER_PAGE + len(lz4_def)) <= BOOT_PARTITION_LIMIT,
        "fits_mb_kernel_raw": len(data) <= MB_KERNEL_LIMIT,
    }


def main():
    files = {
        "mach.development.bcm2837": ROOT / "work/xnu-degas-01/xnu-12377-degas/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837",
        "root.img": ROOT / "work/xnu-d27-01/root.img",
        "payload.bin (m12-run-02)": ROOT / "work/m12-run-02/payload.bin",
        "m12_loader.efi": ROOT / "work/m12-run-02/m12_loader.efi",
    }
    # Also check if SILICIUM_UEFI.fd or degas_xnu_loader.efi already exist anywhere
    extra_candidates = {
        "SILICIUM_UEFI.fd": list(ROOT.glob("work/**/SILICIUM_UEFI.fd")),
        "degas_xnu_loader.efi": list(ROOT.glob("work/**/*degas_xnu_loader*.efi")),
    }
    print("Extra candidate scan:", {k: [str(p) for p in v] for k, v in extra_candidates.items()})

    results = []
    blobs = {}
    for label, path in files.items():
        data = path.read_bytes()
        blobs[label] = data
        results.append(measure_bytes(label, data))

    # Inspect payload.bin header
    pb = blobs["payload.bin (m12-run-02)"]
    print("payload.bin first 64 bytes hex:", pb[:64].hex())
    print("payload.bin ASCII[:16]:", repr(pb[:16]))

    # Realistic 2 MiB SILICIUM_UEFI.fd estimate:
    # 1) Upper bound: 2 MiB incompressible (2,097,152 B -> ~2,097,900 B gzipped)
    # 2) Realistic UEFI FD: measure AAVMF_CODE.no-secboot.fd first 2 MiB as a real compressed-FV reference,
    #    and also check if SILICIUM_UEFI.fd was found.
    fd_size = 2 * 1024 * 1024  # 2,097,152 B (exact degasPkg FD_SIZE = 0x200000)
    aavmf_path = ROOT / "work/m1-tools-01/efi2/root/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd"
    aavmf_2m = aavmf_path.read_bytes()[:fd_size] if aavmf_path.is_file() else b"\x00" * fd_size
    results.append(measure_bytes("ref_uefi_fd_2MiB (AAVMF first 2MiB)", aavmf_2m))

    # Combined single-image scenarios (uncompressed ARM64 Image laid out for LK @ 0x40000000):
    # Scenario A: Compact layout (stub 0x200000 + FD 2 MiB @ 0x40200000 + loader @ 0x40400000 + payload @ 0x40480000)
    # Wait: in Mu MemoryMapLib.c:
    #   0x40000000..0x40200000: Wrapper stub (2 MiB, mostly zeros)
    #   0x40200000..0x40400000: SILICIUM_UEFI.fd (2 MiB)
    #   0x40400000..0x40440000: UEFI Stack (256 KiB)
    #   0x40480000..0x42200000: DXE Heap (29.5 MiB)
    #   0x42200000..0x44440000: Slot 1 (34.25 MiB, ends before GCE Arena 0x44440000)
    #   0x44600000..0x46a00000: Slot 2 / mainline Image (36 MiB, inside mb_kernel 0x47c80000)
    # Note: degas_xnu_loader.efi lives inside SILICIUM_UEFI.fd FV (or appended next to payload).
    # Let us measure BOTH:
    #   (1) Tight sum: payload.bin + 2 MiB ref UEFI FD + m12_loader.efi
    #   (2) Tight sum with INCOMPRESSIBLE 2 MiB UEFI FD (worst-case upper bound!)
    #   (3) Mu-aligned full Image with payload.bin @ 0x42200000 (total raw 57.65 MiB)
    #   (4) Mu-aligned full Image with payload.bin @ 0x44600000 (total raw 91.65 MiB, leaving 0x42200000 free for stock Android!)
    loader = blobs["m12_loader.efi"]

    tight_ref = aavmf_2m + loader + pb
    results.append(measure_bytes("combined_tight (2MiB ref FD + loader + payload.bin)", tight_ref))

    # Deterministic incompressible 2 MiB (using sha256 counter stream) for worst-case bound
    incomp = bytearray()
    ctr = 0
    while len(incomp) < fd_size:
        incomp.extend(hashlib.sha256(struct.pack("<Q", ctr)).digest())
        ctr += 1
    incomp_2m = bytes(incomp[:fd_size])
    tight_worst = incomp_2m + loader + pb
    results.append(measure_bytes("combined_worst_case (2MiB incompressible FD + loader + payload.bin)", tight_worst))

    # Mu-aligned layout @ 0x42200000 (wrapper + 2MiB FD @ +0x200000 + zeros + payload.bin @ +0x2200000 + loader)
    off_422 = 0x02200000
    img_422 = bytearray(off_422 + len(pb) + len(loader))
    img_422[0x200000:0x200000 + fd_size] = aavmf_2m
    img_422[off_422:off_422 + len(pb)] = pb
    img_422[off_422 + len(pb):] = loader
    results.append(measure_bytes("mu_layout_0x42200000 (stub+FD+gap+payload+loader)", bytes(img_422)))

    # Mu-aligned layout @ 0x44600000 (keeps 0x42200000..0x44440000 + GCE 0x44440000 untouched!)
    off_446 = 0x04600000
    img_446 = bytearray(off_446 + len(pb) + len(loader))
    img_446[0x200000:0x200000 + fd_size] = aavmf_2m
    img_446[off_446:off_446 + len(pb)] = pb
    img_446[off_446 + len(pb):] = loader
    results.append(measure_bytes("mu_layout_0x44600000 (stub+FD+gap+payload+loader)", bytes(img_446)))

    summary = {
        "limits": {
            "boot_partition_bytes": BOOT_PARTITION_LIMIT,
            "boot_v4_header_page_bytes": BOOT_V4_HEADER_PAGE,
            "boot_payload_max_bytes": BOOT_PAYLOAD_MAX,
            "mb_kernel_base": "0x40000000",
            "mb_kernel_end": "0x47c80000",
            "mb_kernel_bytes": MB_KERNEL_LIMIT,
            "mb_kernel_mib": MB_KERNEL_LIMIT / (1024 * 1024),
        },
        "measurements": results,
    }
    out_json = Path("/home/boxd/HakiOS-degas/work/degas-v4-pack-01/size_measurements.json")
    out_json.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
