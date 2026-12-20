#!/usr/bin/env python3
"""Generate xnu/bsd/dev/board/mtk_mali_csffw_blob.c from a device-extracted mali_csffw.bin."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path

EXPECTED_SIZE = 290816
EXPECTED_SHA256 = "3bbb5e9568ad65911a820e57034a77dde48f5b3ddf8711f3cd9ac336dcba2975"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input_bin", type=Path, help="Path to /vendor/firmware/mali_csffw.bin extracted from Xiaomi 14T (degas)")
    ap.add_argument("output_c", type=Path, help="Destination path for mtk_mali_csffw_blob.c")
    ap.add_argument("--allow-mismatch", action="store_true", help="Allow firmware sizes/hashes different from OS3.0.306")
    args = ap.parse_args()

    data = args.input_bin.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if not args.allow_mismatch:
        if len(data) != EXPECTED_SIZE:
            raise SystemExit(f"Unexpected firmware size: {len(data)} (expected {EXPECTED_SIZE}); pass --allow-mismatch to override")
        if digest != EXPECTED_SHA256:
            raise SystemExit(f"Unexpected SHA-256: {digest} (expected {EXPECTED_SHA256}); pass --allow-mismatch to override")

    lines = [
        "/*",
        " * Generated locally from device-extracted /vendor/firmware/mali_csffw.bin",
        f" * Size:   {len(data)} bytes",
        f" * SHA256: {digest}",
        " */",
        '#include "mtk_mali_csffw_blob.h"',
        "",
        f"const size_t mtk_mali_csffw_size = {len(data)}u;",
        "const uint8_t mtk_mali_csffw_data[MTK_MALI_CSFFW_SIZE] = {",
    ]
    for off in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[off : off + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")

    args.output_c.parent.mkdir(parents=True, exist_ok=True)
    args.output_c.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {args.output_c} ({len(data)} bytes, sha256={digest})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
