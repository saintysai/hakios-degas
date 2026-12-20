#!/usr/bin/env python3
"""Zero-preloader Android Boot Image v4 packer & offline validator for Xiaomi 14T (degas).

Pure Python 3 standard library implementation (zero external binary dependencies).
Packs an uncompressed ARM64 Linux Image into an Android Boot Image v4 container:
  - Header v4 (1584 bytes in 4096-byte page 0), signature_size = 0, ramdisk_size = 0
  - Standard gzip (1f 8b, level 9, mtime=0) matching degas LK 0xe94c dispatch
  - Enforces 64 MiB boot_a/b partition limit (67,108,864 B) and 124.5 MiB mb_kernel
    decompression ceiling ([0x40000000, 0x47c80000) = 130,547,712 B).
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import struct
import sys
import zlib
from pathlib import Path

ANDROID_BOOT_MAGIC = b"ANDROID!"
HEADER_VERSION_V4 = 4
HEADER_SIZE_V4 = 1584
PAGE_SIZE = 4096
CMDLINE_OFFSET = 44
CMDLINE_SIZE = 1536
SIGNATURE_SIZE_OFFSET = 1580

BOOT_PARTITION_LIMIT = 67_108_864       # 64 MiB (Xiaomi 14T degas boot_a / boot_b)
MB_KERNEL_BASE = 0x40000000
MB_KERNEL_END = 0x47C80000
MB_KERNEL_LIMIT = MB_KERNEL_END - MB_KERNEL_BASE  # 130,547,712 B (124.5 MiB)

ARM64_IMAGE_MAGIC = 0x644D5241          # b"ARM\x64" at offset +0x38
GZIP_MAGIC = b"\x1f\x8b"


def align_up(value: int, alignment: int = PAGE_SIZE) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def validate_arm64_image(raw: bytes, label: str = "payload") -> dict[str, object]:
    if len(raw) < 64:
        raise ValueError(f"{label}: too small ({len(raw)} B) for 64-byte ARM64 Image header")
    if len(raw) > MB_KERNEL_LIMIT:
        raise ValueError(
            f"{label}: raw size {len(raw)} B exceeds mb_kernel limit {MB_KERNEL_LIMIT} B (124.5 MiB)"
        )
    code0, code1, text_offset, image_size, flags = struct.unpack_from("<IIQQQ", raw, 0)
    magic, res5 = struct.unpack_from("<II", raw, 0x38)
    if magic != ARM64_IMAGE_MAGIC:
        raise ValueError(
            f"{label}: invalid ARM64 Image magic at +0x38: 0x{magic:08x} (expected 0x644d5241)"
        )
    if code0 == 0:
        raise ValueError(f"{label}: code0 at +0x00 is zero (not an executable branch/stub)")
    if text_offset != 0:
        raise ValueError(
            f"{label}: ARM64 Image text_offset is 0x{text_offset:x}, expected 0"
        )
    if flags & 1:
        raise ValueError(f"{label}: big-endian ARM64 Image flag set (flags=0x{flags:x})")
    if image_size == 0:
        raise ValueError(f"{label}: ARM64 Image image_size at +0x10 is 0")
    if image_size < len(raw):
        raise ValueError(
            f"{label}: ARM64 Image image_size ({image_size} B) < serialized length ({len(raw)} B)"
        )
    if image_size > MB_KERNEL_LIMIT:
        raise ValueError(
            f"{label}: ARM64 Image image_size ({image_size} B) exceeds mb_kernel limit "
            f"{MB_KERNEL_LIMIT} B (124.5 MiB)"
        )
    return {
        "raw_bytes": len(raw),
        "code0": f"0x{code0:08x}",
        "code1": f"0x{code1:08x}",
        "text_offset": text_offset,
        "image_size": image_size,
        "flags": f"0x{flags:x}",
        "magic": "ARMd",
        "res5": f"0x{res5:08x}",
        "sha256": sha256_bytes(raw),
        "crc32": f"0x{zlib.crc32(raw) & 0xFFFFFFFF:08x}",
    }


def parse_v4_header(page: bytes, label: str = "header") -> dict[str, object]:
    if len(page) != PAGE_SIZE:
        raise ValueError(f"{label}: expected {PAGE_SIZE}-byte page, got {len(page)}")
    if page[:8] != ANDROID_BOOT_MAGIC:
        raise ValueError(f"{label}: missing ANDROID! magic (got {page[:8]!r})")
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from("<4I", page, 8)
    reserved = list(struct.unpack_from("<4I", page, 24))
    header_version = struct.unpack_from("<I", page, 40)[0]
    cmdline_raw = page[CMDLINE_OFFSET:CMDLINE_OFFSET + CMDLINE_SIZE]
    signature_size = struct.unpack_from("<I", page, SIGNATURE_SIZE_OFFSET)[0]
    page_tail = page[HEADER_SIZE_V4:]

    if header_version != HEADER_VERSION_V4:
        raise ValueError(f"{label}: header_version={header_version}, expected 4")
    if header_size != HEADER_SIZE_V4:
        raise ValueError(f"{label}: header_size={header_size}, expected {HEADER_SIZE_V4}")
    if ramdisk_size != 0:
        raise ValueError(f"{label}: ramdisk_size={ramdisk_size}, expected 0")
    if signature_size != 0:
        raise ValueError(f"{label}: signature_size={signature_size}, expected 0")
    if any(page_tail):
        raise ValueError(f"{label}: non-zero padding bytes after header_size ({HEADER_SIZE_V4}..{PAGE_SIZE})")

    if b"\x00" in cmdline_raw:
        cmdline_bytes, tail = cmdline_raw.split(b"\x00", 1)
        if any(tail):
            raise ValueError(f"{label}: non-zero bytes after NUL terminator in cmdline")
    else:
        cmdline_bytes = cmdline_raw
    try:
        cmdline = cmdline_bytes.decode("ascii")
    except UnicodeDecodeError as exc:
        raise ValueError(f"{label}: cmdline is not valid ASCII") from exc

    return {
        "magic": "ANDROID!",
        "kernel_size": kernel_size,
        "ramdisk_size": ramdisk_size,
        "os_version": f"0x{os_version:08x}",
        "os_version_raw": os_version,
        "header_size": header_size,
        "reserved": reserved,
        "header_version": header_version,
        "cmdline": cmdline,
        "signature_size": signature_size,
        "page_size": PAGE_SIZE,
    }


def build_v4_header_template(os_version: int = 0, cmdline: str = "") -> bytearray:
    cmdline_bytes = cmdline.encode("ascii")
    if len(cmdline_bytes) >= CMDLINE_SIZE:
        raise ValueError(f"cmdline length {len(cmdline_bytes)} >= {CMDLINE_SIZE}")
    page = bytearray(PAGE_SIZE)
    page[0:8] = ANDROID_BOOT_MAGIC
    struct.pack_into("<4I", page, 8, 0, 0, os_version, HEADER_SIZE_V4)
    struct.pack_into("<4I", page, 24, 0, 0, 0, 0)
    struct.pack_into("<I", page, 40, HEADER_VERSION_V4)
    page[CMDLINE_OFFSET:CMDLINE_OFFSET + len(cmdline_bytes)] = cmdline_bytes
    struct.pack_into("<I", page, SIGNATURE_SIZE_OFFSET, 0)
    return page


def load_stock_header_page(stock_path: Path) -> bytearray:
    st = stock_path.stat()
    if st.st_size < PAGE_SIZE or st.st_size > BOOT_PARTITION_LIMIT:
        raise ValueError(
            f"stock boot image size {st.st_size} B out of range [{PAGE_SIZE}, {BOOT_PARTITION_LIMIT}]"
        )
    with stock_path.open("rb") as fh:
        page = fh.read(PAGE_SIZE)
    hdr = parse_v4_header(page, label=str(stock_path))
    ksize = int(hdr["kernel_size"])
    if ksize == 0 or PAGE_SIZE + ksize > st.st_size:
        raise ValueError(f"stock boot image has invalid kernel_size={ksize} for file size {st.st_size}")
    return bytearray(page)


def compress_gzip_deterministic(raw: bytes, level: int = 9) -> bytes:
    sink = io.BytesIO()
    with gzip.GzipFile(fileobj=sink, filename="", mode="wb", mtime=0, compresslevel=level) as gz:
        gz.write(raw)
    compressed = sink.getvalue()
    if not compressed.startswith(GZIP_MAGIC):
        raise AssertionError("gzip output missing 1f 8b magic")
    return compressed


def pack_boot_v4(
    payload_path: Path,
    out_path: Path,
    stock_boot_path: Path | None = None,
    os_version: int = 0,
    cmdline: str = "",
    pad_to_partition: bool = False,
) -> dict[str, object]:
    raw = payload_path.read_bytes()
    arm64_info = validate_arm64_image(raw, label=str(payload_path))

    if stock_boot_path is not None:
        header_page = load_stock_header_page(stock_boot_path)
        header_source = f"stock:{stock_boot_path}"
    else:
        header_page = build_v4_header_template(os_version=os_version, cmdline=cmdline)
        header_source = "template:os306-v4-m1"

    compressed = compress_gzip_deterministic(raw, level=9)
    kernel_size = len(compressed)
    padded_kernel_size = align_up(kernel_size, PAGE_SIZE)
    unpadded_total = PAGE_SIZE + padded_kernel_size
    total_size = BOOT_PARTITION_LIMIT if pad_to_partition else unpadded_total

    if unpadded_total > BOOT_PARTITION_LIMIT:
        raise ValueError(
            f"packed image {unpadded_total} B exceeds 64 MiB boot_a/b limit ({BOOT_PARTITION_LIMIT} B)"
        )

    # Update ONLY kernel_size at byte offset 8; verify signature_size == 0
    struct.pack_into("<I", header_page, 8, kernel_size)
    parsed_hdr = parse_v4_header(bytes(header_page), label="output header")
    if parsed_hdr["signature_size"] != 0:
        raise AssertionError("signature_size must be 0")

    image = bytearray(total_size)
    image[0:PAGE_SIZE] = header_page
    image[PAGE_SIZE:PAGE_SIZE + kernel_size] = compressed

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)

    return {
        "mode": "pack",
        "header_source": header_source,
        "output": str(out_path),
        "output_bytes": len(image),
        "output_sha256": sha256_bytes(bytes(image)),
        "partition_limit_bytes": BOOT_PARTITION_LIMIT,
        "partition_headroom_bytes": BOOT_PARTITION_LIMIT - len(image),
        "header": parsed_hdr,
        "compressed_kernel": {
            "format": "gzip-level-9",
            "magic_hex": compressed[:4].hex(),
            "bytes": kernel_size,
            "padded_bytes": padded_kernel_size,
            "sha256": sha256_bytes(compressed),
        },
        "arm64_image": arm64_info,
    }


def verify_boot_v4(
    image_path: Path,
    expected_payload_path: Path | None = None,
    stock_boot_path: Path | None = None,
) -> dict[str, object]:
    data = image_path.read_bytes()
    total = len(data)
    if total < 2 * PAGE_SIZE:
        raise ValueError(f"{image_path}: image too small ({total} B)")
    if total > BOOT_PARTITION_LIMIT:
        raise ValueError(
            f"{image_path}: size {total} B exceeds 64 MiB boot_a/b limit ({BOOT_PARTITION_LIMIT} B)"
        )
    if total % PAGE_SIZE != 0:
        raise ValueError(f"{image_path}: size {total} B is not 4096-byte page aligned")

    header_page = data[:PAGE_SIZE]
    hdr = parse_v4_header(header_page, label=str(image_path))
    kernel_size = int(hdr["kernel_size"])
    if kernel_size == 0:
        raise ValueError(f"{image_path}: kernel_size is 0")

    padded_kernel = align_up(kernel_size, PAGE_SIZE)
    min_total = PAGE_SIZE + padded_kernel
    if min_total > total:
        raise ValueError(
            f"{image_path}: truncated kernel (need {min_total} B, file has {total} B)"
        )

    # Ensure kernel page-tail padding is zero
    pad_slice = data[PAGE_SIZE + kernel_size:min_total]
    if any(pad_slice):
        raise ValueError(f"{image_path}: non-zero padding bytes in final kernel page")

    # If padded beyond min_total (e.g. --pad-to-partition), verify tail is zero (no stray AVB/GKI sig)
    if total > min_total and any(data[min_total:]):
        raise ValueError(f"{image_path}: unexpected non-zero trailing bytes after kernel section")

    if stock_boot_path is not None:
        stock_page = load_stock_header_page(stock_boot_path)
        expected_page = bytearray(stock_page)
        struct.pack_into("<I", expected_page, 8, kernel_size)
        if bytes(expected_page) != header_page:
            raise ValueError(
                f"{image_path}: header page differs from stock {stock_boot_path} outside kernel_size"
            )

    kernel_blob = data[PAGE_SIZE:PAGE_SIZE + kernel_size]
    if len(kernel_blob) < 18 or not kernel_blob.startswith(GZIP_MAGIC):
        raise ValueError(
            f"{image_path}: kernel does not start with gzip magic 1f 8b (got {kernel_blob[:4].hex()})"
        )

    decompressed = gzip.decompress(kernel_blob)
    trailer_crc, trailer_isize = struct.unpack_from("<II", kernel_blob, len(kernel_blob) - 8)
    actual_crc = zlib.crc32(decompressed) & 0xFFFFFFFF
    actual_isize = len(decompressed) & 0xFFFFFFFF
    if trailer_crc != actual_crc:
        raise ValueError(
            f"{image_path}: gzip CRC32 mismatch (trailer 0x{trailer_crc:08x} != 0x{actual_crc:08x})"
        )
    if trailer_isize != actual_isize:
        raise ValueError(
            f"{image_path}: gzip ISIZE mismatch (trailer 0x{trailer_isize:08x} != 0x{actual_isize:08x})"
        )

    arm64_info = validate_arm64_image(decompressed, label=f"{image_path}[gunzip]")

    payload_match = None
    if expected_payload_path is not None:
        expected_raw = expected_payload_path.read_bytes()
        if decompressed != expected_raw:
            raise ValueError(
                f"{image_path}: gunzipped payload does not match {expected_payload_path} "
                f"(got {len(decompressed)} B / {sha256_bytes(decompressed)}, "
                f"expected {len(expected_raw)} B / {sha256_bytes(expected_raw)})"
            )
        payload_match = True

    return {
        "mode": "verify",
        "verified": True,
        "image": str(image_path),
        "image_bytes": total,
        "image_sha256": sha256_bytes(data),
        "partition_limit_bytes": BOOT_PARTITION_LIMIT,
        "partition_headroom_bytes": BOOT_PARTITION_LIMIT - total,
        "header": hdr,
        "gzip": {
            "magic_hex": kernel_blob[:4].hex(),
            "compressed_bytes": kernel_size,
            "crc32": f"0x{actual_crc:08x}",
            "isize": actual_isize,
            "roundtrip_ok": True,
        },
        "arm64_image": arm64_info,
        "payload_exact_match": payload_match,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stock-boot", type=Path, default=None,
                    help="Stock OS306 boot.img (v4 header page preserved except kernel_size)")
    ap.add_argument("--payload", type=Path, default=None,
                    help="Raw uncompressed ARM64 Linux Image input (or reference for --verify)")
    ap.add_argument("--out", type=Path, required=True,
                    help="Output boot_degas_hakios.img path (or target image in standalone --verify)")
    ap.add_argument("--verify", action="store_true",
                    help="Verify output image (or standalone verify when --payload is omitted or --verify-only)")
    ap.add_argument("--verify-only", action="store_true",
                    help="Only verify existing --out image without repacking (still checks --payload if given)")
    ap.add_argument("--os-version", type=lambda s: int(s, 0), default=0,
                    help="os_version u32 when generating v4 template without --stock-boot (default: 0)")
    ap.add_argument("--cmdline", type=str, default="",
                    help="ASCII cmdline when generating v4 template without --stock-boot (default: empty)")
    ap.add_argument("--pad-to-partition", action="store_true",
                    help="Zero-pad output image to full 64 MiB (67,108,864 B)")
    ap.add_argument("--manifest", type=Path, default=None,
                    help="Optional JSON report path")
    args = ap.parse_args(argv)

    try:
        report: dict[str, object] = {}
        if args.verify_only or (args.verify and args.payload is None):
            report["verify"] = verify_boot_v4(
                args.out,
                expected_payload_path=args.payload,
                stock_boot_path=args.stock_boot,
            )
        else:
            if args.payload is None:
                ap.error("--payload is required when packing")
            report["pack"] = pack_boot_v4(
                payload_path=args.payload,
                out_path=args.out,
                stock_boot_path=args.stock_boot,
                os_version=args.os_version,
                cmdline=args.cmdline,
                pad_to_partition=args.pad_to_partition,
            )
            if args.verify:
                report["verify"] = verify_boot_v4(
                    args.out,
                    expected_payload_path=args.payload,
                    stock_boot_path=args.stock_boot,
                )
    except (OSError, ValueError, AssertionError, gzip.BadGzipFile) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    text = json.dumps(report, indent=2) + "\n"
    if args.manifest is not None:
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(text, encoding="utf-8")
    print(text, end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
