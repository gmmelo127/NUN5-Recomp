# Menu de pausa do Master Mode (scripts e assets)

Este documento registra o que foi localizado no jogo para o botão/dica do
RECOMP SETTINGS e para futuras modificações diretas nos scripts.

## Estado do pause no jogo

O runtime não usa mais heurística de textura/raster. O próprio jogo mantém uma
palavra de estado de menu em `0x617CE8`:

| Situação | `0x617CE8` |
|---|---|
| Mundo do Master Mode | `0` |
| Cutscene de abertura | `0` |
| Mode Select | `0` |
| Pause do Master Mode | `0x800` |
| Batalha (pause de luta) | `0x2020` |

A dica/menu só é liberada quando `0x617CE8 & 0x800` está setado **e** o hub do
Master Mode está ativo (`0x617D0C` com estado `2`, manager `0x617D00` com
`+12 = 4` e `+16 = 1`). Validação: mundo `0` dicas, pause `1` dica, fechar o
pause volta a `0`.

Endereço validado no `SLES_556.05` (PAL) usado por este recomp; outra região
pode ter outro endereço.

## Arquivos do menu

Os scripts ficam dentro de `DATA/DATA.CVM` (container ROFS da CRI). Cada
arquivo é um stream **gzip** cujo nome original está no header; o conteúdo
descomprimido começa com `01 00 cc cc 0d 00 00 00` + `CCSF` + nome:

| Stream | Conteúdo |
|---|---|
| `advgauge.tmp` (`CCSFadvg`) | **menu radial do Start/pause** (principal) |
| `advmap.tmp` (`CCSFadvm`) | tela de mapa |
| `advstatus.tmp` | tela de status |
| `advitem.tmp` | tela de itens |
| `continue.tmp` (`CCSFcont`) | tela de continuar/carregar |
| `maptip.tmp` (`CCSFmapt`) | dicas do mapa |
| `home.tmp` (`CCSFhome`) | menu da casa/hub do Master Mode |
| `mapsel1.tmp` (`CCSFmaps`) | seleção de mapa (modo batalha) |
| `modesel1.tmp` (`CCSFmode`) | Mode Select |
| `charsel1.tmp` (`CCSFchar`) | seleção de personagem |
| `dbgmenu.tmp` (`CCSFdbgm`) | menu de debug (contém uma listagem textual de arquivos) |

O `DATA.CVM` também contém os modelos, texturas e cenas; `PRG/` (ADV/BTL/ETC),
`MODULES/` e `PSS/` ficam soltos na ISO.

## Menu radial do Start (o pause do Master Mode)

A tela do Start é desenhada por `advgauge.ccs` sobre o mundo congelado; não é
uma cena 3D separada. As telas seguintes são `advmap.ccs`, `advstatus.ccs`,
`advitem.ccs`, `continue.ccs` e `maptip.ccs`. O `home.ccs` é o menu da casa/hub,
não o pause radial.

`scripts/dev/extract_pause.py` extrai esses scripts e os manifestos de assets:

```sh
python3 scripts/dev/extract_pause.py DATA/DATA.CVM saida/pause
```

Saída:
- `saida/pause/scripts/*.ccs` (inclui variantes `_f/_g/_i/_s`);
- `saida/pause/manifests/all-assets.txt` (393 caminhos de modelos/texturas);
- `saida/pause/manifests/all-symbols.txt` (`TEX_*`, `ANM_*`).

Os atlas de UI do pause podem ser capturados da VRAM com:

```sh
PS2_GS=off PS2_DUMP_TEX_ALL=saida/pause/textures \
  ps2run ELF --disc ISO --load-state pause.ps2 --frames 3435
```

E a tela composta com `PS2_PRESENT_DUMP`/`PS2_PRESENT_DUMP_FRAME` (veja o
exemplo no fim deste documento). O dump de VRAM usa o raster por software; com
GSdx ativo o `g_vram` não é a fonte.

## Extrair e inspecionar

```sh
# lista os streams gzip e os offsets
python3 scripts/dev/cvm.py list DATA/DATA.CVM

# extrai só os scripts do menu (grava .ccs em vez de .tmp)
python3 scripts/dev/cvm.py extract DATA/DATA.CVM mods home continue maptip
```

O script não reempacota o CVM. Para testar uma alteração, o caminho é
reempacotar o `DATA.CVM` (mesmo índice ROFS) e colocá-lo na pasta extraída; o
runtime lê o arquivo da pasta.

As texturas de VRAM são gravadas em PPM RGB por padrão. Use
`PS2_DUMP_TEX_RGBA=1` para gravar PAM RGBA: o alfa preserva a transparência (o
texto não se mistura com o fundo). A ordem vertical é invertida em relação à
tela; use `magick texture.pam -flip texture.png` para editar na orientação
correta. O dump aplica a CLUT em PSMT4/PSMT8. O `scripts/dev/extract_pause.py` gera
só os `.ccs`; use o comando de dump para as imagens.

Os `.ccs` são **dados serializados** (tabela de assets, símbolos de
componentes `OBJ_/CMP_/MDL_/MAT_/TEX_/CLT_/ANM_/CAM_/HIT_/PAC_` e uma seção
binária); não há um fluxo de opcodes de VM no arquivo. A lógica do menu está
nos overlays C++ (`ccAdvGauge`). A conversão disponível é de dados:

`scripts/dev/ccs2cpp.py`:

```sh
python3 scripts/dev/ccs2cpp.py scripts_pause saida/cpp
```

Ele gera `<nome>.ccs.h` (assets/símbolos/IDs), `<nome>.ccs.cpp` (bytecode
original + `dump()`) e `<nome>.ccs.txt` (listagem anotada). É uma conversão de
**dados**, não uma decompilação da lógica: o VM/opcodes do CCS ainda não foi
revertido. Compila com `g++ -std=c++17`.

### Extrair o menu de pausa inteiro

`scripts/dev/extract_pause.py` extrai os scripts do pause (advgauge/advmap/
advstatus/advitem/continue/maptip/home, com variantes de idioma) e grava os
manifestos de assets (`manifests/all-assets.txt`) e símbolos `TEX_*`/`ANM_*`:

```sh
python3 scripts/dev/extract_pause.py DATA/DATA.CVM saida/pause
```

O pause do Master Mode é **2D sobre o mundo congelado**: os ícones e o texto
“Dinero/Ryo” vêm dos atlas de UI. Para capturar as texturas reais da VRAM:

```sh
PS2_GS=off PS2_DUMP_TEX_ALL=saida/pause/textures \
  ps2run ELF --disc ISO --load-state pause.ps2 --frames 3435
```

E a tela composta:

```sh
PS2_PRESENT_DUMP=saida/pause/reference/pause.ppm \
PS2_PRESENT_DUMP_FRAME="3410-3418" \
  ps2run ELF --disc ISO --load-state states/master_mode.ps2 \
  --press 3400:start --frames 3419
```

## Rodar a partir da pasta extraída

1. Extraia a ISO (por exemplo com `7z x jogo.iso -oNaruto5`).
2. A pasta precisa conter `DATA/`, `PRG/`, `MODULES/`, `PSS/` e o ELF.
3. No Windows, aponte `iso_path.txt` para essa pasta (ou passe a pasta em
   `jogar.bat`). No Linux: `./jogar.sh /caminho/Naruto5`.
4. Também funciona direto:
   `ps2run caminho/SLES_556.05 --disc caminho/da/pasta ...`

O runtime cria LSNs sintéticos para cada arquivo e serve `sceCdRead`/
`sceCdSearchFile` a partir da árvore, então os arquivos soltos (`PRG/*.BIN`,
`MODULES/*`, `DATA/DATA.CVM`) podem ser editados sem refazer a ISO.
