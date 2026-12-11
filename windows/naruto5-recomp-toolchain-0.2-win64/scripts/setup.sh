#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EMSDK="${EMSDK:-$ROOT/tools/emsdk}"
EMSDK_VERSION="6.0.11"
web=1
[ "${1:-}" = "--native-only" ] && web=0

if [ "$web" = 1 ] && [ ! -f "$EMSDK/emsdk_env.sh" ]; then
  echo "== installing the Emscripten SDK $EMSDK_VERSION into $EMSDK"
  mkdir -p "$(dirname "$EMSDK")"
  git clone https://github.com/emscripten-core/emsdk.git "$EMSDK"
  "$EMSDK/emsdk" install "$EMSDK_VERSION"
  "$EMSDK/emsdk" activate "$EMSDK_VERSION"
fi

# Self-contained packages ship wgpu-native under toolchain/; only fetch it
# when the tree really has neither copy (avoids a network dependency).
if [ ! -f "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a" ] && \
   [ ! -f "$ROOT/toolchain/wgpu-native/lib/libwgpu_native.a" ]; then
  echo "== fetching wgpu-native for the native runner"
  "$ROOT/scripts/fetch_wgpu.sh"
fi

. "$ROOT/scripts/cxx.sh"
extra=()
[ -f "$ROOT/toolchain/wgpu-native/lib/libwgpu_native.a" ] && extra+=(-DPS2_WGPU_DIR="$ROOT/toolchain/wgpu-native")
cmake -S "$ROOT" -B "$ROOT/build/tools" -G Ninja -DCMAKE_BUILD_TYPE=Release "${extra[@]}" "${cxx_flags[@]}" > /dev/null
ninja -C "$ROOT/build/tools" eerecomp vurecomp
echo "== ready"
