#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
TIZEN_VERSION=${WMP_TIZEN_VERSION:-5.5}
case "$TIZEN_VERSION" in
  5.0|5.5) ;;
  *) echo "WMP_TIZEN_VERSION must be 5.0 or 5.5." >&2; exit 2 ;;
esac
command -v node >/dev/null
command -v cc >/dev/null
command -v readelf >/dev/null
if [[ "$TIZEN_VERSION" == 5.5 ]]; then
  test -x /home/tizen/tizen-studio/tools/ide/bin/tizen
fi
: "${RUNNER_TEMP:?set RUNNER_TEMP to a build scratch directory}"
mkdir -p "$RUNNER_TEMP"
echo "== WMP tests (shared Tizen build image)"
node tests/wmp_transport_test.js
cc -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -Imoonlight-common-c/src -Iwmp/engine/mlclient -Iwmp/service/src -Iopus/include \
  wmp/tests/wmp_audio_passthrough_test.c -o "$RUNNER_TEMP/wmp-audio-passthrough-test"
"$RUNNER_TEMP/wmp-audio-passthrough-test"
bash wmp/tests/wmp_esplus_abi_test.sh
export MLT="$ROOT"
export BPD="${WMP_BACKPORT_DEPS:-/opt/wmp-backport-deps}"
if [[ "$TIZEN_VERSION" == 5.0 ]]; then
  # Keep the legacy engine, its SDK and its FFmpeg objects separate from
  # the default build's shared caches and managed tizen80 host.
  BUILD_DIR="$(realpath -m "$RUNNER_TEMP/wmp-native-5.0")"
  export WMP_DEPS="${WMP_TIZEN50_DEPS:-$BUILD_DIR/tizen-deps}"
  export FFMPEG_ARM_WORK_DIR="$BUILD_DIR/ffmpeg-arm-build"
  export FFMPEG_ARM_PREFIX="$BUILD_DIR/ffmpeg-arm-install"
else
  BUILD_DIR="$ROOT"
  export WMP_DEPS="${WMP_DEPS:-/opt/wmp-tizen-deps}"
  export FFMPEG_ARM_PREFIX="$ROOT/ffmpeg-arm-install"
fi
export DEPS="$WMP_DEPS"
export DEPSBUILD="$BUILD_DIR/deps-build"
export ENGINE_OUT="$BUILD_DIR/engine-build"
export SYSROOT="$DEPS/sysroot"
for path in "$MLT" "$DEPS" "$BPD" "$BUILD_DIR"; do
  if [[ "$path" != /* || "$path" == *[[:space:]]* ]]; then
    echo "Native build paths must be absolute and space-free: $path" >&2
    exit 2
  fi
done
if [[ "$TIZEN_VERSION" == 5.0 ]]; then
  WMP_TIZEN_VERSION=5.0 bash wmp/engine/build/fetch-tizen-sources.sh "$DEPS"
fi
if [[ -e "$DEPS/tizen-version" && "$(cat "$DEPS/tizen-version")" != "$TIZEN_VERSION" ]]; then
  echo "Tizen SDK version mismatch at $DEPS." >&2
  exit 2
fi
echo "== Use the Tizen $TIZEN_VERSION ARM sysroot and GCC 6.2"
test -s "$DEPS/sysroot/usr/include/stdio.h"
test -x "$DEPS/toolchain/data/tools/arm-linux-gnueabi-gcc-6.2/bin/arm-linux-gnueabi-gcc"
echo "== Normalize the GCC 6.2 toolchain paths expected by the WMP build scripts"
tool_root="$DEPS/toolchain"
gcc="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-gcc' -perm -u+x -print -quit)"
gxx="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-g++' -perm -u+x -print -quit)"
objdump="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-objdump' -perm -u+x -print -quit)"
ar="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-ar' -perm -u+x -print -quit)"
nm="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-nm' -perm -u+x -print -quit)"
ranlib="$(find "$tool_root" -type f -name 'arm-linux-gnueabi-ranlib' -perm -u+x -print -quit)"
if [[ -z "$gcc" || -z "$gxx" || -z "$objdump" || -z "$ar" || -z "$nm" || -z "$ranlib" ]]; then
  echo "The downloaded Tizen toolchain is missing GCC/binutils executables." >&2
  find "$tool_root" -maxdepth 7 -type f | head -200
  exit 1
fi
expected="$tool_root/data/tools/arm-linux-gnueabi-gcc-6.2/bin"
mkdir -p "$expected"
if [[ ! -x "$expected/arm-linux-gnueabi-gcc" ]]; then ln -sfn "$gcc" "$expected/arm-linux-gnueabi-gcc"; fi
if [[ ! -x "$expected/arm-linux-gnueabi-g++" ]]; then ln -sfn "$gxx" "$expected/arm-linux-gnueabi-g++"; fi
if [[ ! -x "$expected/arm-linux-gnueabi-objdump" ]]; then ln -sfn "$objdump" "$expected/arm-linux-gnueabi-objdump"; fi
if [[ ! -x "$expected/arm-linux-gnueabi-ar" ]]; then ln -sfn "$ar" "$expected/arm-linux-gnueabi-ar"; fi
if [[ ! -x "$expected/arm-linux-gnueabi-nm" ]]; then ln -sfn "$nm" "$expected/arm-linux-gnueabi-nm"; fi
if [[ ! -x "$expected/arm-linux-gnueabi-ranlib" ]]; then ln -sfn "$ranlib" "$expected/arm-linux-gnueabi-ranlib"; fi
"$expected/arm-linux-gnueabi-gcc" --version
"$expected/arm-linux-gnueabi-objdump" --version | head -1
echo "== Build FFmpeg 9.0.2 for the native ARM32 ESPlus engine"
bash scripts/build-ffmpeg-arm.sh
echo "== Verify prebuilt static ARM crypto dependencies from the image"
test -s "$BPD/arm-static/lib/libcrypto.a"
test -s "$BPD/arm-static/lib/libssl.a"
test -s "$BPD/arm-static/lib/libcurl.a"
grep -q 'OPENSSL_VERSION_NUMBER.*0x101010' "$BPD/arm-static/include/openssl/opensslv.h"
grep -Eiq 'LIBCURL_VERSION_NUM[[:space:]]+0x073b00' "$BPD/arm-static/include/curl/curlver.h"
echo "== Build Moonlight core and GameStream against prebuilt static crypto dependencies"
OUT="$DEPSBUILD" bash wmp/engine/build/build-deps-lib.sh
echo "== Build ARM libmlengine.so"
OUT="$ENGINE_OUT" BUILD_VARIANT=release bash wmp/engine/mlclient/build-engine-so.sh
echo "== Verify ARM ELF files and runtime metadata"
REPORT="$BUILD_DIR/build-report"
mkdir -p "$REPORT"
readelf -h "$ENGINE_OUT/libmlengine.so" > "$REPORT/libmlengine-elf-header.txt"
readelf -d "$ENGINE_OUT/libmlengine.so" > "$REPORT/libmlengine-dynamic.txt"
file "$ENGINE_OUT/libmlengine.so" | tee "$REPORT/file.txt"
grep -q 'Machine:.*ARM' "$REPORT/libmlengine-elf-header.txt"
if grep -q 'NEEDED.*libesplusplayer' "$REPORT/libmlengine-dynamic.txt"; then
  echo "libmlengine.so must load ESPlus from TV firmware, not DT_NEEDED." >&2
  exit 1
fi
if [[ "$TIZEN_VERSION" == 5.0 ]]; then
  python3 wmp/engine/build/audit-elf-dependencies.py \
    --root "$ENGINE_OUT/libmlengine.so" \
    --search-dir "$SYSROOT/lib" --search-dir "$SYSROOT/usr/lib" \
    --verify-root-symbols --output "$REPORT/libmlengine-sdk-audit.txt"
  echo "Tizen 5.0 ARM engine verified at $ENGINE_OUT/libmlengine.so"
  exit 0
fi
mkdir -p "$ROOT/wmp/dotnet-host/lib"
cp "$ENGINE_OUT/libmlengine.so" "$ROOT/wmp/dotnet-host/lib/libmlengine.so"
echo "== Compile the managed WMP .NET host for the pinned tizen80 target"
dotnet build "$ROOT/wmp/dotnet-host/MoonlightHost.csproj" --configuration Release --verbosity minimal
test -s "$ROOT/wmp/dotnet-host/bin/Release/tizen80/MoonlightHost.dll"
echo "WMP ARM engine and .NET host verified. The C ESPlus adapter sources are linked into libmlengine.so; no C ServiceApp is built."
