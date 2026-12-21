# Linux — instalação, uso e solução de problemas

Este guia cobre o código-fonte e os pacotes Linux x86_64. Para jogar com o
pacote pronto, extraia `naruto5-recomp-toolchain-0.3-linux-x86_64.tar.xz` e
execute `./instalar.sh /caminho/Naruto5.iso`.

## 1. Requisitos

- Linux x86_64 com driver **Vulkan** funcionando (Mesa/RADV, NVIDIA ou Intel).
- Compilador com C++20 `<format>`: `g++` 13+ ou `clang++` 14+.
- `cmake` 3.20+, `ninja` e `python3`.
- **SDL2 com headers de desenvolvimento** (`libsdl2-dev` / `SDL2-devel`). Sem
  os headers o runner é compilado sem janela e não abre o jogo.
- Para o backend GSdx (opcional): `clang++`, os submódulos do PCSX2
  (`git submodule update --init --recursive`) e as dependências de build do
  PCSX2 (`plutovg`, `plutosvg`, `rapidyaml`; veja abaixo).

Pacotes por distribuição:

```bash
# Debian / Ubuntu / Mint
sudo apt install g++ cmake ninja-build python3 libsdl2-dev libvulkan1 mesa-vulkan-drivers

# Fedora
sudo dnf install gcc-c++ cmake ninja-build python3 SDL2-devel vulkan-loader mesa-vulkan-drivers

# Arch / Manjaro
sudo pacman -S gcc cmake ninja python sdl2 vulkan-radeon
# Intel: vulkan-intel | NVIDIA: vulkan-nvidia

# openSUSE
sudo zypper install gcc-c++ cmake ninja python3 SDL2-devel libvulkan1 Mesa-libvulkan1
```

Confirme as versões:

```bash
g++ --version    # 13+
cmake --version  # 3.20+
ninja --version
python3 --version
```

Se o `g++` for antigo: `CXX=clang++ ./instalar.sh /caminho/Naruto5.iso`.

## 2. Instalar a partir da ISO

```bash
git clone --recurse-submodules <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp
./instalar.sh /caminho/Naruto5.iso
```

Opcionalmente, já no setup, você pode adicionar a ISO japonesa para gerar o
patch de animações CCS 30 fps (ultimate jutsus) — veja a seção 3:

```bash
./instalar.sh /caminho/Naruto5.iso --iso-jp "/caminho/Naruto Shippuden - Narutimate Accel 2 (Japan).iso"
# ou rode sem --iso-jp e responda ao prompt opcional do instalador
```

O `instalar.sh`:

1. verifica as dependências e o compilador;
2. chama `scripts/port.sh` para extrair a ISO, traduzir o ELF para C++ em
   `generated/naruto/` e compilar `build/native-naruto/ps2run`;
3. tenta compilar o backend GSdx (GPL-3.0) quando o submódulo PCSX2 e o Clang
   estão disponíveis. Sem ele, o jogo cai no renderer WebGPU interno (mais
   lento);
4. se a ISO japonesa for informada (por `--iso-jp`, variável `ISO_JP` ou no
   prompt opcional), gera `games/naruto/ntsc_data/` com `scripts/ntsc_ccs.py`.
   Nada da ISO japonesa é incluído no repositório ou no pacote.

Se a ISO não for informada, o script procura `jogo.iso` na pasta atual e nas
pastas acima.

Builds subsequentes são incrementais. O primeiro build leva alguns minutos.

## 3. Jogar

```bash
./jogar.sh
./jogar.sh /caminho/outra.iso
```

O log principal fica em `games/naruto/last_run.log`. O backend GSdx é o padrão
quando disponível; o renderer e a API podem ser trocados em **Recomp Settings**
no jogo. Para forçar pela linha de comando:

```bash
PS2_GS_BACKEND=software ./jogar.sh   # força o renderer WebGPU interno
PS2_GS_BACKEND=gsdx ./jogar.sh       # força o GSdx (se instalado)
```

**Timing nativo NTSC (30 fps/60 Hz) e patch opcional de animações CCS:** o
`./jogar.sh` usa por padrão a ISO PAL original `games/naruto/disc.iso`. O
runtime reconhece o patch opcional em `games/naruto/ntsc_data/` (arquivos
`DATA/DATA.CVM` e `DATA/NTSC_CCS.FLAG`) e o aplica automaticamente via
`--disc-overlay`, sem modificar a ISO PAL. O overlay é gerado localmente a
partir da sua ISO PAL + ISO japonesa (Narutimate Accel 2): o
`scripts/ntsc_ccs.py` lê o `DATA/DATA.CVM` das duas ISOs, substitui somente os
194 streams CCS de animação de 30 fps (187 `STR/D*.CCS` + 7 `SCENE/PPT*.CCS`,
incluindo os ultimate jutsus) e mantém localização, textos, menus, texturas e
scripts PAL. O overlay ocupa cerca de 785 MB e não é distribuído no
repositório.

Para adicionar/trocar a ISO japonesa a qualquer momento:

```bash
./jogar.sh --adicionar-iso-jp "/caminho/Naruto Shippuden - Narutimate Accel 2 (Japan).iso"
# ou, com o jogo aberto: Recomp Settings -> Game Settings -> Adicionar ISO japonesa (CCS 30fps)
# e pressione X; feche e abra o jogo para ativar.
./jogar.sh --remover-ccs-jp   # volta às animações CCS PAL originais
```

O runtime detecta o overlay pelo marcador `DATA/NTSC_CCS.FLAG`, roda o
acumulador de quadros nativo a 30 Hz e usa passo 1/2 exato no retime de 60 Hz
(sem interpolar; quadros nativos repetidos em 60/120 Hz). Sem o overlay (ISOs
apenas PAL), o runtime mantém a escala 5/6 para os CCS PAL de 25 Hz sobre a
lógica NTSC de 30 Hz. Save states antigos feitos com os CCS PAL de 25 Hz podem
ser incompatíveis e devem ser recriados. A pasta legada
`games/naruto/ntsc_disc/` (árvore PAL remontada manualmente com os mesmos 194
streams) continua podendo ser passada explicitamente como caminho para
`./jogar.sh`.

Os passos de animação de cena/MAX compensados para 25 Hz (`0x133`/`0x170`,
usados na introdução do título e em cenas ADV) também são escalados por 5/6
em `--ntsc` (`ps2::scene_anim_step()`), para a animação acompanhar o áudio em
tempo real do `SOUND.AFS` com a lógica a 30 Hz; `--pal` nativo permanece
inalterado. O JIT ARM64 do Android aplica as mesmas regras (passo de cena/MAX
em `0x001BF9A0` e acumulador de ator/CCS em `0x001B8FFC`).

**Save states compactos (PC e Android):** `save_state()` comprime o estado da
máquina com zlib (`N5STZ01`) antes de gravar; um state de ~40–80 MB cai para
~4–6 MB (5–15%). `load_state()` continua aceitando os arquivos antigos sem
compressão (`PS2STATE`). No Android o menu **Saves → States salvos** também
mostra miniaturas dos estados salvos.

**Bloom/post-effects no GSdx:** o host sintético do GSdx não consulta o GameDB
do PCSX2. Para evitar o halo/fantasma ao redor dos personagens, o runtime passa
os fixes do `SLES-55605` (`UserHacks_HalfPixelOffset=2` e
`UserHacks_native_scaling=2`) em upscale 2x–4x; em 6x permanece o
`native_scaling=3` já usado para o padrão de linhas do cenário. `PS2_GS_OPTS`
continua sobrescrevendo esses valores quando necessário. O backend ARMSX2 do
Android recebe as mesmas opções e mantém `native_scaling=Aggressive` em
2x–4x também ao trocar a resolução em tempo real.

## 4. Backend GSdx (opcional)

O GSdx usa o PCSX2 como processo separado. Para compilar a partir do código:

```bash
git submodule update --init --recursive
scripts/build_gsdx_deps.sh       # plutovg/plutosvg/rapidyaml em build/deps
scripts/build_gsdx_backend.sh    # pcsx2-gsrunner + resources em build/native-naruto/gsdx
```

O script aplica `patches/pcsx2-gsdx-backend.patch` e
`patches/pcsx2-d3d12-upscale-guard.patch` na árvore `third_party/pcsx2` e
compila com Clang. Para usar dependências instaladas em outro prefixo:

```bash
PCSX2_PREFIX="/opt/plutovg;/opt/plutosvg;/opt/ryml" scripts/build_gsdx_backend.sh
```

O backend também é procurado ao lado do `ps2run` (`gsdx/pcsx2-gsrunner`) e em
`toolchain/gsdx/` nos pacotes. Sem o binário ou sem Vulkan, o jogo usa o
renderer WebGPU interno. O script aplica ainda `patches/pcsx2-gsrunner-settings.patch`
(parser de `-set` + `SPU2/Output/Backend=Null`) e copia `resources/` de
`third_party/pcsx2/bin/resources` quando necessário; confirme
`[gsdx] backend ready` no log.

**Áudio de baixa latência:** se `libpipewire-0.3` (headers via `pkg-config`)
estiver disponível na compilação, o `ps2run` usa um stream PipeWire nativo com
quantum de 64 frames e callback em tempo real (fila de ~14–18 ms). Sem
PipeWire ele usa SDL/PulseAudio (fila de ~18–24 ms). No PC Linux com PipeWire a
latência gerada→monitor caiu de ~35 ms para ~17–18 ms (com ~2 ms de ALSA);
`PS2_AUDIO_BACKEND=sdl` força o caminho SDL.

**Saves individuais (.psu/.cbs/.max):** para inserir um save baixado da
internet no Memory Card do jogo:

```bash
./jogar.sh --importar-save "/caminho/save.psu"   # .psu, .cbs ou .max
```

O save é gravado em `games/naruto/memcard.ps2` (o arquivo anterior fica em
`memcard.ps2.bak`; outros saves são preservados). A ferramenta também pode ser
chamada diretamente: `build/native-naruto/ps2save-import --memcard
games/naruto/memcard.ps2 arquivo.max`.

## 5. Problemas comuns

- **`Build ausente`** — rode `./instalar.sh` primeiro.
- **Erro de `<format>` ou `g++` antigo** — instale GCC 13+ ou use
  `CXX=clang++ ./instalar.sh ...`.
- **Faltam `cmake`/`ninja`/Python/SDL2** — instale os pacotes da seção 1. O
  `instalar.sh` lista exatamente o que está faltando.
- **Tela preta / `no Vulkan device` / `WebGPU unavailable`** — teste o driver
  com `vulkaninfo`; em notebook com GPU híbrida use
  `DRI_PRIME=1 ./jogar.sh`.
- **Jogo lento** — confira no log se `[gsdx] backend ready` aparece. Se estiver
  usando WebGPU interno, instale o backend GSdx; se já estiver no GSdx, reduza
  resolução/anti-aliasing/anisotropia no Recomp Settings.
- **Remover build e cache** — `./desinstalar.sh` (não toca na ISO nem nos saves).

## 6. Conteúdo do pacote Linux

Os pacotes de release incluem `toolchain/` com SDL2, wgpu-native, GSdx e
ferramentas de build. A árvore de código-fonte não inclui `toolchain/`: ela
baixa `wgpu-native` no primeiro setup e usa a SDL2 do sistema.

Nada no repositório é código do jogo. O código gerado em `generated/` e a build
em `build/` são derivados da sua ISO e não devem ser publicados.
