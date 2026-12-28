<p align="center">
  <img alt="macOS" src="https://img.shields.io/badge/macOS-13.3%2B-black">
  <img alt="Apple Silicon" src="https://img.shields.io/badge/Apple%20Silicon-M1%2B-blue">
  <img alt="60 fps" src="https://img.shields.io/badge/60%20fps-Metal-red">
  <img alt="Bring your own ISO" src="https://img.shields.io/badge/bring%20your%20own-ISO-grey">
</p>

# FaceBreaker on macOS

Play **FaceBreaker** (Xbox 360) natively on an Apple Silicon Mac — no
emulator, no CrossOver, **60 fps** in fights with clean audio.

This is a from-scratch static recompilation built with
[ReXGlue](https://github.com/rexglue/rexglue-sdk) and the native Metal
backend from the [Midnight Club: Los Angeles macOS port](https://github.com/m0d16l14n1/mcla-recomp),
using **your own Xbox 360 disc image**.

> This repo contains **no game files**. You need your own Xbox 360 disc
> of FaceBreaker, ripped to an `.iso`. Please don't ask for or share
> disc images.

## Requirements

- Apple Silicon Mac (M1 or newer), macOS 13.3 or newer
- Xcode Command Line Tools (`xcode-select --install`)
- [Homebrew](https://brew.sh)
- Your FaceBreaker **Xbox 360** disc image (`.iso`; title ID
  `45410861`, media ID `3279F64C`, about 3 GB extracted)
- Free disk space: aim for **15 GB** during the build

## Install

```bash
git clone https://github.com/prb7m/FaceBreaker-macOS.git
cd FaceBreaker-macOS
./install.sh ~/Downloads/your-facebreaker.iso
open ~/Applications/FaceBreaker.app
```

## What the installer does

1. Builds the patched ReXGlue SDK with the native Metal backend
   (the Vulkan/MoltenVK path runs fights at ~9 fps; Metal runs 60 fps).
2. Applies the audio fixes (below) and rebuilds the SDK runtime.
3. Extracts your ISO and recompiles the game code locally.
4. Adds the functions the older codegen misses (`config/extra.toml`),
   Xbox camera stubs, a `cache:` drive mount, and Metal backend
   selection (`src/`).
5. Writes `run.sh` with the character-select portrait fix baked in
   (`--metal_texture_watches=false`), and packages
   `~/Applications/FaceBreaker.app` (Game Mode enabled; move it
   anywhere, e.g. `/Applications/Games/`).

Everything lives in **one folder**, `~/Games/facebreaker-recomp/`:

```
facebreaker-recomp/
  assets/      extracted game files (from your ISO)
  facebreaker  game binary
  librexruntime.dylib, librexgpu-xenos.dylib
  cache/  userdata/   saves and cache
  src/  config/       recomp sources and config
  run.sh
```

The SDK is built in a temporary directory and deleted afterwards —
no extra folders are left behind.

## Fixes included

- **Audio**: guest render callbacks are spaced to realtime (4700 µs)
  with a capped credit bank — without this, EA's streaming voices
  starve and music/voices crackle with silence gaps. Plus XMA
  split-frame handling and output boundary smoothing. Result: clean
  audio throughout.
- **Character select**: `--metal_texture_watches=false` stops wrong
  portraits/logos appearing when scrolling boxers.
- **Cache drive**: FaceBreaker expects a `cache:` mount; the app
  provides one backed by the game folder.

## Known issues

- **Green pixelation in FMV videos.** The recompiled VP6 decoder
  corrupts chroma in pre-rendered video. There are only a handful of
  FMVs in the game — the EA Sports Freestyle intro and the Brawl For
  All intro — and gameplay is unaffected. A host-ffmpeg bridge is
  the known route to fix this (as in the NHL Legacy recomp) but is
  not included in this build.
- **Created boxers don't render correctly.** This also happens in
  Xenia and RPCS3; it is not specific to this port.
- One mid-match crash and one loading-screen hang were seen during
  testing; neither reproduced reliably.

## Credits

- Recompilation and macOS packaging prepared by Muse (Meta AI),
  tested end-to-end by prb7m on an M1 MacBook Air.
- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) and the
  [Midnight Club macOS Metal backend](https://github.com/m0d16l14n1/mcla-recomp).
- Audio work builds on fixes from the Skate 3 and Broken Bond
  recomps.

FaceBreaker is a trademark of Electronic Arts. This project is not
affiliated with or endorsed by EA or Microsoft.
