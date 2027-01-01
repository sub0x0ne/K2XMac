#!/usr/bin/env bash
set -euo pipefail

# Packages a self-contained K2XMac.app bundle and release zip for Apple Silicon (arm64).
# Usage: tools/macos/package_app.sh [build_dir] [out_dir] [version]

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${1:-$ROOT/build/gpu-arm64}"
OUT_DIR="${2:-$ROOT/build/dist}"
VERSION="${3:-1.4.2}"

EXE="$BUILD_DIR/kz_headless"
PPURECOMP="$BUILD_DIR/ppurecomp"
MOLTENVK="${KZ_MOLTENVK_DYLIB:-$ROOT/build/mvk/lib/libMoltenVK.dylib}"
ICON_PNG="$ROOT/runtime/res/k2xmac_1024.png"

for req in "$EXE" "$PPURECOMP" "$MOLTENVK" "$ICON_PNG"; do
  if [[ ! -f "$req" ]]; then
    echo "error: required file not found: $req" >&2
    exit 1
  fi
done

APP="$OUT_DIR/K2XMac.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks" "$APP/Contents/Resources"

cp "$EXE" "$APP/Contents/MacOS/K2XMac"
cp "$PPURECOMP" "$APP/Contents/MacOS/ppurecomp"
chmod +x "$APP/Contents/MacOS/K2XMac" "$APP/Contents/MacOS/ppurecomp"
cp "$MOLTENVK" "$APP/Contents/Frameworks/libMoltenVK.dylib"

# Bundle open-source SDK resources so K2XMac.app can automatically compile
# libkz_module.dylib and precompile Metal shaders on first launch (no game assets included).
SDK="$APP/Contents/Resources/sdk"
mkdir -p "$SDK/include/kz" "$SDK/simde" "$SDK/tools/ppurecomp" "$SDK/tools/spurecomp" "$SDK/tools/shaders" "$SDK/tools/psarc" "$SDK/tools/versions"
cp "$ROOT/runtime/include/kz/"*.h "$SDK/include/kz/"
SIMDE_SRC="${KZ_SIMDE_DIR:-$ROOT/build/simde}"
if [[ ! -d "$SIMDE_SRC/simde" ]]; then
  SIMDE_SRC="$BUILD_DIR/_deps/simde-src"
fi
if [[ ! -d "$SIMDE_SRC/simde" ]]; then
  echo "error: SIMDe headers not found (set KZ_SIMDE_DIR)" >&2
  exit 1
fi
cp -R "$SIMDE_SRC/simde" "$SDK/simde/"
cp "$ROOT/runtime/game/game_module.cpp" "$SDK/game_module.cpp"
cp "$ROOT/runtime/game/shaders/pipelines.k2x" "$SDK/pipelines.k2x"
cp "$ROOT/tools/ppurecomp/hooks_mac.txt" "$SDK/tools/ppurecomp/hooks_mac.txt"
cp "$ROOT/tools/spurecomp/"*.py "$SDK/tools/spurecomp/"
cp "$ROOT/tools/shaders/"*.py "$SDK/tools/shaders/"
cp "$ROOT/tools/psarc/psarc.py" "$SDK/tools/psarc/psarc.py"
cp "$ROOT/tools/versions/pspatch.py" "$SDK/tools/versions/pspatch.py"

# Relocate RPATHs and libMoltenVK install name so K2XMac loads the bundled dylib from anywhere on disk.
chmod u+w "$APP/Contents/Frameworks/libMoltenVK.dylib"
install_name_tool -id "@rpath/libMoltenVK.dylib" "$APP/Contents/Frameworks/libMoltenVK.dylib"
MVK_REF="$(otool -L "$APP/Contents/MacOS/K2XMac" | awk '/libMoltenVK\.dylib/{print $1; exit}')"
if [[ -n "$MVK_REF" && "$MVK_REF" != "@rpath/libMoltenVK.dylib" ]]; then
  install_name_tool -change "$MVK_REF" "@rpath/libMoltenVK.dylib" "$APP/Contents/MacOS/K2XMac"
fi
while IFS= read -r rpath; do
  [[ -n "$rpath" ]] && install_name_tool -delete_rpath "$rpath" "$APP/Contents/MacOS/K2XMac"
done < <(otool -l "$APP/Contents/MacOS/K2XMac" | awk '/LC_RPATH/{f=1} f && /path /{print $2; f=0}')
install_name_tool -add_rpath "@executable_path/../Frameworks" "$APP/Contents/MacOS/K2XMac"

# Build AppIcon.icns from the 1024x1024 PNG (pure PNG-in-ICNS chunks; no iconservices XPC needed).
ICON_TMP="$OUT_DIR/.icon_tmp"
rm -rf "$ICON_TMP"
mkdir -p "$ICON_TMP"
for sz in 16 32 64 128 256 512 1024; do
  sips -s format png -z "$sz" "$sz" "$ICON_PNG" --out "$ICON_TMP/${sz}.png" >/dev/null
done
python3 - "$ICON_TMP" "$APP/Contents/Resources/AppIcon.icns" <<'PY'
import os, struct, sys
src, dst = sys.argv[1], sys.argv[2]
entries = [
    (b'icp4', 16), (b'icp5', 32), (b'ic11', 32), (b'icp6', 64), (b'ic12', 64),
    (b'ic07', 128), (b'ic13', 256), (b'ic08', 256), (b'ic14', 512), (b'ic09', 512), (b'ic10', 1024),
]
chunks = []
for tag, sz in entries:
    data = open(os.path.join(src, f'{sz}.png'), 'rb').read()
    chunks.append(tag + struct.pack('>I', len(data) + 8) + data)
body = b''.join(chunks)
with open(dst, 'wb') as f:
    f.write(b'icns' + struct.pack('>I', len(body) + 8) + body)
PY
rm -rf "$ICON_TMP"

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleDisplayName</key>
  <string>Killzone 2 (K2XMac)</string>
  <key>CFBundleExecutable</key>
  <string>K2XMac</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundleIdentifier</key>
  <string>com.k2xmac.K2XMac</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>K2XMac</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>${VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${VERSION}</string>
  <key>GCSupportsControllerUserInteraction</key>
  <true/>
  <key>LSApplicationCategoryType</key>
  <string>public.app-category.games</string>
  <key>LSArchitecturePriority</key>
  <array>
    <string>arm64</string>
  </array>
  <key>LSMinimumSystemVersion</key>
  <string>14.0</string>
  <key>LSSupportsGameMode</key>
  <true/>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key>
  <false/>
</dict>
</plist>
EOF

# Ad-hoc sign nested binaries first, then the bundle.
codesign --force --sign - "$APP/Contents/Frameworks/libMoltenVK.dylib"
codesign --force --sign - "$APP/Contents/MacOS/ppurecomp"
codesign --force --sign - "$APP/Contents/MacOS/K2XMac"
codesign --force --deep --sign - "$APP"

# Verify zero non-system / build-machine library or RPATH leaks.
echo "=== Verifying K2XMac.app ==="
otool -L "$APP/Contents/MacOS/K2XMac"
otool -l "$APP/Contents/MacOS/K2XMac" | grep -A 2 LC_RPATH
if otool -L "$APP/Contents/MacOS/K2XMac" "$APP/Contents/Frameworks/libMoltenVK.dylib" | grep -E '/Users/|/opt/homebrew/|/usr/local/'; then
  echo "error: non-portable library path found!" >&2
  exit 1
fi
for bin in "$APP/Contents/MacOS/K2XMac" "$APP/Contents/MacOS/ppurecomp" "$APP/Contents/Frameworks/libMoltenVK.dylib"; do
  minos="$(otool -l "$bin" | awk '/LC_BUILD_VERSION/{f=1} f && /minos /{print $2; exit}')"
  echo "minos $(basename "$bin"): ${minos:-unknown}"
  if [[ -z "$minos" ]] || ! python3 -c "import sys; a=tuple(int(x) for x in sys.argv[1].split('.')); b=(14,0); sys.exit(0 if a <= b else 1)" "$minos"; then
    echo "error: $(basename "$bin") has minos=${minos:-unknown} > 14.0 (rebuild with CMAKE_OSX_DEPLOYMENT_TARGET=14.0)" >&2
    exit 1
  fi
done
codesign --verify --deep --strict "$APP"

ZIP="$OUT_DIR/K2XMac-${VERSION}-arm64.zip"
rm -f "$ZIP"
ditto -c -k --sequesterRsrc --keepParent "$APP" "$ZIP"
ls -lh "$ZIP"
echo "Packaged: $APP"
echo "Archive:  $ZIP"
