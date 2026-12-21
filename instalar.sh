#!/usr/bin/env bash
# Instala e compila o Naruto 5 Recomp a partir da sua ISO (Linux).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$PWD

die() { echo; echo "ERRO: $*" >&2; echo; exit 1; }

echo "== dependecias"
missing=()
command -v cmake   >/dev/null 2>&1 || missing+=("cmake")
command -v ninja   >/dev/null 2>&1 || missing+=("ninja")
command -v python3 >/dev/null 2>&1 || missing+=("python3")
sdl2_ok=0
if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists sdl2 2>/dev/null; then sdl2_ok=1; fi
if command -v sdl2-config >/dev/null 2>&1; then sdl2_ok=1; fi
[ "$sdl2_ok" = 1 ] || missing+=("SDL2 development files (libsdl2-dev / SDL2-devel)")

cxx=""
probe=$(mktemp -d)
printf '#include <format>\nint main() { return std::format("{}", 1).empty(); }\n' > "$probe/t.cpp"
for c in "${CXX:-}" g++ clang++; do
  [ -n "$c" ] || continue
  command -v "$c" >/dev/null 2>&1 || continue
  if "$c" -std=c++20 "$probe/t.cpp" -o "$probe/t" >/dev/null 2>&1; then cxx=$c; break; fi
done
rm -rf "$probe"
[ -n "$cxx" ] || missing+=("g++ 13+ ou clang++ 14+ (C++20 <format>)")

if [ ${#missing[@]} -gt 0 ]; then
  echo "faltam: ${missing[*]}"
  echo
  echo "Instale com um destes:"
  echo "  Debian/Ubuntu/Mint: sudo apt install g++ cmake ninja-build python3 libsdl2-dev libvulkan1 mesa-vulkan-drivers"
  echo "  Fedora:             sudo dnf install gcc-c++ cmake ninja-build python3 SDL2-devel vulkan-loader mesa-vulkan-drivers"
  echo "  Arch/Manjaro:       sudo pacman -S gcc cmake ninja python sdl2 vulkan-radeon"
  echo "  openSUSE:           sudo zypper install gcc-c++ cmake ninja python3 SDL2-devel libvulkan1 Mesa-libvulkan1"
  exit 1
fi
echo "   compilador: $cxx"
echo "   cmake $(cmake --version | head -1 | awk '{print $3}'), ninja $(ninja --version), python $(python3 -V 2>&1 | awk '{print $2}')"
export CXX="$cxx"

echo "== ISO"
ISO=""
ISO_JP="${ISO_JP:-}"
while [ $# -gt 0 ]; do
  case "$1" in
    --iso-jp) ISO_JP="${2:-}"; shift 2 ;;
    --iso-jp=*) ISO_JP="${1#*=}"; shift ;;
    -h|--help)
      echo "Uso: $0 [ISO_PAL.iso] [--iso-jp /caminho/ISO_JAPONESA.iso]"
      echo "  --iso-jp  opcional: gera o patch de animacoes CCS 30fps a partir da ISO japonesa"
      exit 0 ;;
    *) [ -z "$ISO" ] && ISO="$1"; shift ;;
  esac
done
if [ -z "$ISO" ]; then
  for candidate in jogo.iso ../jogo.iso ../../jogo.iso; do
    [ -f "$candidate" ] && { ISO=$candidate; break; }
  done
fi
if [ -z "$ISO" ]; then
  printf "Caminho da ISO do Naruto 5: "
  read -r ISO
fi
[ -f "$ISO" ] || die "ISO nao encontrada: $ISO"
if [ -z "$ISO_JP" ] && [ -t 0 ]; then
  printf "Adicionar ISO japonesa para atualizar as animacoes CCS (ultimate jutsus)?\n"
  printf "Caminho da ISO japonesa (deixe vazio para pular): "
  read -r ISO_JP || true
fi
if [ -n "$ISO_JP" ] && [ ! -f "$ISO_JP" ]; then
  die "ISO japonesa nao encontrada: $ISO_JP"
fi

echo "== build (pode levar alguns minutos na primeira vez)"
pn=()
for f in config/patches/widescreen_recomp.txt patches/widescreen_recomp.txt widescreen_recomp.txt; do
  [ -f "$f" ] && { pn+=(--pnach "$f"); break; }
done
for f in config/PALtoNTSC_fixed.pnach patches/PALtoNTSC_fixed.pnach PALtoNTSC_fixed.pnach; do
  if [ -f "$f" ]; then pn+=(--pnach-section "NTSC Video Mode" --pnach "$f"); break; fi
done
./scripts/port.sh naruto "$ISO" --native-only --no-explore "${pn[@]}"

chmod +x jogar.sh desinstalar.sh 2>/dev/null || true
[ -x build/native-naruto/ps2run ] || die "a build nao foi gerada (veja o log acima)"

# Backend GSdx (GPL-3.0, processo separado). Opcional: sem ele o jogo usa o
# raster por software. Nao falha a instalacao se as dependencias faltarem.
if [ -x scripts/build_gsdx_backend.sh ]; then
  if [ ! -f third_party/pcsx2/CMakeLists.txt ]; then
    echo "AVISO: submodulo third_party/pcsx2 ausente; GSdx nao sera compilado."
    echo "       Rode: git submodule update --init --recursive (o jogo usa WebGPU por enquanto)."
  elif command -v clang++ >/dev/null 2>&1; then
    echo "== backend GSdx (opcional, GPL-3.0)"
    if ! scripts/build_gsdx_backend.sh; then
      echo "AVISO: backend GSdx nao compilou; o jogo usa o raster por software."
      echo "       Para habilitar: PCSX2_PREFIX=\"...\" scripts/build_gsdx_backend.sh"
    fi
  else
    echo "AVISO: clang++ nao encontrado; usando o raster por software (GSdx exige Clang)."
  fi
fi

if [ -n "$ISO_JP" ]; then
  echo "== patch de animacoes CCS (ISO japonesa)"
  mkdir -p games/naruto
  if python3 scripts/ntsc_ccs.py --pal "$ISO" --jp "$ISO_JP" --out games/naruto/ntsc_data; then
    echo "Overlay gerado em games/naruto/ntsc_data (aplicado automaticamente em ./jogar.sh)."
    echo "Para trocar a ISO japonesa depois, use Recomp Settings no jogo ou ./jogar.sh --adicionar-iso-jp <iso>."
  else
    echo "AVISO: nao foi possivel gerar o patch CCS; o jogo continua com as animacoes PAL."
  fi
fi

echo
echo "== pronto"
echo "Rode:  ./jogar.sh"
echo "Log:   games/naruto/last_run.log"
