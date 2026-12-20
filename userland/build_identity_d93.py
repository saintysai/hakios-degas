#!/usr/bin/env python3
"""
Build out/identity-d93-1206x2622-3x.bin (@3x iPhone 16 Pro D93 screen geometry)
from work/ios27-rootfs-01/ios27/identity.bin, keeping platform="t8030" (N104AP,
board_id=0x04, chip_id=0x8030) and all root/security/gestalt/haptics/camera
properties 100% intact while updating ONLY:
  - Header disp_width  = 1206 (was 828)
  - Header disp_height = 2622 (was 1792)
  - Header disp_scale  = 3    (was 2)
  - /product artwork-scale-factor   = 3    (u32, was 2)
  - /product artwork-device-subtype = 2622 (u32, was 1792)
"""
import hashlib
import os
import struct
import sys

SRC_PATH = "/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/identity.bin"
DST_PATH = "/home/boxd/HakiOS-degas/work/degas-userland-08i/out/identity-d93-1206x2622-3x.bin"

IDENTITY_BLOB_MAGIC = 0x544E4449  # b"IDNT"
IDENTITY_SECTIONS = 4
IDENTITY_MAX_PROPS = 128
IDENTITY_MOST = 0x8000
SECTION_NAMES = ("root", "product", "haptics", "camera")


def parse_idnt(blob: bytes):
    header_end = 12 + 32 + 12 + 4 * IDENTITY_SECTIONS  # 72
    assert len(blob) >= header_end and len(blob) <= IDENTITY_MOST
    magic, version, total_size = struct.unpack_from("<III", blob, 0)
    assert magic == IDENTITY_BLOB_MAGIC, f"bad magic {magic:#x}"
    assert version == 1, f"bad version {version}"
    assert total_size == len(blob), f"size mismatch {total_size} != {len(blob)}"

    raw_plat = blob[12:44]
    assert b"\x00" in raw_plat and raw_plat[0] != 0
    nul_idx = raw_plat.index(0)
    assert raw_plat[nul_idx:] == b"\x00" * (32 - nul_idx), "non-zero bytes after platform NUL"
    platform = raw_plat[:nul_idx].decode("ascii")

    width, height, scale = struct.unpack_from("<III", blob, 44)
    counts = struct.unpack_from("<4I", blob, 56)

    at = header_end
    sections = []
    for s in range(IDENTITY_SECTIONS):
        cnt = counts[s]
        assert 0 < cnt <= IDENTITY_MAX_PROPS
        props = []
        for _ in range(cnt):
            assert len(blob) - at >= 36
            raw_name = blob[at : at + 32]
            assert b"\x00" in raw_name and raw_name[0] != 0
            ni = raw_name.index(0)
            assert raw_name[ni:] == b"\x00" * (32 - ni), f"non-zero tail in prop name {raw_name!r}"
            name = raw_name[:ni].decode("ascii")
            length = struct.unpack_from("<I", blob, at + 32)[0]
            assert length <= len(blob) - at - 36
            val = blob[at + 36 : at + 36 + length]
            aligned = (length + 3) & ~3
            pad = blob[at + 36 + length : at + 36 + aligned]
            assert pad == b"\x00" * (aligned - length), f"non-zero pad after {name}"
            props.append([name, val])
            at += 36 + aligned
        sections.append((SECTION_NAMES[s], props))
    assert at == len(blob), f"trailing bytes: at={at} len={len(blob)}"
    return platform, (width, height, scale), sections


def pack_idnt(platform: str, size_tuple, sections) -> bytes:
    plat_b = platform.encode("ascii")
    assert 0 < len(plat_b) < 32
    body = bytearray(plat_b.ljust(32, b"\x00"))
    body += struct.pack("<III", *size_tuple)
    body += struct.pack("<4I", *(len(props) for _, props in sections))
    for _, props in sections:
        for name, val in props:
            nb = name.encode("ascii")
            assert 0 < len(nb) < 32
            body += nb.ljust(32, b"\x00")
            body += struct.pack("<I", len(val))
            body += val
            body += b"\x00" * ((-len(val)) % 4)
    return struct.pack("<III", IDENTITY_BLOB_MAGIC, 1, 12 + len(body)) + bytes(body)


def main():
    raw_src = open(SRC_PATH, "rb").read()
    platform, old_screen, sections = parse_idnt(raw_src)

    # Confirm lossless roundtrip of source blob first
    assert pack_idnt(platform, old_screen, sections) == raw_src, "Source roundtrip mismatch!"
    assert platform == "t8030", f"Unexpected platform: {platform}"
    assert old_screen == (828, 1792, 2), f"Unexpected old screen: {old_screen}"

    # Update ONLY the two /product artwork properties
    seen_scale = 0
    seen_subtype = 0
    for sec_name, props in sections:
        if sec_name == "product":
            for entry in props:
                if entry[0] == "artwork-scale-factor":
                    assert len(entry[1]) == 4 and struct.unpack("<I", entry[1])[0] == 2
                    entry[1] = struct.pack("<I", 3)
                    seen_scale += 1
                elif entry[0] == "artwork-device-subtype":
                    assert len(entry[1]) == 4 and struct.unpack("<I", entry[1])[0] == 1792
                    entry[1] = struct.pack("<I", 2622)
                    seen_subtype += 1

    assert seen_scale == 1 and seen_subtype == 1, f"Expected 1 each, got {seen_scale}, {seen_subtype}"

    new_screen = (1206, 2622, 3)
    out_bytes = pack_idnt(platform, new_screen, sections)
    assert len(out_bytes) == len(raw_src) == 6260

    os.makedirs(os.path.dirname(DST_PATH), exist_ok=True)
    with open(DST_PATH, "wb") as f:
        f.write(out_bytes)

    h_old = hashlib.sha256(raw_src).hexdigest()
    h_new = hashlib.sha256(out_bytes).hexdigest()
    print(f"Source: {SRC_PATH} ({len(raw_src)} B, sha256={h_old})")
    print(f"Built : {DST_PATH} ({len(out_bytes)} B, sha256={h_new})")


if __name__ == "__main__":
    main()
