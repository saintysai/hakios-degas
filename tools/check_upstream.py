"""Run host-only checks in a new directory. No target, toolchain or USB needed."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess as sp
import sys

ROOT = Path(__file__).resolve().parents[1]


def check(test, message):
    if not test:
        raise ValueError(message)


def run(refs, out):
    lock = json.loads((ROOT / "upstream.lock.json").read_text())
    refs = refs.resolve()
    out = out.resolve()
    mtk = refs/"mtk-helio"
    tool = mtk/"tools/boards.py"
    for name, config in lock.items():
        path = refs/name
        git = ["git", "-C", str(path)]
        for ref, key in [("HEAD", "revision"), ("origin/devices", "devices")]:
            if key not in config:
                continue
            got = sp.check_output(git + ["rev-parse", ref], text=True).strip()
            check(got == config[key], "revision mismatch " + name)
    check(not sp.check_output(["git", "-C", str(mtk), "status", "--porcelain"]), "dirty reference")
    for p, key in [(tool, "boards_sha256"), (mtk/"loader/chainboot.py", "chainboot_sha256")]:
        check(hashlib.sha256(p.read_bytes()).hexdigest() == lock["mtk-helio"][key], str(p))
    out.mkdir()
    args = [sys.executable, "-B", str(tool), "--alone", "--devices", str(ROOT/"devices"),
            "--soc-dir", str(ROOT/"reports/schema-01")]
    for name, extra in [("check", []), ("status", ["degas"]), ("gen", ["--out", str(out/"generated")])]:
        result = sp.run(args + [name, *extra], cwd=mtk, capture_output=True, text=True, timeout=30)
        with (out/(name+".txt")).open("x") as f:
            f.write(result.stdout + result.stderr)
        print(name, result.returncode, result.stdout[:170], result.stderr[:200])
        result.check_returncode()
    header = (out/"generated/hakios_board_table.h").read_text()
    check('"degas"' in header and '"mt6897"' in header and ".features = 0," in header, "bad table")
    check(not list(out.rglob("hakios_platform.h")), "unexpected loader config")
    print("SCHEMA_OK loader=false features=0 boot_ready=false")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("refs", type=Path)
    parser.add_argument("new_output", type=Path)
    opts = parser.parse_args()
    run(opts.refs, opts.new_output)
