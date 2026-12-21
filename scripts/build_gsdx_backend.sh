#!/usr/bin/env bash
# Builds the GSdx (PCSX2) hardware backend and installs it next to ps2run.
#
# The backend is a separate GPL-3.0 program (third_party/pcsx2 + the patch in
# patches/pcsx2-gsdx-backend.patch). It is not linked into the MIT recomp: the
# two processes talk over the pipe protocol in runtime/src/gs/gsdx_ipc.cpp.
#
# Requirements: clang (GCC is not supported by PCSX2), cmake, ninja, and the
# development packages for plutovg/plutosvg/rapidyaml (or run
# scripts/build_gsdx_deps.sh once). Set PCSX2_PREFIX to a semicolon-separated
# CMAKE_PREFIX_PATH if they are not installed system-wide, e.g.:
#
#   PCSX2_PREFIX="/opt/plutovg;/opt/plutosvg;/opt/ryml;/opt/ecm" \
#     scripts/build_gsdx_backend.sh
#
# Output: build/native-naruto/gsdx/pcsx2-gsrunner + resources/.
set -euo pipefail
cd "$(dirname "$0")/.." || exit 1

ROOT=$PWD
SRC=$ROOT/third_party/pcsx2
BUILD=${PCSX2_BUILD_DIR:-$ROOT/build/pcsx2-gsdx}
OUT=$ROOT/build/native-naruto/gsdx
CC_BIN=${CLANG:-clang}
CXX_BIN=${CLANGXX:-clang++}

die() { echo "ERRO: $*" >&2; exit 1; }

[ -d "$SRC" ] || die "third_party/pcsx2 ausente (git submodule update --init)"
command -v cmake >/dev/null || die "cmake nao encontrado"
command -v ninja >/dev/null || die "ninja nao encontrado"
command -v "$CXX_BIN" >/dev/null || die "$CXX_BIN nao encontrado (PCSX2 exige Clang)"

# Apply the backend patch if this checkout does not have it yet.
if ! grep -q "PS2_GS_FRAME_FD" "$SRC/pcsx2-gsrunner/Main.cpp"; then
  echo "== aplicando patches/pcsx2-gsdx-backend.patch"
  git -C "$SRC" apply "$ROOT/patches/pcsx2-gsdx-backend.patch" \
    || die "nao foi possivel aplicar o patch do backend (a arvore ja foi modificada?)"
fi

# Follow-up D3D12 upload guards, for checkouts patched before the guard existed.
if ! grep -q "invalid update rect" "$SRC/pcsx2/GS/Renderers/DX12/GSTexture12.cpp"; then
  echo "== aplicando patches/pcsx2-d3d12-upscale-guard.patch"
  git -C "$SRC" apply "$ROOT/patches/pcsx2-d3d12-upscale-guard.patch" \
    || echo "AVISO: guard D3D12 nao aplicado (arvore antiga); o runtime usara Vulkan acima de 1080p" >&2
fi

# Linux GS runner parity with the ARMSX2 runner: generic -set overrides and
# the valid SPU2 output key (Backend=Null) so the GS side never opens audio.
if ! grep -q 'CHECK_ARG_PARAM("-set")' "$SRC/pcsx2-gsrunner/Main.cpp"; then
  echo "== aplicando patches/pcsx2-gsrunner-settings.patch"
  git -C "$SRC" apply "$ROOT/patches/pcsx2-gsrunner-settings.patch" \
    || die "nao foi possivel aplicar o patch de -set/Backend do GS runner"
fi

PREFIX_ARGS=()
if [ -z "${PCSX2_PREFIX:-}" ] && [ -d "$ROOT/build/deps" ]; then
  # Deps built locally by scripts/build_gsdx_deps.sh.
  PCSX2_PREFIX=$ROOT/build/deps
fi
if [ -n "${PCSX2_PREFIX:-}" ]; then
  PREFIX_ARGS+=("-DCMAKE_PREFIX_PATH=$PCSX2_PREFIX")
fi

echo "== configurando ($BUILD)"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$CC_BIN" -DCMAKE_CXX_COMPILER="$CXX_BIN" \
  -DENABLE_QT_UI=OFF -DENABLE_GSRUNNER=ON -DUSE_BACKTRACE=OFF \
  -DUSE_SYSTEM_LIBS=OFF \
  -DX11_API=${PCSX2_X11_API:-ON} -DWAYLAND_API=${PCSX2_WAYLAND_API:-OFF} \
  "${PREFIX_ARGS[@]}"

echo "== compilando pcsx2-gsrunner"
cmake --build "$BUILD" --target pcsx2-gsrunner -j "$(nproc)"

mkdir -p "$OUT"
cp "$BUILD/bin/pcsx2-gsrunner" "$OUT/"
RES_SRC=""
if [ -d "$BUILD/bin/resources" ] || [ -L "$BUILD/bin/resources" ]; then
  RES_SRC="$BUILD/bin/resources"
elif [ -d "$SRC/bin/resources" ]; then
  RES_SRC="$SRC/bin/resources"
fi
if [ -n "$RES_SRC" ]; then
  rm -rf "$OUT/resources"
  cp -RL "$RES_SRC" "$OUT/resources"
else
  echo "AVISO: resources/ nao encontrado na build; o backend procura em $OUT/resources"
fi
echo "== instalado: $OUT/pcsx2-gsrunner"
echo "   (GPL-3.0; o recomp usa o raster por software se este arquivo nao existir)"
