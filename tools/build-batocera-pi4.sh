#!/usr/bin/env bash
# Cross-builds RePiGgle2 for Batocera on a Raspberry Pi 4 (aarch64) and
# assembles the port package zip. Run on an x86-64 Ubuntu 24.04 host with the
# packages listed in port/batocera-pi4/README.md.
#
#   tools/build-batocera-pi4.sh [work-dir]     (default: ./build-pi4)
#
# Steps: fetch ReXGlue SDK at the pinned commit, apply
# sdk-patches/rexglue-sdk-<commit>.patch, build and install the SDK, build the
# game with the native renderer, then zip the package (no game data in it).
set -euo pipefail

SDK_COMMIT=f5337cdc947ff6d4c4196737e2c807a48f2a1fc2
SDK_URL=https://github.com/rexglue/rexglue-sdk.git

REPO="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mkdir -p "${1:-$REPO/build-pi4}" && cd "${1:-$REPO/build-pi4}" && pwd)"
TOOLCHAIN="$REPO/port/batocera-pi4/aarch64-pi4.cmake"
PATCH="$REPO/sdk-patches/rexglue-sdk-${SDK_COMMIT:0:8}.patch"
JOBS="${JOBS:-$(nproc)}"
# Ubuntu's arm64 Vulkan runtime has no libvulkan.so link; point at the .so.1.

# 1. SDK source at the pinned commit, patched.
if [ ! -f "$WORK/sdk/.repiggle2-patched" ]; then
  rm -rf "$WORK/sdk"
  git init -q "$WORK/sdk"
  git -C "$WORK/sdk" remote add origin "$SDK_URL"
  git -C "$WORK/sdk" fetch -q --depth 1 origin "$SDK_COMMIT"
  git -C "$WORK/sdk" checkout -q FETCH_HEAD
  git -C "$WORK/sdk" submodule update -q --init --recursive --depth 1
  git -C "$WORK/sdk" apply "$PATCH"
  touch "$WORK/sdk/.repiggle2-patched"
fi

# 2. SDK build and install.
cmake -S "$WORK/sdk" -B "$WORK/sdk-build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$WORK/sdk-install" \
  -DREXGLUE_USE_VULKAN=ON -DREXGLUE_USE_METAL=OFF -DREXGLUE_BUILD_TESTS=OFF \
  -DREXGLUE_ENABLE_FIDELITYFX=OFF -DREXGLUE_ENABLE_TRACY=OFF \
  -DREXGLUE_ENABLE_SANITIZERS=OFF -DREXGLUE_ENABLE_PERF_COUNTERS=ON
ninja -C "$WORK/sdk-build" -j "$JOBS" install

# 3. Game, with the native renderer.
cmake -S "$REPO/peggle2" -B "$WORK/game-build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$WORK/sdk-install" -DREPIGGLE2_NATIVE=ON \
  -DVulkan_LIBRARY="${VULKAN_LIBRARY:-/usr/lib/aarch64-linux-gnu/libvulkan.so.1}"
ninja -C "$WORK/game-build" -j "$JOBS" peggle2

# 4. Package.
SHA="$(git -C "$REPO" rev-parse --short HEAD)"
PKG="$WORK/pkg"
rm -rf "$PKG"
mkdir -p "$PKG/RePiGgle2/game"
printf '%s\n' "Put your own legally dumped Xbox 360 Peggle 2 (title 58411436) here:" \
  "an extracted folder with default.xex, a .iso, or the XBLA STFS file." \
  > "$PKG/RePiGgle2/game/PUT-GAME-HERE.txt"
cp "$REPO/port/batocera-pi4/RePiGgle2.sh" "$REPO/port/batocera-pi4/RePiGgle2.sh.keys" "$PKG/"
cp -r "$REPO/port/batocera-pi4/RePiGgle2/." "$PKG/RePiGgle2/"
cp "$WORK/game-build/peggle2" "$WORK/game-build/librexgpu-xenos.so" "$PKG/RePiGgle2/"
cp "$WORK/sdk-install/lib/librexruntime.so" "$PKG/RePiGgle2/"
llvm-strip-20 "$PKG/RePiGgle2/peggle2" "$PKG/RePiGgle2/librexgpu-xenos.so" \
  "$PKG/RePiGgle2/librexruntime.so"
chmod +x "$PKG/RePiGgle2.sh" "$PKG/RePiGgle2/peggle2"
echo "RePiGgle2 $SHA (aarch64, Raspberry Pi 4); ReXGlue SDK ${SDK_COMMIT:0:8} + sdk-patches" \
  > "$PKG/RePiGgle2/VERSION.txt"
ZIP="$WORK/RePiGgle2-Batocera-Pi4-aarch64-$SHA.zip"
rm -f "$ZIP"
(cd "$PKG" && zip -qr "$ZIP" RePiGgle2.sh RePiGgle2.sh.keys RePiGgle2)
echo "Package: $ZIP"
