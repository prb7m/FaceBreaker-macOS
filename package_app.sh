#!/bin/bash
# Package FaceBreaker.app from an existing build.
# Usage: ./package_app.sh [game-folder] [app-destination]
# Defaults: ~/Games/facebreaker-recomp -> ~/Applications/FaceBreaker.app
set -euo pipefail
DEST="${1:-$HOME/Games/facebreaker-recomp}"
APP="${2:-$HOME/Applications/FaceBreaker.app}"
BUILD="$DEST"  # binary + dylibs live in game folder root

[ -x "$BUILD/facebreaker" ] || { echo "No binary at $BUILD/facebreaker"; exit 1; }
# Launcher name must differ from binary even case-insensitively (APFS).
LAUNCHER="run-app"
[ "$(printf %s "$LAUNCHER" | tr A-Z a-z)" != "facebreaker" ] || exit 1
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$DEST/cache" "$DEST/userdata"

cp "$BUILD/facebreaker" "$APP/Contents/MacOS/facebreaker"
cp "$BUILD/librexruntime.dylib" "$APP/Contents/MacOS/"
cp "$BUILD/librexgpu-xenos.dylib" "$APP/Contents/MacOS/"
chmod +x "$APP/Contents/MacOS/facebreaker"

# Assets stay in the game folder; app references them by symlink + absolute roots.
ln -sfn "$DEST/assets" "$APP/Contents/Resources/assets"

# Original placeholder icon (generated, no copyrighted art): red glove-ish
# rounded square with "FB" — replace Contents/Resources/AppIcon.icns to taste.
if command -v python3 >/dev/null && command -v iconutil >/dev/null; then
python3 - "$APP" <<'PY'
import struct, subprocess, sys, zlib, os, shutil
app = sys.argv[1]
def png(size):
    rows = b""
    for y in range(size):
        row = b"\x00"
        for x in range(size):
            # dark background, red circle centre, white core
            dx, dy = x - size/2, y - size/2
            d = (dx*dx + dy*dy) ** 0.5
            if d < size*0.18: r,g,b = 245,245,245
            elif d < size*0.36: r,g,b = 200,30,40
            else: r,g,b = 18,18,24
            row += bytes([r,g,b,255])
        rows += row
    def chunk(t, data):
        c = struct.pack(">I", len(data)) + t + data
        return c + struct.pack(">I", zlib.crc32(t + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
iconset = "/tmp/FaceBreaker.iconset"
shutil.rmtree(iconset, ignore_errors=True); os.makedirs(iconset)
for s in (16,32,64,128,256,512,1024):
    open(f"{iconset}/icon_{s}x{s}.png","wb").write(png(s))
subprocess.run(["iconutil","-c","icns",iconset,"-o",
                f"{app}/Contents/Resources/AppIcon.icns"], check=False)
PY
fi

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>FaceBreaker</string>
  <key>CFBundleDisplayName</key><string>FaceBreaker</string>
  <key>CFBundleIdentifier</key><string>local.prb7m.facebreaker</string>
  <key>CFBundleVersion</key><string>1.0</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleExecutable</key><string>run-app</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>LSMinimumSystemVersion</key><string>13.3</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  <key>LSSupportsGameMode</key><true/>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST

# Launcher resolves binary relative to itself: app can be moved anywhere.
cat > "$APP/Contents/MacOS/$LAUNCHER" <<EOS
#!/bin/bash
cd "$DEST"
export FB_VP6_BRIDGE=0
exec "\$(dirname "\$0")/facebreaker" \\
  --game_data_root="$DEST/assets" \\
  --cache_root="$DEST/cache" \\
  --user_data_root="$DEST/userdata" \\
  --metal_texture_watches=false
EOS
chmod +x "$APP/Contents/MacOS/$LAUNCHER"
codesign --force --deep --sign - "$APP" 2>/dev/null || true
echo "Created $APP — double-click to play."
