#!/bin/sh
# Naruto Shippuden: Ultimate Ninja 5 - launcher Linux
cd "$(dirname "$0")" || exit 1
ROOT=$PWD

BIN=build/native-naruto/ps2run
[ -x "$BIN" ] || { echo "Build ausente. Rode ./instalar.sh primeiro."; exit 1; }

ELF=games/naruto/patched/SLES_556.05
[ -f "$ELF" ] || ELF=games/naruto/disc/SLES_556.05
[ -f "$ELF" ] || { echo "Executavel do jogo ausente. Rode ./instalar.sh."; exit 1; }

# Extra action: add the Japanese ISO and build/refresh only the CCS animation
# overlay (DATA/DATA.CVM + DATA/NTSC_CCS.FLAG), without touching the PAL ISO.
case "${1:-}" in
  --adicionar-iso-jp|--add-jp-iso|--add-iso-jp)
    JP="${2:-}"
    if [ -z "$JP" ]; then
      printf "Caminho da ISO japonesa (Narutimate Accel 2): "
      IFS= read -r JP
    fi
    [ -n "$JP" ] || { echo "ISO japonesa nao informada."; exit 1; }
    [ -f "$JP" ] || { echo "ISO japonesa nao encontrada: $JP"; exit 1; }
    PAL_SRC="games/naruto/disc.iso"
    [ -f "$PAL_SRC" ] || PAL_SRC="jogo.iso"
    [ -f "$PAL_SRC" ] || { echo "ISO PAL original nao encontrada (jogo.iso)."; exit 1; }
    echo "Gerando overlay de animacoes CCS em games/naruto/ntsc_data ..."
    python3 scripts/ntsc_ccs.py --pal "$PAL_SRC" --jp "$JP" --out games/naruto/ntsc_data
    rc=$?
    if [ $rc -eq 0 ]; then
      echo "Pronto. O patch sera ativado automaticamente na proxima vez que voce rodar ./jogar.sh."
    fi
    exit $rc
    ;;
  --remover-ccs-jp)
    rm -rf games/naruto/ntsc_data
    echo "Overlay de animacoes CCS removido (o jogo volta as animacoes PAL)."
    exit 0
    ;;
  --importar-save|--import-save)
    shift
    TOOL="$ROOT/build/native-naruto/ps2save-import"
    if [ ! -x "$TOOL" ]; then
      echo "Ferramenta de importacao ausente: $TOOL (rode ./instalar.sh ou compile o alvo ps2save-import)." >&2
      exit 1
    fi
    if [ $# -eq 0 ]; then
      echo "Uso: $0 --importar-save arquivo.psu|arquivo.cbs|arquivo.max [...]" >&2
      exit 2
    fi
    "$TOOL" --memcard "$ROOT/games/naruto/memcard.ps2" "$@"
    exit $?
    ;;
esac

DISC="${1:-games/naruto/disc.iso}"
[ -e "$DISC" ] || { echo "ISO/pasta nao encontrada: $DISC"; echo "Uso: $0 [/caminho/Naruto5.iso|pasta] [opcoes do ps2run]"; exit 1; }
# The ISO is already passed through --disc; drop it so the remaining "$@" are
# extra ps2run options (--load-state, --frames, ...) and not a stray argument.
[ $# -gt 0 ] && shift

LD_LIBRARY_PATH="$ROOT/toolchain/sdl2/lib:$ROOT/toolchain/lib:${LD_LIBRARY_PATH:-}"
export LD_LIBRARY_PATH

NTSC=""
[ "$ELF" = "games/naruto/patched/SLES_556.05" ] && NTSC="--ntsc"

PATCHES=""
[ -f games/naruto/patches.txt ] && PATCHES="--patches games/naruto/patches.txt"

# Optional NTSC CCS animation overlay built from the user's PAL + Japanese ISOs.
OVERLAY=""
if [ -f games/naruto/ntsc_data/DATA/NTSC_CCS.FLAG ]; then
    OVERLAY="--disc-overlay games/naruto/ntsc_data"
fi

# Compila qualquer VU1 gravado na sessao anterior que ainda nao entrou no binario.
if [ -x scripts/vu_refresh.sh ]; then scripts/vu_refresh.sh || true; fi
if [ -x build/tools/vurecomp ]; then
    PS2_VU_RECORD="$ROOT/games/naruto/vu1"
    export PS2_VU_RECORD
fi
# PS2_PERF=1 adds ~3 ms/frame; enable only for diagnostics.
export PS2_PERF

"$BIN" "$ELF" --disc "$DISC" --window --widescreen $NTSC $PATCHES $OVERLAY \
    --memcard games/naruto/memcard.ps2 "$@"
rc=$?

if [ -x scripts/vu_refresh.sh ]; then scripts/vu_refresh.sh || true; fi
exit $rc
