#!/usr/bin/env bash
set -euo pipefail

BASE=/home/boxd/HakiOS-degas
WORK="$BASE/work/degas-mali-metal-10c"
SRC="$WORK/src"
OBJ="$WORK/obj"
OUT="$WORK/out"
BUNDLE="$OUT/HakiosMetal.bundle"
BIN="$BUNDLE/HakiosMetal"

CC="$BASE/work/xnu-degas-01/deps/host/bin/xnu-clang"
CXX="$BASE/work/xnu-degas-01/deps/host/bin/xnu-clang++"
OTOOL="$BASE/work/xnu-degas-01/deps/host/bin/otool"
NM="$BASE/work/xnu-degas-01/deps/host/bin/nm"
SDK="$BASE/work/xnu-sdk-01/iPhoneOS16.5.sdk"
PACSTRIP="$BASE/work/ios27-rootfs-01/hostbin/pacstrip"
LDID="$BASE/work/ios27-rootfs-01/hostbin/ldid"

if [ -f "$BASE/work/degas-mali-mesa-10c/out-darwin-v11/libhakiosair.dylib" ] && [ -f "$BASE/work/degas-mali-mesa-10c/exported-symbols.txt" ]; then
    AIR_DYLIB="$BASE/work/degas-mali-mesa-10c/out-darwin-v11/libhakiosair.dylib"
    EXPORTED="$BASE/work/degas-mali-mesa-10c/exported-symbols.txt"
elif [ -f "$BASE/work/degas-mali-mesa-07/out-darwin-v11/libhakiosair.dylib" ] && [ -f "$BASE/work/degas-mali-mesa-07/exported-symbols.txt" ]; then
    AIR_DYLIB="$BASE/work/degas-mali-mesa-07/out-darwin-v11/libhakiosair.dylib"
    EXPORTED="$BASE/work/degas-mali-mesa-07/exported-symbols.txt"
elif [ -f "$BASE/work/degas-mali-mesa-06/out-darwin-v11/libhakiosair.dylib" ] && [ -f "$BASE/work/degas-mali-mesa-06/exported-symbols.txt" ]; then
    AIR_DYLIB="$BASE/work/degas-mali-mesa-06/out-darwin-v11/libhakiosair.dylib"
    EXPORTED="$BASE/work/degas-mali-mesa-06/exported-symbols.txt"
else
    AIR_DYLIB="$BASE/work/degas-mali-mesa-05/out-darwin-v11/libhakiosair.dylib"
    EXPORTED="$BASE/work/degas-mali-mesa-05/exported-symbols.txt"
fi
echo "Using AIR_DYLIB=$AIR_DYLIB"

COMMON_FLAGS=(
    -arch arm64
    -Xclang -target-feature -Xclang +pauth
    -isysroot "$SDK"
    -D_DARWIN_C_SOURCE
    -mios-version-min=16.0
)

rm -rf "$OBJ"
mkdir -p "$OBJ/metal" "$BUNDLE"

CPP_UNITS=(
    air buffer log texture blit draw command recipes import perf plib
    shape argenc run worker surfaces render compute cmdbuf pipeline drawable
)

echo "=== Compiling ${#CPP_UNITS[@]} C++ core units ==="
OBJS=()
for f in "${CPP_UNITS[@]}"; do
    EXTRA_W=(-Wall -Wextra -Wno-four-char-constants)
    "$CXX" "${COMMON_FLAGS[@]}" "${EXTRA_W[@]}" -Os -std=c++20 -fno-exceptions -fno-rtti -fuse-cxa-atexit \
        -I"$SRC" -c "$SRC/metal/$f.cpp" -o "$OBJ/metal/$f.o"
    OBJS+=("$OBJ/metal/$f.o")
done

echo "=== Compiling hakiosmetal.m ==="
"$CC" "${COMMON_FLAGS[@]}" -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations -Wno-four-char-constants -Os -I"$SRC" -c "$SRC/hakiosmetal.m" -o "$OBJ/hakiosmetal.o"

echo "=== Linking HakiosMetal Mach-O bundle against libhakiosair.dylib ==="
"$CC" "${COMMON_FLAGS[@]}" -Os -bundle -Wl,-fixup_chains \
    -framework CoreFoundation \
    -framework Foundation \
    -framework IOKit \
    -framework IOSurface \
    -framework Metal \
    -lobjc -lc++ \
    -o "$BIN.raw" \
    "$OBJ/hakiosmetal.o" "${OBJS[@]}" "$AIR_DYLIB"

echo "=== Promoting Mach-O header to arm64e (PAC00, 0x80000002) ==="
python3 - "$BIN.raw" << 'PYEOF'
import struct, sys
path = sys.argv[1]
with open(path, "r+b") as f:
    hdr = f.read(12)
    magic, cputype, cpusub = struct.unpack("<III", hdr)
    assert magic == 0xfeedfacf and cputype == 0x0100000c, f"Unexpected header: {magic:#x} {cputype:#x}"
    f.seek(8)
    f.write(struct.pack("<I", 0x80000002))
PYEOF

echo "=== Running pacstrip macho + census ==="
"$PACSTRIP" macho "$BIN.raw" "$BIN"
rm -f "$BIN.raw"
"$PACSTRIP" census "$BIN"

echo "=== Signing with ldid -S ==="
"$LDID" -S "$BIN"

echo "=== Writing Info.plist ==="
cat > "$BUNDLE/Info.plist" << 'PLISTEOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key>
	<string>com.hakios.metal.mali</string>
	<key>CFBundleName</key>
	<string>HakiosMetal</string>
	<key>CFBundleExecutable</key>
	<string>HakiosMetal</string>
	<key>CFBundlePackageType</key>
	<string>BNDL</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleVersion</key>
	<string>1</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>iPhoneOS</string>
	</array>
	<key>NSPrincipalClass</key>
	<string>HakiosMetalDevice</string>
	<key>MetalPluginClassName</key>
	<string>HakiosMetalDevice</string>
</dict>
</plist>
PLISTEOF

echo "=== Verifying Info.plist XML validity ==="
python3 -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); print("Info.plist OK:", d["CFBundleIdentifier"], d["CFBundleExecutable"], d["MetalPluginClassName"])' "$BUNDLE/Info.plist"

echo "=== Mirroring bundle to $WORK/HakiosMetal.bundle ==="
rm -rf "$WORK/HakiosMetal.bundle"
cp -a "$BUNDLE" "$WORK/HakiosMetal.bundle"

echo "=== Verification: file & otool -hv ==="
file "$BIN"
"$OTOOL" -hv "$BIN"

echo "=== Verification: otool -L ==="
"$OTOOL" -L "$BIN"

echo "=== Verification: 100% link-time _rwa_* symbol resolution ==="
"$NM" -u "$BIN" | grep "^_rwa_" | sort -u > "$WORK/out/hakiosmetal-undef-rwa.txt"
awk '{print $3}' "$EXPORTED" | sort -u > "$WORK/out/libhakiosair-exported-rwa.txt"
UNDEF_CNT=$(wc -l < "$WORK/out/hakiosmetal-undef-rwa.txt")
MISSING=$(comm -23 "$WORK/out/hakiosmetal-undef-rwa.txt" "$WORK/out/libhakiosair-exported-rwa.txt" || true)
echo "Undefined link-time _rwa_* symbols in HakiosMetal: $UNDEF_CNT"
if [ -n "$MISSING" ]; then
    echo "ERROR: Unresolved _rwa_* symbols:"
    echo "$MISSING"
    exit 1
fi
echo "OK: 0 unresolved link-time _rwa_* symbols ($UNDEF_CNT/$UNDEF_CNT resolved in libhakiosair.dylib)"

echo "=== Verification: dlsym-loaded Run 8G _rwa_* symbols ==="
strings "$BIN" | grep -E "^rwa_(texture_view|render_clear_mrt|dispatch_threadgroup)$" | sort -u | tee "$WORK/out/hakiosmetal-dlsym-rwa.txt"

echo "=== Verification: SHA-256 & Size ==="
ls -lh "$BIN" "$BUNDLE/Info.plist" "$WORK/HakiosMetal.bundle/HakiosMetal"
sha256sum "$BIN" "$BUNDLE/Info.plist" "$WORK/HakiosMetal.bundle/HakiosMetal" "$WORK/HakiosMetal.bundle/Info.plist"
