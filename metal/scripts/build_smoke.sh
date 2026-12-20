#!/usr/bin/env bash
set -euo pipefail

BASE=/home/boxd/HakiOS-degas
WORK="$BASE/work/degas-mali-metal-07"
SRC="$WORK/src"
OUT="$WORK/out"
BIN="$OUT/mali_air_smoke"

CC="$BASE/work/xnu-degas-01/deps/host/bin/xnu-clang"
OTOOL="$BASE/work/xnu-degas-01/deps/host/bin/otool"
NM="$BASE/work/xnu-degas-01/deps/host/bin/nm"
SDK="$BASE/work/xnu-sdk-01/iPhoneOS16.5.sdk"
PACSTRIP="$BASE/work/ios27-rootfs-01/hostbin/pacstrip"
LDID="$BASE/work/ios27-rootfs-01/hostbin/ldid"
AIR_DYLIB="$BASE/work/degas-mali-mesa-02/out-darwin-v11/libhakiosair.dylib"
EXPORTED="$BASE/work/degas-mali-mesa-02/exported-symbols.txt"

echo "=== Compiling & linking mali_air_smoke ==="
"$CC" -arch arm64 -Xclang -target-feature -Xclang +pauth \
    -isysroot "$SDK" -D_DARWIN_C_SOURCE -mios-version-min=16.0 -Os -Wl,-fixup_chains \
    -I"$SRC" \
    -framework Foundation -framework Metal -lobjc \
    -o "$BIN.raw" \
    "$SRC/mali_air_smoke.m" "$AIR_DYLIB"

echo "=== Promoting Mach-O header to arm64e (PAC00, 0x80000002) ==="
python3 - "$BIN.raw" << 'PYEOF'
import struct, sys
path = sys.argv[1]
with open(path, "r+b") as f:
    hdr = f.read(12)
    magic, cputype, cpusub = struct.unpack("<III", hdr)
    assert magic == 0xfeedfacf and cputype == 0x0100000c
    f.seek(8)
    f.write(struct.pack("<I", 0x80000002))
PYEOF

echo "=== Running pacstrip macho + census ==="
"$PACSTRIP" macho "$BIN.raw" "$BIN"
rm -f "$BIN.raw"
"$PACSTRIP" census "$BIN"

echo "=== Signing with ldid -S ==="
"$LDID" -S "$BIN"

echo "=== Verification: file, otool -hv, otool -L ==="
file "$BIN"
"$OTOOL" -hv "$BIN"
"$OTOOL" -L "$BIN"

echo "=== Verification: _rwa_* symbol resolution ==="
"$NM" -u "$BIN" | grep "^_rwa_" | sort -u > "$OUT/smoke-undef-rwa.txt"
awk '{print $3}' "$EXPORTED" | sort -u > "$OUT/libhakiosair-exported-rwa.txt"
UNDEF_CNT=$(wc -l < "$OUT/smoke-undef-rwa.txt")
MISSING=$(comm -23 "$OUT/smoke-undef-rwa.txt" "$OUT/libhakiosair-exported-rwa.txt" || true)
echo "Undefined _rwa_* symbols in mali_air_smoke: $UNDEF_CNT"
cat "$OUT/smoke-undef-rwa.txt"
if [ -n "$MISSING" ]; then
    echo "ERROR: Unresolved _rwa_* symbols:"
    echo "$MISSING"
    exit 1
fi
echo "OK: 0 unresolved _rwa_* symbols ($UNDEF_CNT/$UNDEF_CNT resolved)"

echo "=== SHA-256 & Size ==="
ls -lh "$BIN"
sha256sum "$BIN"
