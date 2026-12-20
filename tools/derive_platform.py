"""Derive a schema-test SoC directory from static DT evidence, never a boot profile."""
import argparse
import json
import re
import tomllib
from pathlib import Path

if __package__:
    from . import inspect_degas as audit
else:
    import inspect_degas as audit


def evidence(dtb):
    uart, = audit.values(dtb["/__symbols__"], "uart0")
    props = dtb[uart]
    audit.require(uart.startswith("/soc/serial@") and "mediatek,mt6577-uart" in audit.values(props),
                  "not a UART0 declaration")
    audit.require(len(props["reg"]) == 16, "uart0 tuple")
    uart_reg = int.from_bytes(props["reg"][:8], "big")
    audit.require(int(uart.split("@")[1], 16) == uart_reg, "uart mismatch")
    capacities = sorted((int.from_bytes(p["reg"], "big"), int.from_bytes(p["capacity-dmips-mhz"], "big"))
                        for p in dtb.values() if p.get("device_type") == b"cpu\0")
    return dict(uart0_symbol=uart, uart0_register=uart_reg, capacities=[v for _, v in capacities])


def span(platform, blocks):
    # Upstream tools/devicetree.py, section "window over the peripherals".
    regs = [platform["gic_dist"], *blocks.values()]
    low = min(regs) & ~0xffffff
    high = (max(regs) + 0x1000000) & ~0xffffff
    for addr in (platform["gic_redist"], platform["uart0"]):
        audit.require(low <= addr < high, "GIC or UART outside derived span")
    return low, high - low


def generate(folder, dest):
    out, dtb, dtbo = audit.load_images(folder)
    source = audit.describe(out, dtb, dtbo)
    audit.verify_config(source)
    item = evidence(dtb)
    platform = source["platform"].copy()
    platform["uart0"] = item["uart0_register"]
    platform["io_base"], platform["io_size"] = span(platform, source["blocks"])
    caps = item["capacities"]
    platform["big_cores"] = [i for i, n in enumerate(caps) if n == max(caps)]
    item.update(scope="schema check only", cpu_model_group=source["platform"]["big_cores"],
                max_capacity_group=platform["big_cores"], io_base=platform["io_base"],
                io_size=platform["io_size"], boot_ready=False)
    lines = ['name = "mt6897"', 'description = "MT6897 - static schema check only"']
    for title, fields in [("platform", platform), ("blocks", source["blocks"])]:
        lines.extend(["", f"[{title}]"])
        for key, value in fields.items():
            val = hex(value) if type(value) is int and value >= 4096 else json.dumps(value)
            lines.append(f"{key} = {val}")
    text = "\n".join(lines) + "\n"
    audit.require(tomllib.loads(text)["platform"] == platform, "TOML roundtrip")
    dest.mkdir()
    with (dest/"mt6897.toml").open("x") as f:
        f.write(text)
    with (dest/"derivation.json").open("x") as f:
        print(json.dumps(item, indent=2, sort_keys=True), file=f)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images", type=Path, default=audit.DEFAULT)
    parser.add_argument("new_directory", type=Path)
    opt = parser.parse_args()
    generate(opt.images, opt.new_directory)
