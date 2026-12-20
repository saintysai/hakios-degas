#!/usr/bin/env python3
"""
Exact verification & roundtrip parser for HakiOS IDNT v1 identity blobs,
mirroring degas_xnu_loader.c (identity_from_blob + build_degas_adt) and
mkidentity.py (blob + parse + screen).
"""
import hashlib
import struct
import sys

OLD_PATH = "/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/identity.bin"
NEW_PATH = "/home/boxd/HakiOS-degas/work/degas-userland-08i/out/identity-d93-1206x2622-3x.bin"

IDENTITY_BLOB_MAGIC = 0x544E4449  # "IDNT"
IDENTITY_SECTIONS = 4
IDENTITY_MAX_PROPS = 128
IDENTITY_MOST = 0x8000
SECTION_NAMES = ("root", "product", "haptics", "camera")
MKIDENTITY_WIDTHS = {
    1334: 750, 1792: 828, 2208: 1242, 2340: 1080, 2436: 1125, 2532: 1170,
    2556: 1179, 2622: 1206, 2688: 1242, 2778: 1284, 2796: 1290, 2868: 1320,
}


def identity_u32(buf: bytes, off: int) -> int:
    return (
        buf[off]
        | (buf[off + 1] << 8)
        | (buf[off + 2] << 16)
        | (buf[off + 3] << 24)
    )


def identity_terminated(buf: bytes, off: int, n: int) -> bool:
    for i in range(n):
        if buf[off + i] == 0:
            return i > 0
    return False


def loader_identity_from_blob(blob: bytes):
    """Exact port of degas_xnu_loader.c:identity_from_blob()."""
    size = len(blob)
    at = 12 + 32 + 12 + 4 * IDENTITY_SECTIONS  # 72
    if (
        size < at
        or size > IDENTITY_MOST
        or identity_u32(blob, 0) != IDENTITY_BLOB_MAGIC
        or identity_u32(blob, 4) != 1
        or identity_u32(blob, 8) != size
        or not identity_terminated(blob, 12, 32)
    ):
        raise AssertionError("Header validation failed in identity_from_blob")

    width = identity_u32(blob, 44)
    height = identity_u32(blob, 48)
    scale = identity_u32(blob, 52)
    if width == 0 or height == 0 or scale == 0 or scale > 4:
        raise AssertionError(f"Invalid screen dimensions: {width}x{height}@{scale}x")

    counts = []
    for s in range(IDENTITY_SECTIONS):
        c = identity_u32(blob, 56 + 4 * s)
        if c == 0 or c > IDENTITY_MAX_PROPS:
            raise AssertionError(f"Invalid section {s} count: {c}")
        counts.append(c)

    sections = {}
    for s in range(IDENTITY_SECTIONS):
        props = []
        for i in range(counts[s]):
            if size - at < 36 or not identity_terminated(blob, at, 32):
                raise AssertionError(f"Property header invalid at off={at:#x}")
            length = identity_u32(blob, at + 32)
            if length > size - at - 36:
                raise AssertionError(f"Property length {length} overflows at off={at:#x}")
            raw_name = blob[at : at + 32]
            nul = raw_name.index(0)
            assert raw_name[nul:] == b"\x00" * (32 - nul), f"Dirty name padding at {at:#x}"
            name = raw_name[:nul].decode("ascii")
            val_off = at + 36
            val = blob[val_off : val_off + length]
            aligned = (length + 3) & ~3
            pad = blob[val_off + length : val_off + aligned]
            assert pad == b"\x00" * (aligned - length), f"Dirty value padding at {name}"
            props.append({
                "index": i,
                "rec_off": at,
                "val_off": val_off,
                "name": name,
                "length": length,
                "value": val,
            })
            at += 36 + aligned
            if at > size:
                raise AssertionError(f"Cursor {at} > size {size}")
        sections[SECTION_NAMES[s]] = props

    if at != size:
        raise AssertionError(f"Trailing bytes: at={at} != size={size}")

    plat_raw = blob[12:44]
    plat_nul = plat_raw.index(0)
    assert plat_raw[plat_nul:] == b"\x00" * (32 - plat_nul)
    platform = plat_raw[:plat_nul].decode("ascii")

    # Cross-check mkidentity.py screen() invariant against /product properties
    prod_map = {p["name"]: p["value"] for p in sections["product"]}
    subtype = struct.unpack("<I", prod_map["artwork-device-subtype"])[0]
    art_scale = struct.unpack("<I", prod_map["artwork-scale-factor"])[0]
    assert subtype in MKIDENTITY_WIDTHS, f"subtype {subtype} not in mkidentity.py WIDTHS"
    assert (MKIDENTITY_WIDTHS[subtype], subtype, art_scale) == (width, height, scale), (
        f"Header ({width}x{height}@{scale}x) != /product ({MKIDENTITY_WIDTHS[subtype]}x{subtype}@{art_scale}x)"
    )

    return {
        "magic": "IDNT",
        "version": 1,
        "size": size,
        "sha256": hashlib.sha256(blob).hexdigest(),
        "platform": platform,
        "disp_width": width,
        "disp_height": height,
        "disp_scale": scale,
        "counts": tuple(counts),
        "sections": sections,
    }


def repack_idnt(parsed: dict) -> bytes:
    body = bytearray(parsed["platform"].encode("ascii").ljust(32, b"\x00"))
    body += struct.pack("<III", parsed["disp_width"], parsed["disp_height"], parsed["disp_scale"])
    body += struct.pack("<4I", *(len(parsed["sections"][s]) for s in SECTION_NAMES))
    for s in SECTION_NAMES:
        for p in parsed["sections"][s]:
            body += p["name"].encode("ascii").ljust(32, b"\x00")
            body += struct.pack("<I", len(p["value"]))
            body += p["value"]
            body += b"\x00" * ((-len(p["value"])) % 4)
    return struct.pack("<III", IDENTITY_BLOB_MAGIC, 1, 12 + len(body)) + bytes(body)


def emit_adt_node(name: str, props: list, children: list) -> bytes:
    """Simulate degas_xnu_loader.c dt_begin / dt_prop / dt_identity / dt_end."""
    all_props = [("name", name.encode("ascii") + b"\x00")] + props
    out = bytearray(struct.pack("<II", len(all_props), len(children)))
    for pname, pval in all_props:
        nb = pname.encode("ascii")
        assert len(nb) < 32
        out += nb.ljust(32, b"\x00")
        out += struct.pack("<I", len(pval))
        out += pval
        out += b"\x00" * ((-len(pval)) % 4)
    for ch in children:
        out += ch
    return bytes(out)


def parse_adt_node(data: bytes, pos: int = 0):
    """mkidentity.py parse() on emitted Apple Binary DeviceTree."""
    nprops, nchildren = struct.unpack_from("<II", data, pos)
    pos += 8
    props = []
    for _ in range(nprops):
        name = data[pos : pos + 32].split(b"\x00")[0].decode("ascii")
        length = struct.unpack_from("<I", data, pos + 32)[0] & 0x7FFFFFFF
        val = data[pos + 36 : pos + 36 + length]
        props.append((name, val))
        pos += 36 + ((length + 3) & ~3)
    children = []
    for _ in range(nchildren):
        ch, pos = parse_adt_node(data, pos)
        children.append(ch)
    return (props, children), pos


def verify_adt_roundtrip(parsed: dict):
    """Simulate build_degas_adt() /chosen + /product + /product/haptics + root emission."""
    chosen = emit_adt_node(
        "chosen",
        [
            ("display-scale", struct.pack("<I", parsed["disp_scale"])),
            ("display-size", struct.pack("<II", parsed["disp_width"], parsed["disp_height"])),
        ],
        [],
    )
    haptics = emit_adt_node(
        "haptics",
        [(p["name"], p["value"]) for p in parsed["sections"]["haptics"]],
        [],
    )
    product = emit_adt_node(
        "product",
        [(p["name"], p["value"]) for p in parsed["sections"]["product"]],
        [haptics],
    )
    root_props = [(p["name"], p["value"]) for p in parsed["sections"]["root"]]
    root_props.append(("platform-name", parsed["platform"].encode("ascii") + b"\x00"))
    adt = emit_adt_node("device-tree", root_props, [chosen, product])

    (r_props, r_children), end_pos = parse_adt_node(adt, 0)
    assert end_pos == len(adt)
    rmap = dict(r_props)
    assert rmap["platform-name"] == parsed["platform"].encode("ascii") + b"\x00"
    cmap = dict(r_children[0][0])
    assert struct.unpack("<I", cmap["display-scale"])[0] == parsed["disp_scale"]
    assert struct.unpack("<II", cmap["display-size"]) == (parsed["disp_width"], parsed["disp_height"])
    pmap = dict(r_children[1][0])
    assert struct.unpack("<I", pmap["artwork-scale-factor"])[0] == parsed["disp_scale"]
    assert struct.unpack("<I", pmap["artwork-device-subtype"])[0] == parsed["disp_height"]


def fmt_val(val: bytes) -> str:
    n = len(val)
    if n == 0:
        return "<empty>"
    if n == 4:
        u = struct.unpack("<I", val)[0]
        if all(32 <= b < 127 or b == 0 for b in val) and val[-1] == 0 and val[0] != 0:
            return f"u32={u} ({u:#x}) / str={val[:-1].decode('ascii')!r}"
        return f"u32={u} ({u:#x})"
    if n == 8 and not (val[-1] == 0 and all(32 <= b < 127 or b == 0 for b in val[:-1])):
        u = struct.unpack("<Q", val)[0]
        return f"u64={u} ({u:#x})"
    if all(32 <= b < 127 or b == 0 for b in val):
        parts = [s.decode("ascii") for s in val.split(b"\x00") if s]
        if len(parts) == 1 and val.endswith(b"\x00"):
            return f"str={parts[0]!r}"
        return f"strs={parts!r}"
    return f"hex[{n}]={val.hex()}"


def main():
    old_raw = open(OLD_PATH, "rb").read()
    new_raw = open(NEW_PATH, "rb").read()

    old = loader_identity_from_blob(old_raw)
    new = loader_identity_from_blob(new_raw)

    # 1. Exact roundtrip assertions
    assert repack_idnt(old) == old_raw, "OLD repack roundtrip failed!"
    assert repack_idnt(new) == new_raw, "NEW repack roundtrip failed!"
    verify_adt_roundtrip(old)
    verify_adt_roundtrip(new)

    # 2. Header & property diff audit
    assert old["size"] == new["size"] == 6260
    assert old["platform"] == new["platform"] == "t8030"
    assert old["counts"] == new["counts"] == (7, 78, 3, 58)
    assert (old["disp_width"], old["disp_height"], old["disp_scale"]) == (828, 1792, 2)
    assert (new["disp_width"], new["disp_height"], new["disp_scale"]) == (1206, 2622, 3)

    prop_diffs = []
    for s in SECTION_NAMES:
        op_list = old["sections"][s]
        np_list = new["sections"][s]
        assert len(op_list) == len(np_list)
        for op, np in zip(op_list, np_list):
            assert op["name"] == np["name"]
            assert op["rec_off"] == np["rec_off"]
            assert op["val_off"] == np["val_off"]
            assert op["length"] == np["length"]
            if op["value"] != np["value"]:
                prop_diffs.append((s, op["index"], op["name"], op["val_off"], op["value"], np["value"]))

    assert len(prop_diffs) == 2, f"Expected exactly 2 property diffs, got {len(prop_diffs)}"
    assert prop_diffs[0][:3] == ("product", 29, "artwork-scale-factor")
    assert prop_diffs[1][:3] == ("product", 76, "artwork-device-subtype")

    # 3. Byte-for-byte diff range check: zero unexpected bytes altered
    allowed_u32_offsets = {44, 48, 52, prop_diffs[0][3], prop_diffs[1][3]}
    allowed_bytes = set()
    for base_off in allowed_u32_offsets:
        allowed_bytes.update(range(base_off, base_off + 4))
    changed_byte_offsets = [i for i in range(len(old_raw)) if old_raw[i] != new_raw[i]]
    unexpected = [i for i in changed_byte_offsets if i not in allowed_bytes]
    assert not unexpected, f"Unexpected byte changes at offsets: {unexpected}"

    print("==============================================================================")
    print("IDENTITY BLOB ROUNDTRIP & STRUCTURAL VERIFICATION: PASS")
    print("==============================================================================")
    print(f"Old blob : {OLD_PATH}")
    print(f"  Size   : {old['size']} bytes | Magic: {old['magic']} v{old['version']}")
    print(f"  SHA256 : {old['sha256']}")
    print(f"  Header : platform={old['platform']!r} disp={old['disp_width']}x{old['disp_height']} @ {old['disp_scale']}x "
          f"({old['disp_width']//old['disp_scale']}x{old['disp_height']//old['disp_scale']} pt)")
    print(f"  Counts : root={old['counts'][0]}, product={old['counts'][1]}, haptics={old['counts'][2]}, camera={old['counts'][3]} (total={sum(old['counts'])})")
    print()
    print(f"New blob : {NEW_PATH}")
    print(f"  Size   : {new['size']} bytes | Magic: {new['magic']} v{new['version']}")
    print(f"  SHA256 : {new['sha256']}")
    print(f"  Header : platform={new['platform']!r} disp={new['disp_width']}x{new['disp_height']} @ {new['disp_scale']}x "
          f"({new['disp_width']//new['disp_scale']}x{new['disp_height']//new['disp_scale']} pt, iPhone 16 Pro D93)")
    print(f"  Counts : root={new['counts'][0]}, product={new['counts'][1]}, haptics={new['counts'][2]}, camera={new['counts'][3]} (total={sum(new['counts'])})")
    print()
    print("==============================================================================")
    print("EXACT DIFF (OLD 828x1792@2x -> NEW 1206x2622@3x)")
    print("==============================================================================")
    print(f"  [HDR +0x002c] disp_width                      : 828 (0x033c)  -> 1206 (0x04b6)")
    print(f"  [HDR +0x0030] disp_height                     : 1792 (0x0700) -> 2622 (0x0a3e)")
    print(f"  [HDR +0x0034] disp_scale                      : 2 (0x0002)    -> 3 (0x0003)")
    for s, idx, name, voff, ov, nv in prop_diffs:
        print(f"  [/{s}[{idx:2d}] val@{voff:#06x}] {name:24s}: {fmt_val(ov)} -> {fmt_val(nv)}")
    print(f"  Total altered bytes across {new['size']}-byte blob : {len(changed_byte_offsets)} bytes "
          f"(at offsets {', '.join(hex(x) for x in changed_byte_offsets)})")
    print(f"  All other {sum(new['counts']) - 2} properties & platform/gestalt/security fields: 100% BIT-IDENTICAL")
    print()

    print("==============================================================================")
    print("DYNAMIC ISLAND (inject_island.c / libhakios-island.dylib) VERIFICATION")
    print("==============================================================================")
    points_x = 414.0 / 1080.0
    points_y = 896.0 / 2400.0
    for label, ui_w, ui_h, sc, top, wid, hgt in [
        ("Run 8H (828x1792@2x, 414x896 pt, default island_px=8,230,88)", 414.0, 896.0, 2, 8, 230, 88),
        ("Run 8I (1206x2622@3x, 402x874 pt, scaled  island_px=8,223,86)", 402.0, 874.0, 3, 8, 223, 86),
    ]:
        pt_top = top * points_y
        pt_w = wid * points_x
        pt_h = hgt * points_y
        fb_top, fb_w, fb_h = pt_top * sc, pt_w * sc, pt_h * sc
        phys_top = pt_top * (2712.0 / ui_h)
        phys_w = pt_w * (1220.0 / ui_w)
        phys_h = pt_h * (2712.0 / ui_h)
        print(f"  {label}:")
        print(f"    UIKit points ({ui_w:.0f}x{ui_h:.0f} pt) : top={pt_top:.2f} pt, size={pt_w:.2f} x {pt_h:.2f} pt "
              f"(x=[{ui_w/2 - pt_w/2:.2f}, {ui_w/2 + pt_w/2:.2f}] pt)")
        print(f"    iOS FB px    ({int(ui_w*sc)}x{int(ui_h*sc)} px) : top={fb_top:.2f} px, size={fb_w:.2f} x {fb_h:.2f} px")
        print(f"    degas panel  (1220x2712 px): top={phys_top:.2f} px, size={phys_w:.2f} x {phys_h:.2f} px "
              f"(x=[{610 - phys_w/2:.2f}, {610 + phys_w/2:.2f}], y=[{phys_top:.2f}, {phys_top + phys_h:.2f}], cy={phys_top + phys_h/2:.2f} px)")
    print()

    print("==============================================================================")
    print("FULL PARSED PROPERTY DUMP OF NEW identity-d93-1206x2622-3x.bin (ALL 146 PROPS)")
    print("==============================================================================")
    for s in SECTION_NAMES:
        plist = new["sections"][s]
        print(f"\n--- /{s} ({len(plist)} properties) ---")
        for p in plist:
            marker = "  <== UPDATED FOR D93 @3x" if (s == "product" and p["name"] in ("artwork-scale-factor", "artwork-device-subtype")) else ""
            print(f"  [{p['index']:2d}] rec={p['rec_off']:#06x} val={p['val_off']:#06x} len={p['length']:2d}  "
                  f"{p['name']:36s} = {fmt_val(p['value'])}{marker}")


if __name__ == "__main__":
    main()
