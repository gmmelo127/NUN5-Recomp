# Testes no Wine/Proton (build Windows)

O projeto usa o build Windows (Zig) e roda o `ps2run.exe` no Wine/Proton para
medir o caminho que o usuário Windows usa. Isto é um proxy: o Windows nativo
costuma ser mais rápido que o Wine.

## Build Windows

```sh
D=dist/windows/naruto5-recomp-toolchain-0.2-win64/toolchain
python3 -I scripts/build_win.py \
  --root "$PWD" --generated "$PWD/generated/naruto" --out /tmp/opencode/winbuild \
  --zig /caminho/zig --sdl2 "$D/sdl2" --wgpu "$D/wgpu-native" \
  --jobs 8 --march native
```

`--march native` compila para a CPU da máquina que roda o build (é o caso do
setup no Windows). Para um binário portátil use `--march haswell` (AVX2).

## Rodar no Wine

```sh
ELF=$(winepath -w "$PWD/games/naruto/patched/SLES_556.05")
DISC=$(winepath -w /caminho/iso-ou-pasta)
MEM=$(winepath -w "$PWD/games/naruto/memcard.ps2")
ST=$(winepath -w "$PWD/states/master_mode.ps2")
GS=$(winepath -w "$PWD/dist/windows/naruto5-recomp-toolchain-0.2-win64/toolchain/gsdx/pcsx2-gsrunner.exe")
SET=$(winepath -w /tmp/opencode/wine1080.ini)   # resolution/fps/API

cd /tmp/opencode/winbuild
WINEDEBUG=-all PS2_SETTINGS="$SET" PS2_GS_RENDERER=vulkan \
PS2_GS_BACKEND_BIN="$GS" PS2_LOOP_STATS=1 \
wine ps2run.exe "$ELF" --disc "$DISC" --window --widescreen --ntsc \
  --load-state "$ST" --memcard "$MEM" --frames 3900
```

O log deve mostrar `[gsdx] backend ... (upscale 3x)` + `backend ready`. Se
aparecer `using software GS`, o caminho do runner está errado e o jogo caiu no
WebGPU interno (lento).

## Rodar no Proton (runinprefix)

```sh
P="$HOME/.steam/steam/steamapps/common/Proton 10.0/proton"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.steam/steam" \
STEAM_COMPAT_DATA_PATH=/tmp/opencode/proton_pfx WINEDEBUG=-all \
PS2_SETTINGS="$SET" PS2_GS_RENDERER=vulkan PS2_GS_BACKEND_BIN="$GS" \
PS2_LOOP_STATS=1 \
"$P" runinprefix "$PWD/ps2run.exe" "$ELF" --disc "$DISC" --window \
  --widescreen --ntsc --load-state "$ST" --memcard "$MEM" --frames 3900
```

`proton run` (sem `runinprefix`) precisa do contexto do Steam; o
`runinprefix` chama o Wine do prefixo e funciona para um exe avulso.

## Resultado medido (Wine 11.21 / Proton 10.0, RX 7600 XT)

Com o build Zig `-march=haswell`, GSdx Vulkan, 588 frames após o state
`master_mode.ps2`:

| Ambiente | 720p | 1080p |
|---|---:|---:|
| Wine 11.21 | ~34.8 ms/frame | ~34.9 ms/frame |
| Proton 10.0 | — | ~36.9 ms/frame |

O `[perf]` mostra `ee ~26 ms`, então o gargalo no Wine/Proton é o EE (CPU),
não o GSdx. O Linux nativo com GCC faz ~16,6 ms/frame no mesmo state. O build
Windows nativo do usuário tende a ficar entre os dois; se continuar lento,
comparar `aot` (programas VU1) e o log `[gsdx] backend`.

Observações:
- `PS2_GS=off` usa o raster de CPU/software; não serve para medir o GSdx.
- `--frames` é absoluto: um state salvo no frame 3312 com `--frames 3600` roda
  só 288 frames.
- O FPS do menu é a taxa apresentada; Retime Off = 30 Hz (nativo), Retime On =
  60 Hz (experimental, dobra a lógica).

## Instalação via Wine

O núcleo do instalador roda (Python do pacote, `port_win.py`, extração da
ISO/pasta, tradução, VU1) até o build. O **NSIS** antigo chamava
`port_win.py` com `--frames 12000 --rounds 4` (4 explorações longas) e sem
mostrar o log, então parecia travado. Agora ele usa `--no-explore` quando
`games\naruto\entries.txt` existe e mostra os detalhes (`SetDetailsView`).

Limitação do Wine: o **Zig 0.14 Windows** não compila sob Wine
(`error: unable to find zig self exe path: Unexpected`), embora `zig version`
funcione. Portanto o build final só pode ser validado no Windows nativo; o
resto do fluxo foi validado no Wine.
