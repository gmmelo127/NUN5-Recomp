#!/usr/bin/env bash
# Builds the small third-party libraries that PCSX2's CMake requires but that
# are usually not packaged by Linux distributions: plutovg, plutosvg and
# rapidyaml (ryml). They are installed into build/deps, which
# scripts/build_gsdx_backend.sh picks up automatically.
#
# Only needed once (or after cleaning build/deps). Requires git, cmake, ninja
# and network access. Nothing here is linked into the MIT recomp; these are
# dependencies of the separate GPL-3.0 GSdx backend.
set -euo pipefail
cd "$(dirname "$0")/.." || exit 1

ROOT=$PWD
SRC=$ROOT/build/deps-src
PREFIX=$ROOT/build/deps

command -v cmake >/dev/null || { echo "ERRO: cmake nao encontrado" >&2; exit 1; }
command -v ninja >/dev/null || { echo "ERRO: ninja nao encontrado" >&2; exit 1; }
command -v git >/dev/null || { echo "ERRO: git nao encontrado" >&2; exit 1; }

mkdir -p "$SRC" "$PREFIX"

clone() {
  local repo=$1 dir=$2
  [ -d "$SRC/$dir" ] || git clone --depth 1 "$repo" "$SRC/$dir"
}

echo "== obtendo fontes"
clone https://github.com/sammycage/plutovg.git plutovg
clone https://github.com/sammycage/plutosvg.git plutosvg
clone https://github.com/biojppm/rapidyaml.git rapidyaml

# rapidyaml vendors c4core as a submodule; a shallow clone has an empty
# ext/c4core.src, so fetch it explicitly.
if [ ! -e "$SRC/rapidyaml/ext/c4core.src/c4/config.hpp" ]; then
  echo "== obtendo c4core (dependencia do rapidyaml)"
  clone https://github.com/biojppm/c4core.git c4core
  mkdir -p "$SRC/rapidyaml/ext/c4core.src"
  cp -r "$SRC/c4core/src/c4" "$SRC/rapidyaml/ext/c4core.src/"
fi

build() {
  local name=$1
  shift
  echo "== compilando $name"
  cmake -S "$SRC/$name" -B "$SRC/$name/bld" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_PREFIX_PATH="$PREFIX" "$@" \
    > "$SRC/$name.log" 2>&1
  cmake --build "$SRC/$name/bld" --target install >> "$SRC/$name.log" 2>&1
}

build plutovg -DPLUTOVG_BUILD_EXAMPLES=OFF
build plutosvg -DPLUTOSVG_BUILD_EXAMPLES=OFF
build rapidyaml -DRYML_INSTALL=ON

echo "== instalado em $PREFIX"
