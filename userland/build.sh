#!/usr/bin/env bash
set -euo pipefail

BASE=/home/boxd/HakiOS-degas
WORK="$BASE/work/degas-userland-08i"
SRC="$WORK/src"
OBJ="$WORK/obj"
OUT="$WORK/out"
LOGS="$WORK/logs"

CC="$BASE/work/xnu-degas-01/deps/host/bin/xnu-clang"
OTOOL="$BASE/work/xnu-degas-01/deps/host/bin/otool"
NM="$BASE/work/xnu-degas-01/deps/host/bin/nm"
SDK="$BASE/work/xnu-sdk-01/iPhoneOS16.5.sdk"
PACSTRIP="$BASE/work/ios27-rootfs-01/hostbin/pacstrip"
LDID="$BASE/work/ios27-rootfs-01/hostbin/ldid"

mkdir -p "$OBJ" "$OUT" "$LOGS"

COMMON_FLAGS=(
    -arch arm64
    -Xclang -target-feature -Xclang +pauth
    -isysroot "$SDK"
    -O1
    -mios-version-min=16.0
    -Wall -Wextra
    -Wl,-fixup_chains
)

promote_and_pacstrip() {
    local raw="$1"
    local dst="$2"
    python3 - "$raw" << 'PYEOF'
import struct, sys
path = sys.argv[1]
with open(path, "r+b") as f:
    hdr = f.read(12)
    magic, cputype, cpusub = struct.unpack("<III", hdr)
    assert magic == 0xfeedfacf and cputype == 0x0100000c, f"Unexpected Mach-O header: {magic:#x} {cputype:#x}"
    f.seek(8)
    f.write(struct.pack("<I", 0x80000002))
PYEOF
    "$PACSTRIP" macho "$raw" "$dst"
    rm -f "$raw"
    "$LDID" -S "$dst"
}

echo "=== [1/4] Verifying intact libhakios-mad.dylib (69,392 B, 6400e5f4..., 0 PAC) ==="
MAD_SIZE=$(stat -c "%s" "$OUT/libhakios-mad.dylib")
MAD_SHA=$(sha256sum "$OUT/libhakios-mad.dylib" | awk '{print $1}')
if [ "$MAD_SIZE" != "69392" ] || [ "$MAD_SHA" != "6400e5f4a05384bc602a75afeb96de22779c7937eb9a3137bc5a3f7ab3c807d6" ]; then
    echo "ERROR: libhakios-mad.dylib mismatch: size=$MAD_SIZE sha=$MAD_SHA" >&2
    exit 1
fi

echo "=== [2/4] Building expanded 5-daemon libhakios-quiesce.dylib ==="
XNU_WARNINGS=1 "$CC" "${COMMON_FLAGS[@]}" \
    -dynamiclib \
    -install_name /hakios/lib/libhakios-quiesce.dylib \
    -lSystem \
    -o "$OBJ/libhakios-quiesce.dylib.raw" \
    "$SRC/inject_quiesce.c"

promote_and_pacstrip "$OBJ/libhakios-quiesce.dylib.raw" "$OUT/libhakios-quiesce.dylib"

echo "=== [3/4] Building & roundtrip-verifying D93 1206x2622 @3x identity.bin ==="
"$WORK/build_identity_d93.py"
"$WORK/verify_identity.py" > "$LOGS/verify_identity.log"

for name in libhakios-mad.dylib libhakios-quiesce.dylib; do
    f="$OUT/$name"
    echo ""
    echo "============================================================"
    echo "VERIFICATION: $f"
    echo "============================================================"
    ls -la "$f"
    stat -c "size=%s bytes" "$f"
    sha256sum "$f"
    file "$f"
    echo "--- otool -hv ---"
    "$OTOOL" -hv "$f"
    echo "--- otool -L ---"
    "$OTOOL" -L "$f"
    echo "--- LC_CODE_SIGNATURE check ---"
    "$OTOOL" -l "$f" | grep -A 4 "LC_CODE_SIGNATURE"
    echo "--- nm -gU (exported defined symbols) ---"
    "$NM" -gU "$f" || true
    echo "--- nm -m (two-level binding audit; verify 0 dynamically looked up) ---"
    "$NM" -m "$f"
    if "$NM" -m "$f" | grep -q "dynamically looked up"; then
        echo "ERROR: unbound dynamically looked up symbol in $f" >&2
        exit 1
    fi
    echo "--- pacstrip census ---"
    "$PACSTRIP" census "$f" | tee "$LOGS/${name}.pacstrip-census.txt"
    grep -q "^           0  total$" "$LOGS/${name}.pacstrip-census.txt"
done

echo ""
echo "=== [4/4] Building & running host ASan+UBSan+LSan unit test (test_mad_quiesce) ==="
HOST_CC=$(command -v clang || command -v gcc)
echo "Host compiler: $HOST_CC"
"$HOST_CC" -fsanitize=address,undefined,leak -fno-omit-frame-pointer -O1 -g -Wall -Wextra \
    -I"$WORK" "$WORK/test_mad_quiesce.c" -o "$OUT/test_mad_quiesce"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
    "$OUT/test_mad_quiesce" | tee "$LOGS/test_mad_quiesce.log"

INJ_SIZE=$(stat -c "%s" "$OUT/inject.conf.preview")
echo "inject.conf.preview size: $INJ_SIZE bytes (limit < 2000 B)"
if [ "$INJ_SIZE" -ge 2000 ]; then
    echo "ERROR: inject.conf.preview >= 2000 bytes ($INJ_SIZE)" >&2
    exit 1
fi

sha256sum \
    "$OUT/identity-d93-1206x2622-3x.bin" \
    "$OUT/libhakios-mad.dylib" \
    "$OUT/libhakios-quiesce.dylib" \
    > "$OUT/SHA256SUMS"

echo ""
echo "=== FINAL SHA256SUMS ==="
cat "$OUT/SHA256SUMS"
