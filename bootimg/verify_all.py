#!/usr/bin/env python3
"""Comprehensive offline + QEMU ARM64 (GICv3 & GICv2 trap-guard) + Android v4
verification suite for pack_degas_v4.py and degas_stage0_probe.bin.
"""
from __future__ import annotations

import gzip
import hashlib
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

ROOT = Path("/home/boxd/HakiOS-degas")
WORK = ROOT / "work/degas-v4-pack-01"
MU_ROOT = ROOT / "work/mu-degas-build-01/mu-degas"
QEMU_BIN = ROOT / "work/m1-tools-01/root/usr/bin/qemu-system-aarch64"

sys.path.insert(0, str(WORK))
sys.path.insert(0, str(ROOT / "tools"))

import pack_degas_v4
import inspect_degas

RAMOOPS_BASE = 0x480AF000
RAMOOPS_SIZE = 0x40000
RAMOOPS_SIG = 0x43474244


def align4(n: int) -> int:
    return (n + 3) & ~3


def build_synthetic_degas_dtb() -> bytes:
    """Build a valid FDT v17 blob modeling live Xiaomi 14T (degas) LK DTB."""
    strings = bytearray()
    str_offsets: dict[str, int] = {}

    def add_str(s: str) -> int:
        if s not in str_offsets:
            str_offsets[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\x00")
        return str_offsets[s]

    body = bytearray()

    def begin_node(name: str) -> None:
        body.extend(struct.pack(">I", 1))
        raw = name.encode("ascii") + b"\x00"
        body.extend(raw)
        body.extend(b"\x00" * (align4(len(raw)) - len(raw)))

    def end_node() -> None:
        body.extend(struct.pack(">I", 2))

    def prop(name: str, val: bytes) -> None:
        noff = add_str(name)
        body.extend(struct.pack(">III", 3, len(val), noff))
        body.extend(val)
        body.extend(b"\x00" * (align4(len(val)) - len(val)))

    # MediaTek tag_videolfb LE struct + LCM driver name (matches FRAMEBUFFER-CONTRACT.md)
    videolfb_raw = struct.pack(
        "<8I",
        0x00000001,  # islcmfound / flags
        0x000004C4,  # 1220 width
        0x00000A98,  # 2712 height
        12038,       # fps raw units (LE u32 offset 12 per FRAMEBUFFER-CONTRACT.md)
        0xFCC2F000,  # fb_base_l
        0x00000000,  # fb_base_h
        0x033D0000,  # vram_size
        32,          # bpp
    ) + b"n12a_36_02_0b_dsc_cmd_lcm_drv\x00"

    begin_node("")
    prop("model", b"Xiaomi 14T (degas) synthetic OS306 live DTB\x00")
    prop("compatible", b"mediatek,MT6897\x00")
    prop("#address-cells", struct.pack(">I", 2))
    prop("#size-cells", struct.pack(">I", 2))

    begin_node("chosen")
    prop("atag,videolfb", videolfb_raw)
    prop("atag,videolfb-fb_base_l", struct.pack(">I", 0xFCC2F000))
    prop("atag,videolfb-fb_base_h", struct.pack(">I", 0))
    prop("atag,videolfb-vramSize", struct.pack(">I", 0x033D0000))
    prop("atag,videolfb-islcmfound", struct.pack(">I", 1))
    prop("linux,initrd-start", struct.pack(">Q", 0x66F00000))
    prop("linux,initrd-end", struct.pack(">Q", 0x6AD5012E))
    prop(
        "bootargs",
        b"console=tty0 androidboot.hardware=mt6897 ramoops.mem_address=0x48090000 "
        b"ramoops.mem_size=0xe0000 ramoops.console_size=0x40000\x00",
    )
    end_node()

    begin_node("memory@40000000")
    prop("device_type", b"memory\x00")
    prop("reg", struct.pack(">QQQQ", 0x40000000, 0xBC000000, 0x100000000, 0x240000000))
    end_node()

    begin_node("reserved-memory")
    prop("#address-cells", struct.pack(">I", 2))
    prop("#size-cells", struct.pack(">I", 2))
    prop("ranges", b"")

    begin_node("pstore@48090000")
    prop("reg", struct.pack(">QQ", 0x48090000, 0xE0000))
    end_node()

    begin_node("framebuffer@fcc2f000")
    prop("reg", struct.pack(">QQ", 0xFCC2F000, 0x033D0000))
    end_node()

    end_node()  # reserved-memory
    end_node()  # root
    body.extend(struct.pack(">I", 9))  # FDT_END

    off_mem_rsvmap = 40
    mem_rsvmap = b"\x00" * 16  # empty terminator entry
    off_dt_struct = off_mem_rsvmap + len(mem_rsvmap)
    off_dt_strings = off_dt_struct + len(body)
    totalsize = align4(off_dt_strings + len(strings))

    header = struct.pack(
        ">10I",
        0xD00DFEED,      # magic
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        17,              # version
        16,              # last_comp_version
        0,               # boot_cpuid_phys
        len(strings),
        len(body),
    )
    blob = bytearray(header + mem_rsvmap + body + strings)
    blob.extend(b"\x00" * (totalsize - len(blob)))
    return bytes(blob)


def parse_ramoops_console(buf: bytes) -> dict[str, object]:
    sig, start, size = struct.unpack_from("<3I", buf, 0)
    assert sig == RAMOOPS_SIG, f"bad ramoops sig 0x{sig:08x} (expected 0x{RAMOOPS_SIG:08x})"
    assert 0 < size <= RAMOOPS_SIZE - 12, f"bad ramoops size {size}"
    assert start == size, f"expected non-wrapped start==size ({start} != {size})"
    raw_text = buf[12:12 + size]
    text = raw_text.decode("ascii")
    idx = text.rfind("CRC32=0x")
    assert idx > 0, "missing CRC32 line in telemetry"
    crc_hex = text[idx + 8:idx + 16]
    expected_crc = int(crc_hex, 16)
    actual_crc = zlib.crc32(raw_text[:idx]) & 0xFFFFFFFF
    assert actual_crc == expected_crc, f"CRC32 mismatch: 0x{actual_crc:08x} != 0x{expected_crc:08x}"
    return {
        "sig": f"0x{sig:08x}",
        "start": start,
        "size": size,
        "crc32": f"0x{actual_crc:08x}",
        "crc32_verified": True,
        "text": text,
    }


def load_elf_symbols(elf_path: Path) -> dict[str, int]:
    out = subprocess.check_output(["llvm-nm-20", "-n", str(elf_path)], text=True)
    syms: dict[str, int] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            syms[parts[2]] = int(parts[0], 16)
    return syms


def gate1_disasm_and_elf_audit(elf_path: Path, bin_path: Path, disasm_path: Path) -> dict[str, object]:
    syms = load_elf_symbols(elf_path)
    raw = bin_path.read_bytes()
    arm64_hdr = pack_degas_v4.validate_arm64_image(raw, label=str(bin_path))
    assert arm64_hdr["image_size"] == len(raw), (
        f"image_size {arm64_hdr['image_size']} != file length {len(raw)}"
    )
    assert syms["_start"] == 0x40000000
    assert (syms["stage0_vectors"] & 0x7FF) == 0, "stage0_vectors not 2 KiB aligned"

    undef = subprocess.check_output(["llvm-nm-20", "-u", str(elf_path)], text=True).strip()
    assert undef == "", f"unexpected undefined symbols: {undef}"
    relocs = subprocess.check_output(["llvm-readelf-20", "-r", str(elf_path)], text=True)
    assert "no relocations" in relocs.lower(), f"unexpected ELF relocations:\n{relocs}"

    dis = disasm_path.read_text()
    inst_re = re.compile(r"^([0-9a-f]+):\s+([0-9a-f]{8})\s+(\S+)(?:\s+(.*))?$")
    total_insns = 0
    stur_ldur: list[str] = []
    fp_simd: list[str] = []
    unaligned_imm: list[str] = []
    vec_sync_ok = False
    vec_sync_addr = f"{syms['stage0_vectors'] + 0x200:x}"

    for line in dis.splitlines():
        m = inst_re.match(line.strip())
        if not m:
            continue
        addr, _raw_hex, mnem, ops = m.group(1), m.group(2), m.group(3), m.group(4) or ""
        if mnem.startswith("."):
            continue
        total_insns += 1
        if addr == vec_sync_addr and mnem == "b" and "stage0_vectors+0x7" in ops:
            vec_sync_ok = True
        if "ur" in mnem and mnem.startswith(("ld", "st")):
            stur_ldur.append(line.strip())
        if re.search(r"\b[vqds][0-9]+\b", ops):
            fp_simd.append(line.strip())
        if mnem in ("ldr", "str", "ldp", "stp", "ldrh", "strh", "ldrsw"):
            im = re.search(r"#(-?0x[0-9a-f]+|-?[0-9]+)", ops)
            if im:
                off = int(im.group(1), 0)
                first_reg = ops.split(",")[0].strip()
                if mnem in ("ldrh", "strh"):
                    align = 2
                elif mnem == "ldrsw" or first_reg.startswith("w"):
                    align = 4
                elif first_reg.startswith("x"):
                    align = 8
                else:
                    align = 1
                if off % align != 0:
                    unaligned_imm.append(line.strip())

    assert total_insns > 100
    assert len(stur_ldur) == 0, f"found stur/ldur instructions: {stur_ldur[:5]}"
    assert len(fp_simd) == 0, f"found FP/SIMD instructions: {fp_simd[:5]}"
    assert len(unaligned_imm) == 0, f"found unaligned immediates: {unaligned_imm[:5]}"
    assert vec_sync_ok, f"vector +0x200 ({vec_sync_addr}) does not branch to .Lvec_sync_spx"

    return {
        "passed": True,
        "bin_bytes": len(raw),
        "bin_sha256": hashlib.sha256(raw).hexdigest(),
        "arm64_header": arm64_hdr,
        "total_instructions": total_insns,
        "stur_ldur_count": 0,
        "fp_simd_count": 0,
        "unaligned_imm_count": 0,
        "elf_relocations": 0,
        "undefined_symbols": 0,
        "vectors_addr": hex(syms["stage0_vectors"]),
        "vectors_el1h_sync_ok": vec_sync_ok,
        "symbols": {
            k: hex(syms[k])
            for k in (
                "_start",
                "stage0_entry",
                "stage0_main",
                "stage0_vectors",
                "stage0_ok",
                "stage0_fail",
                "stage0_unsupported",
                "__image_end",
            )
        },
    }


def qmp_stdio(proc: subprocess.Popen, obj: dict) -> dict:
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
    proc.stdin.flush()
    while True:
        line = proc.stdout.readline()
        if not line:
            err = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
            raise RuntimeError(f"QMP EOF (stderr={err})")
        msg = json.loads(line.decode("utf-8"))
        if "return" in msg or "error" in msg:
            return msg


def run_qemu_case(
    elf_path: Path,
    bin_path: Path,
    dtb_path: Path,
    dump_path: Path,
    gic_version: int,
    expect_trap: bool,
) -> dict[str, object]:
    syms = load_elf_symbols(elf_path)
    ok_off = syms["stage0_ok"] - syms["_start"]
    fail_off = syms["stage0_fail"] - syms["_start"]

    if dump_path.exists():
        dump_path.unlink()

    env = os.environ.copy()
    ld_paths = [
        str(ROOT / "work/m1-tools-01/root/usr/lib/x86_64-linux-gnu"),
        str(ROOT / "work/m1-tools-01/root/lib/x86_64-linux-gnu"),
    ]
    if env.get("LD_LIBRARY_PATH"):
        ld_paths.append(env["LD_LIBRARY_PATH"])
    env["LD_LIBRARY_PATH"] = ":".join(ld_paths)

    cmd = [
        str(QEMU_BIN),
        "-L", str(ROOT / "work/m1-tools-01/root/usr/share/qemu"),
        "-machine", f"virt,accel=tcg,gic-version={gic_version},secure=off",
        "-cpu", "cortex-a76",
        "-smp", "1",
        "-m", "512M",
        "-nodefaults",
        "-no-user-config",
        "-kernel", str(bin_path),
        "-dtb", str(dtb_path),
        "-display", "none",
        "-qmp", "stdio",
    ]
    proc = subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert proc.stdout is not None
        greeting = proc.stdout.readline()
        if not greeting:
            err = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
            raise RuntimeError(f"QEMU exited before greeting: {err}")
        assert "return" in qmp_stdio(proc, {"execute": "qmp_capabilities"})
        time.sleep(0.3)
        assert "return" in qmp_stdio(proc, {"execute": "stop"})
        reg_resp = qmp_stdio(proc, {"execute": "human-monitor-command", "arguments": {"command-line": "info registers"}})
        regs_txt = reg_resp.get("return", "")
        assert "return" in qmp_stdio(
            proc,
            {
                "execute": "pmemsave",
                "arguments": {"val": RAMOOPS_BASE, "size": 4096, "filename": str(dump_path)},
            },
        )
        pc_match = re.search(r"PC=([0-9a-fA-F]+)", regs_txt)
        assert pc_match is not None, f"could not parse PC from:\n{regs_txt}"
        parked_pc = int(pc_match.group(1), 16)
        qmp_stdio(proc, {"execute": "quit"})
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    ramoops_raw = dump_path.read_bytes()
    parsed = parse_ramoops_console(ramoops_raw)
    txt = str(parsed["text"])

    load_match = re.search(r"LOAD_PA=(0x[0-9a-f]+)", txt)
    assert load_match is not None, f"missing LOAD_PA in telemetry:\n{txt}"
    load_pa = int(load_match.group(1), 16)
    expected_ok_pc = load_pa + ok_off
    assert expected_ok_pc <= parked_pc <= expected_ok_pc + 4, (
        f"PC {hex(parked_pc)} not in stage0_ok ({hex(expected_ok_pc)}..{hex(expected_ok_pc+4)}); "
        f"stage0_fail={hex(load_pa + fail_off)}"
    )

    for needle in (
        "CurrentEL=0x0000000000000004 (EL1)",
        "M=0",
        "MIDR_EL1=0x",
        "MPIDR_EL1=0x",
        "CNTFRQ_EL0=0x",
        "CNTVCT_EL0=0x",
        "X0_DTB_PA=0x",
        "FDT magic=0xd00dfeed",
        "CHOSEN atag,videolfb ",
        "n12a_36_02_0b_dsc_cmd_lcm_drv",
        "CHOSEN atag,videolfb-fb_base_l len=4 be32=0xfcc2f000",
        "CHOSEN atag,videolfb-vramSize len=4 be32=0x033d0000",
        "MEMORY memory@40000000[0] base=0x0000000040000000 size=0x0000000020000000",
        "RSVMEM pstore@48090000[0] base=0x0000000048090000 size=0x00000000000e0000",
        "RSVMEM framebuffer@fcc2f000[0] base=0x00000000fcc2f000 size=0x00000000033d0000",
        "=== DEGAS_STAGE0_END ===",
    ):
        assert needle in txt, f"missing {needle!r} in QEMU gic{gic_version} ramoops:\n{txt}"

    if expect_trap:
        assert "ICC_CTLR_EL1=TRAP(ESR=0x" in txt, f"expected GICv2 trap catch in:\n{txt}"
    else:
        assert "TRAP(" not in txt, f"unexpected trap in GICv3 run:\n{txt}"
        assert "ICC_CTLR_EL1=0x" in txt and "EOImode=" in txt

    return {
        "passed": True,
        "gic_version": gic_version,
        "load_pa": hex(load_pa),
        "parked_pc": hex(parked_pc),
        "expected_stage0_ok_pc": hex(expected_ok_pc),
        "parked_in_stage0_ok": True,
        "ramoops": parsed,
    }


def gate4_packer_tests(bin_path: Path) -> dict[str, object]:
    out_img = WORK / "boot_degas_stage0_probe.img"
    manifest_path = WORK / "boot_degas_stage0_probe.manifest.json"

    # 1) Pack + verify via CLI (template mode)
    res_pack = subprocess.run(
        [
            sys.executable,
            str(WORK / "pack_degas_v4.py"),
            "--payload", str(bin_path),
            "--out", str(out_img),
            "--verify",
            "--manifest", str(manifest_path),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    pack_json = json.loads(res_pack.stdout)
    assert pack_json["verify"]["verified"] is True
    assert pack_json["verify"]["payload_exact_match"] is True
    assert pack_json["verify"]["header"]["signature_size"] == 0
    assert pack_json["verify"]["gzip"]["magic_hex"].startswith("1f8b")

    # 2) Standalone --verify-only mode
    res_ver = subprocess.run(
        [
            sys.executable,
            str(WORK / "pack_degas_v4.py"),
            "--verify-only",
            "--out", str(out_img),
            "--payload", str(bin_path),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    ver_json = json.loads(res_ver.stdout)
    assert ver_json["verify"]["verified"] is True

    # 3) Cross-check with HakiOS-degas tools/inspect_degas.py android() parser
    with out_img.open("rb") as fh:
        insp = inspect_degas.android(fh, out_img.stat().st_size)
    assert insp == {
        "version": 4,
        "kernel_bytes": pack_json["pack"]["compressed_kernel"]["bytes"],
        "ramdisk_bytes": 0,
        "kernel_format": "gzip",
    }, f"inspect_degas mismatch: {insp}"

    # 4) Cross-check with mu-degas degas_boot.stock_header & package_probe_boot.parse_v4_header
    sys.path.insert(0, str(MU_ROOT / "tools"))
    import degas_boot
    import package_probe_boot
    hdr_page = degas_boot.stock_header(out_img)
    mu_parsed = package_probe_boot.parse_v4_header(hdr_page)
    assert mu_parsed["header_version"] == 4
    assert mu_parsed["header_size"] == 1584
    assert mu_parsed["ramdisk_size"] == 0
    assert mu_parsed["signature_size"] == 0
    assert mu_parsed["kernel_size"] == pack_json["pack"]["compressed_kernel"]["bytes"]
    with tempfile.TemporaryDirectory(prefix="degas-v4-test-", dir=WORK) as td:
        tdir = Path(td)

        # 5) Test --stock-boot exact header preservation
        synth_stock = tdir / "synth_os306_boot.img"
        hdr = pack_degas_v4.build_v4_header_template(
            os_version=0x1E00018B,
            cmdline="buildvariant=user",
        )
        struct.pack_into("<I", hdr, 8, 1234)
        synth_stock.write_bytes(bytes(hdr) + b"\x02\x21\x4c\x18" + b"\x00" * (4096 - 4))
        out_from_stock = tdir / "from_stock.img"
        r_stock = pack_degas_v4.pack_boot_v4(bin_path, out_from_stock, stock_boot_path=synth_stock)
        v_stock = pack_degas_v4.verify_boot_v4(out_from_stock, expected_payload_path=bin_path, stock_boot_path=synth_stock)
        assert v_stock["header"]["os_version"] == "0x1e00018b"
        assert v_stock["header"]["cmdline"] == "buildvariant=user"
        assert v_stock["header"]["signature_size"] == 0
        assert r_stock["header_source"].startswith("stock:")

        # 6) Negative rejection tests
        neg_results = {}

        bad_magic = tdir / "bad_magic.bin"
        raw_bad = bytearray(bin_path.read_bytes())
        raw_bad[0x38:0x3C] = b"NOPE"
        bad_magic.write_bytes(raw_bad)
        try:
            pack_degas_v4.pack_boot_v4(bad_magic, tdir / "neg1.img")
            raise AssertionError("failed to reject bad ARM64 magic")
        except ValueError as e:
            neg_results["bad_arm64_magic"] = str(e)

        bad_toff = tdir / "bad_toff.bin"
        raw_bad = bytearray(bin_path.read_bytes())
        struct.pack_into("<Q", raw_bad, 8, 0x80000)
        bad_toff.write_bytes(raw_bad)
        try:
            pack_degas_v4.pack_boot_v4(bad_toff, tdir / "neg2.img")
            raise AssertionError("failed to reject non-zero text_offset")
        except ValueError as e:
            neg_results["nonzero_text_offset"] = str(e)

        bad_sz = tdir / "bad_sz.bin"
        raw_bad = bytearray(bin_path.read_bytes())
        struct.pack_into("<Q", raw_bad, 16, 0x8000000)  # 128 MiB > 124.5 MiB
        bad_sz.write_bytes(raw_bad)
        try:
            pack_degas_v4.pack_boot_v4(bad_sz, tdir / "neg3.img")
            raise AssertionError("failed to reject oversized image_size")
        except ValueError as e:
            neg_results["oversized_mb_kernel"] = str(e)

        bad_sig = tdir / "bad_sig.img"
        img_mut = bytearray(out_img.read_bytes())
        struct.pack_into("<I", img_mut, 1580, 4096)
        bad_sig.write_bytes(img_mut)
        try:
            pack_degas_v4.verify_boot_v4(bad_sig)
            raise AssertionError("failed to reject non-zero signature_size")
        except ValueError as e:
            neg_results["nonzero_signature_size"] = str(e)

        bad_gz = tdir / "bad_gz.img"
        img_mut = bytearray(out_img.read_bytes())
        img_mut[4096 + 40] ^= 0xFF
        bad_gz.write_bytes(img_mut)
        try:
            pack_degas_v4.verify_boot_v4(bad_gz, expected_payload_path=bin_path)
            raise AssertionError("failed to reject corrupted gzip stream")
        except Exception as e:
            neg_results["corrupted_gzip"] = f"{type(e).__name__}: {e}"

    return {
        "passed": True,
        "boot_degas_stage0_probe_img": {
            "path": str(out_img),
            "bytes": out_img.stat().st_size,
            "sha256": hashlib.sha256(out_img.read_bytes()).hexdigest(),
            "kernel_gzip_bytes": pack_json["pack"]["compressed_kernel"]["bytes"],
            "gzip_magic_hex": pack_json["pack"]["compressed_kernel"]["magic_hex"],
            "signature_size": 0,
            "inspect_degas_ok": True,
            "mu_degas_parsers_ok": True,
        },
        "stock_boot_preservation_ok": True,
        "negative_tests_rejected": neg_results,
    }


def main() -> int:
    elf_path = WORK / "degas_stage0_probe.elf"
    bin_path = WORK / "degas_stage0_probe.bin"
    disasm_path = WORK / "degas_stage0_probe.disasm.txt"
    dtb_path = WORK / "mock_degas_os306.dtb"

    dtb = build_synthetic_degas_dtb()
    dtb_path.write_bytes(dtb)

    report = {
        "gate1_disasm_and_elf": gate1_disasm_and_elf_audit(elf_path, bin_path, disasm_path),
        "gate2_qemu_gicv3_el1_m0": run_qemu_case(
            elf_path, bin_path, dtb_path, WORK / "qemu_ramoops_gic3.bin", gic_version=3, expect_trap=False
        ),
        "gate3_qemu_gicv2_trap_guard": run_qemu_case(
            elf_path, bin_path, dtb_path, WORK / "qemu_ramoops_gic2.bin", gic_version=2, expect_trap=True
        ),
        "gate4_packer_selftest": gate4_packer_tests(bin_path),
    }

    out_report = WORK / "verification_report.json"
    out_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
