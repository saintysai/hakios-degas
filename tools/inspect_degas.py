"""Inspect only the pinned OS306 inputs. No phone access, extraction or packing."""
import argparse
import hashlib
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAMES = ("boot", "init_boot", "vendor_boot", "dtbo", "lk")
LOCK = ROOT / "devices/degas/inputs.json"
DEFAULT = Path.home() / "Unduhan/ColorOS17_CN_PMB110_17.0.0.101_degas_OS306_B27/images"


def require(ok, why):
    if not ok:
        raise ValueError(why)


def match(folder):
    expected = json.loads(LOCK.read_text())
    require(set(expected) == set(NAMES), "wrong input set")
    for name, meta in expected.items():
        path = folder / (name + ".img")
        require(path.is_file() and not path.is_symlink(), name)
        require(path.stat().st_size == meta["size"], name + " size")
        with path.open("rb") as stream:
            got = hashlib.file_digest(stream, "sha256").hexdigest()
        require(got == meta["sha256"], name + " digest")
    return expected


def readat(file, off, size):
    file.seek(off)
    data = file.read(size)
    require(len(data) == size, "truncated input")
    return data


def u32(data, pos):
    return struct.unpack_from("<I", data, pos)[0]


def align(n, block):
    return (n + block - 1) // block * block


def android(file, size):
    h = readat(file, 0, 4096)
    require(h[:8] == b"ANDROID!" and u32(h, 40) == 4, "expected Android v4")
    require(u32(h, 20) == 1584, "wrong Android header size")
    k, r = struct.unpack_from("<II", h, 8)
    require(4096 + align(k, 4096) + align(r, 4096) + u32(h, 1580) <= size,
            "Android sections out of range")
    sig = readat(file, 4096, min(k, 4))
    fmt = "none" if not k else "unknown"
    if sig == bytes.fromhex("02214c18"):
        fmt = "lz4-legacy"
    elif sig.startswith(b"\x1f\x8b"):
        fmt = "gzip"
    return dict(version=4, kernel_bytes=k, ramdisk_bytes=r, kernel_format=fmt)


def vendor(file, size):
    h = readat(file, 0, 4096)
    require(h[:8] == b"VNDRBOOT" and u32(h, 8) == 4, "expected vendor v4")
    page, ram = u32(h, 12), u32(h, 24)
    hs, n, _, table_bytes, count, stride, bootconfig = struct.unpack_from("<IIQIIII", h, 2096)
    require(hs == 2128 and page == 4096 and stride == 108, "vendor layout")
    off = align(hs, page) + align(ram, page)
    require(count * stride == table_bytes and 0 < n < 8 << 20, "vendor table")
    require(off + align(n, page) + align(table_bytes, page) + bootconfig <= size,
            "vendor sections out of range")
    return dict(version=4, page=page, ramdisk_bytes=ram, ramdisk_fragments=count,
                dtb_bytes=n, dtb_offset=off), readat(file, off, n)


def table(data):
    require(len(data) >= 32, "short DT table")
    magic, size, hs, stride, count, start, _, version = struct.unpack_from(">8I", data)
    require(magic == 0xd7b7ab1e and version == 0, "expected Android DT table v0")
    require(hs == 32 and stride == 32 and start >= hs and count == 1,
            "expected exactly one v0 DT entry, do not guess a selection")
    end = start + count * stride
    require(end <= size <= len(data), "DT table bounds")
    n, off = struct.unpack_from(">2I", data, start)
    require(off >= end and n >= 40 and off + n <= size, "DT entry bounds")
    return data[off:off+n]


def cstr(buf, index):
    require(0 <= index < len(buf), "FDT string index")
    end = buf.find(b"\0", index)
    require(end >= 0, "unterminated FDT string")
    return buf[index:end].decode("ascii"), end + 1


def nodes(data):
    require(len(data) >= 40, "short FDT")
    magic, size, tree, names, _, version, _, _, nstr, ntree = struct.unpack_from(">10I", data)
    require(magic == 0xd00dfeed and version == 17, "expected FDT v17")
    require(max(names + nstr, tree + ntree) <= size <= len(data), "FDT bounds")
    strings = data[names:names+nstr]
    body = data[tree:tree+ntree]
    found, stack, i = {}, [], 0
    while i + 4 <= len(body):
        op = struct.unpack_from(">I", body, i)[0]
        i += 4
        if op == 1:
            name, i = cstr(body, i)
            i = align(i, 4)
            path = (stack[-1].rstrip("/") if stack else "") + "/" + name
            require(path not in found and (stack or path == "/"), "invalid FDT path")
            stack.append(path)
            found[path] = {}
        elif op == 2:
            require(stack, "unbalanced FDT")
            stack.pop()
        elif op == 3:
            require(stack and i+8 <= len(body), "invalid FDT property")
            n, key = struct.unpack_from(">2I", body, i)
            i += 8
            require(i+n <= len(body), "FDT property bounds")
            key, _ = cstr(strings, key)
            found[stack[-1]][key] = body[i:i+n]
            i = align(i+n, 4)
        elif op == 4:
            continue
        elif op == 9:
            require(not stack and "/" in found, "incomplete FDT")
            return found
        else:
            raise ValueError("invalid FDT token")
    raise ValueError("missing FDT end")


def values(props, key="compatible"):
    return [s.decode("ascii", "replace") for s in props.get(key, b"").split(b"\0") if s]


def load_images(folder):
    inputs = match(folder)
    out = {}
    for name in ("boot", "init_boot"):
        with (folder / (name+".img")).open("rb") as f:
            out[name] = android(f, inputs[name]["size"])
    with (folder / "vendor_boot.img").open("rb") as f:
        out["vendor_boot"], dt = vendor(f, inputs["vendor_boot"]["size"])
    return out, nodes(table(dt)), nodes(table((folder/"dtbo.img").read_bytes()))


def describe(out, base, overlay):
    require(values(base["/"]) == ["mediatek,MT6897"], "different SoC")
    require(base["/soc"].get("ranges") == b"", "unknown bus address translation")
    for node in ["/", "/soc"]:
        for k in ["#address-cells", "#size-cells"]:
            require(base[node][k] == bytes.fromhex("00000002"), "unexpected cell size")

    def one(compat):
        names = [n for n, v in base.items() if compat in values(v)]
        require(len(names) == 1, "expected unique " + compat)
        return names[0]

    def addr(node, index=0):
        require(node.rsplit("/", 1)[0] in ("", "/soc"), "unmapped bus")
        reg = base[node]["reg"]
        require(len(reg) % 16 == 0 and len(reg) >= (index + 1) * 16, "bad register tuple")
        return struct.unpack_from(">Q", reg, index * 16)[0]

    cpus = sorted((int.from_bytes(d["reg"], "big"), values(d)[0])
                  for p, d in base.items() if p.startswith("/cpus/") and
                  d.get("device_type") == b"cpu\0")
    require([i for i, _ in cpus] == [i << 8 for i in range(8)], "unexpected CPU affinity")
    require({name for _, name in cpus} == {"arm,cortex-a510", "arm,cortex-a715"}, "unexpected cores")
    gic = one("arm,gic-v3")
    method, = values(base[one("arm,psci-1.0")], "method")
    require(method == "smc", "PSCI method")
    platform = dict(gic_dist=addr(gic), gic_redist=addr(gic, 1), cores=len(cpus),
                    core_shift=8, big_cores=[j for j, (_, k) in enumerate(cpus)
                                             if k == "arm,cortex-a715"], psci=method)
    items = {"gpio": "mediatek,gpio", "topckgen": "mediatek,topckgen",
             "mali": "arm,mali-valhall", "toprgu": "mediatek,mt6897-wdt"}
    blocks = {k: addr(one(v)) for k, v in items.items()}
    static = dict(chip=values(base["/"])[0], cpu_types=[s for _, s in cpus],
                  timer_hz=int.from_bytes(base[one("arm,armv8-timer")]["clock-frequency"], "big"),
                  ufs_node=one("mediatek,mt8183-ufshci"),
                  uart_candidates=[p for p, v in base.items() if "mediatek,mt6577-uart" in values(v)],
                  static_ramoops=[p for p, v in base.items() if "ramoops" in values(v)],
                  simple_framebuffers=[p for p, v in base.items() if "simple-framebuffer" in values(v)],
                  dtb_nodes=len(base), dtbo_nodes=len(overlay),
                  panel_symbols=sorted(k for k in overlay.get("/__symbols__", {}) if k.startswith("degas_")),
                  touch_overlay=[p for p, v in overlay.items() if "xiaomi,touch-spi" in values(v)])
    require(static["panel_symbols"], "expected degas panel references")
    return dict(images=out, static=static, platform=platform, blocks=blocks,
                scope="B27 OS306 static DTB and unmerged DTBO only", boot_ready=False)


def verify_config(data):
    import tomllib
    with (ROOT / "devices/degas/board.toml").open("rb") as f:
        board = tomllib.load(f)
    with (ROOT / "soc/mt6897.toml").open("rb") as f:
        soc = tomllib.load(f)
    require(board["name"] == "degas" and board["soc"] == soc["name"] == "mt6897", "wrong target")
    require(set(board) == {"name","description","soc","features"} and board["features"] == [],
            "audit only: no driver, display, clock, storage or loader parameters")
    require(set(soc) == {"name","description","platform","blocks"}, "unknown SoC sections")
    for key in ("platform", "blocks"):
        require(soc[key] == data[key], key + " differs from the verified DTB")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images", type=Path, default=DEFAULT)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    data = describe(*load_images(args.images))
    verify_config(data)
    formatted = json.dumps(data, indent=2, sort_keys=True)
    if args.out:
        with args.out.open("x") as f:
            print(formatted, file=f)
    else:
        print(formatted)


if __name__ == "__main__":
    main()
