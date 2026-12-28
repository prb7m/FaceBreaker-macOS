#!/bin/bash
# FaceBreaker native macOS (Apple Silicon) installer — bring your own ISO.
set -euo pipefail
ISO="${1:?Usage: ./install.sh /path/to/facebreaker.iso [game-folder]}"
DEST="${2:-$HOME/Games/facebreaker-recomp}"
HERE="$(cd "$(dirname "$0")" && pwd)"

[ "$(uname -m)" = "arm64" ] || { echo "Apple Silicon only"; exit 1; }
command -v brew >/dev/null || { echo "Install Homebrew first: https://brew.sh"; exit 1; }
brew install cmake ninja python >/dev/null

mkdir -p "$HOME/Games" "$DEST"
# Single-folder layout: everything game-related lives in $DEST.
# SDK/toolchain build happens in a temp dir and is removed afterwards.
BUILD_TMP="$(mktemp -d /tmp/facebreaker-build.XXXXXX)"
trap 'rm -rf "$BUILD_TMP"' EXIT
# 1. Patched ReXGlue SDK (Metal backend) via the Midnight Club macOS port.
git clone https://github.com/m0d16l14n1/mcla-recomp "$BUILD_TMP/mcla-recomp"
(cd "$BUILD_TMP/mcla-recomp" && bash scripts/make_mac.sh --config Release --no-install || true)
SDK="$BUILD_TMP/mcla-recomp/third_party/rexglue-sdk"

# 2. Audio fixes: callback spacing (4700us) + boundary smoothing + XMA fixes.
cp "$HERE/patches/audio_system.cpp" "$HERE/patches/xma_context.cpp" \
   "$HERE/patches/xma_decoder.cpp" "$HERE/patches/sdl_audio_driver.cpp" \
   "$SDK/src/audio/" 2>/dev/null || true
cp "$HERE/patches/sdl_audio_driver.h" "$SDK/include/rex/audio/sdl/" 2>/dev/null || true
cp "$HERE/patches/context.h" "$SDK/include/rex/audio/xma/" 2>/dev/null || true
# NOTE: the experimental VP6 bridge must NOT be present. If fbvp6 code was
# added to metal_draw.mm, remove it; the launcher also sets FB_VP6_BRIDGE=0.
(cd "$SDK" && cmake --build --preset mac-arm64-release -j8)

# 3. Extract ISO.
if [ ! -f "$DEST/assets/default.xex" ]; then
  if ! command -v extract-xiso >/dev/null; then
    git clone --depth 1 https://github.com/XboxDev/extract-xiso /tmp/extract-xiso
    cmake -S /tmp/extract-xiso -B /tmp/extract-xiso/build >/dev/null
    cmake --build /tmp/extract-xiso/build -j8 >/dev/null
    cp /tmp/extract-xiso/build/extract-xiso /opt/homebrew/bin/
  fi
  mkdir -p "$DEST/assets"
  extract-xiso -d "$DEST/assets" "$ISO"
  [ -d "$DEST/assets/facebreaker" ] && mv "$DEST/assets/facebreaker/"* "$DEST/assets/" && rmdir "$DEST/assets/facebreaker" || true
fi

# 4. Project scaffold.
cd "$DEST"
export PATH="$SDK/out/install/mac-arm64/bin:$PATH"
[ -f facebreaker_manifest.toml ] || rexglue init --project-name facebreaker --project-root . --xex-path assets/default.xex
mkdir -p src config cache userdata
cp "$HERE/src/facebreaker_app.h" "$HERE/src/stubs.cpp" src/
cp "$HERE/config/extra.toml" config/
python3 - <<'PY'
import re
m = open('facebreaker_manifest.toml').read()
m = m.replace('includes = []', 'includes = ["config/extra.toml"]')
open('facebreaker_manifest.toml','w').write(m)
c = open('CMakeLists.txt').read()
if 'src/stubs.cpp' not in c:
    c = c.replace('src/main.cpp', 'src/main.cpp\n  src/stubs.cpp')
    open('CMakeLists.txt','w').write(c)
PY

# 5. Codegen FIRST: CMake globs generated/*.cpp at configure time, so
# configuring before codegen links only main.cpp+stubs.cpp and fails
# with Undefined _PPCImageConfig.
rexglue codegen facebreaker_manifest.toml
# 6. Build.
cmake -S . --preset mac-arm64-release -DCMAKE_PREFIX_PATH="$SDK/out/install/mac-arm64"
cmake --build --preset mac-arm64-release -j8
# Copy final binary + dylibs into the single game folder root.
cp out/build/mac-arm64-release/facebreaker "$DEST/facebreaker"
cp "$SDK/out/mac-arm64/Release/librexruntime.dylib" "$DEST/"
cp "$SDK/out/install/mac-arm64/lib/librexgpu-xenos.dylib" "$DEST/"
chmod +x "$DEST/facebreaker"
rm -rf "$DEST/out" "$DEST/generated"

# 7. Launcher with portrait fix baked in, VP6 bridge disabled.
cat > "$DEST/run.sh" <<'EOS'
#!/bin/bash
cd "$(dirname "$0")"
FB_VP6_BRIDGE=0 ./facebreaker \
  --game_data_root=assets --cache_root=cache --user_data_root=userdata \
  --metal_texture_watches=false
EOS
chmod +x "$DEST/run.sh"
echo "Done. Play with: $DEST/run.sh"

# 8. Package FaceBreaker.app (Game Mode, flags baked in).
bash "$HERE/package_app.sh" "$DEST" "$HOME/Applications/FaceBreaker.app"
echo "Play: open ~/Applications/FaceBreaker.app"
