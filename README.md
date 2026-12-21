# NUN5-Recomp

Recompilação estática de **Naruto Shippuden: Ultimate Ninja 5** (`SLES-55605`,
PlayStation 2) para Linux, Windows, Android e web. O código MIPS da Emotion
Engine é traduzido para C++ e compilado nativamente; o restante do console
(VU1, GS, IOP, SPU2, IPU) é implementado no runtime.

> **Legal:** este repositório não contém ISO, ELF, código gerado, texturas,
> áudio ou qualquer outro dado do jogo. Use apenas uma cópia legal da sua ISO.

## Recompilador Bunshin64 (ARM64)

O **Bunshin64** é o backend de recompilação AArch64 próprio deste projeto,
usado no Android arm64. Ele traduz o código do Emotion Engine (R5900) e os
microprogramas de VU1/VU0 para instruções ARM64 nativas executadas no próprio
aparelho; operações complexas chamam helpers do runtime e o código gerado fica
no cache local (`files/a64cache`), fora do APK e do repositório. Os arquivos
internos do backend mantêm o prefixo `a64` (`recomp/a64*`,
`runtime/src/jit/a64*` e `runtime/src/vu_*a64*`).

## Versão e documentação

- **Versão publicada: [0.3](https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.3)**,
  com porte Android arm64 oficial (APK `naruto5-recomp-0.3-android-arm64.apk`
  sem código derivado do jogo, com recompilação no aparelho pelo Bunshin64),
  patch opcional de animações CCS de 30 fps da ISO japonesa, correção do flash
  branco ao segurar L2/zoom, velocidade original de 30 fps restaurada e
  melhorias de áudio, renderização e desempenho.
- **Guia de instalação (releases, toolchain e código-fonte):**
  [docs/instalacao.md](docs/instalacao.md)
- **Requisitos por plataforma:** [Linux](docs/linux.md),
  [Windows](docs/windows.md), [Android](docs/android.md)
- **Licenças das ferramentas e componentes:** [docs/licenses.md](docs/licenses.md)
  e [CREDITS.md](CREDITS.md)
- **Histórico de mudanças:** [CHANGELOG.md](CHANGELOG.md)
- **Licença do código original:** [MIT](LICENSE)

## Instalação rápida

### Pacotes prontos (recomendado para jogar)

Baixe o pacote da sua plataforma na aba de releases do projeto:
<https://github.com/gmmelo127/NUN5-Recomp/releases> (versão atual:
[v0.3](https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.3), para
Windows, Linux e Android arm64). Guia comparativo de releases, toolchain e
código-fonte: [docs/instalacao.md](docs/instalacao.md).

- **Windows 10/11 x64:** execute `naruto5-recomp-setup-0.3-win64.exe` ou
  extraia o `.7z` e rode `instalar.bat`. O pacote já inclui Zig, Python, SDL2,
  wgpu-native e o backend GSdx.
- **Linux x86_64:** extraia `naruto5-recomp-toolchain-0.3-linux-x86_64.tar.xz`
  e rode `./instalar.sh /caminho/Naruto5.iso`; depois `./jogar.sh`.
  Guia completo: [docs/linux.md](docs/linux.md).
- **Android arm64:** instale `naruto5-recomp-0.3-android-arm64.apk` e adicione
  a ISO pelo próprio app. O APK não contém código derivado do jogo: a
  recompilação acontece no aparelho pelo Bunshin64. Guia completo:
  [docs/android.md](docs/android.md).

Os pacotes não baixam nem distribuem dados do jogo: a build é gerada na sua
máquina a partir da sua ISO. É necessário um driver Vulkan (Linux/Android) ou
DirectX 12/Vulkan (Windows) funcionando.

### Linux a partir do código-fonte

Requisitos: `g++` 13+ ou `clang++` 14+ (C++20 `<format>`), CMake 3.20+,
Ninja, Python 3, SDL2 **com arquivos de desenvolvimento** e driver Vulkan.

```bash
# Debian/Ubuntu/Mint
sudo apt install g++ cmake ninja-build python3 libsdl2-dev libvulkan1 mesa-vulkan-drivers

git clone --recurse-submodules <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp
./instalar.sh /caminho/Naruto5.iso
./jogar.sh
```

Opcionalmente, adicione a ISO japonesa no setup (`./instalar.sh Naruto5.iso
--iso-jp "Naruto Shippuden - Narutimate Accel 2 (Japan).iso"`) ou depois pelo
Recomp Settings no jogo / `./jogar.sh --adicionar-iso-jp <iso>` para trocar
somente as animações CCS dos ultimate jutsus (30 fps), mantendo o restante do
jogo PAL original (o jogo não está localizado em pt-BR). Veja
[docs/linux.md](docs/linux.md).

O instalador compila o recompilador, gera o C++ do jogo em `generated/naruto/`
e compila `build/native-naruto/ps2run`. O backend GSdx (GPL-3.0) é opcional:
sem ele o jogo usa o renderer WebGPU interno, mais lento. Veja
[docs/linux.md](docs/linux.md) para detalhes, dependências do GSdx e solução de
problemas.

### Windows a partir do código-fonte

O caminho recomendado para usuários é o pacote pronto. Para compilar o
runtime/recompilador no Windows são necessários Visual Studio 2022 (carga C++),
CMake, Git e os submodules; o guia de build, GSdx e diagnóstico está em
[docs/windows.md](docs/windows.md).

### Android (arm64)

O app Android usa **GSdx ARM64/Vulkan (ARMSX2)** em um processo separado
(`:gs`), com apresentação direta na `SurfaceView` — sem WebGPU na apresentação
— e fallback de software. O runtime MIT não carrega a biblioteca GPL no mesmo
processo. O app abre na **lista de jogos** (processo principal); sem nenhum
jogo preparado, mostra o fundo `fundo_app.png` com nuvens `fundo_app_nuvens1..6`
passando lentamente em posições/velocidades diferentes e o botão **ADICIONAR
ISO** (sem capa nem nome de jogo). O ícone do app usa `assets/naruto.ico`.
Selecione a ISO do jogo para prepará-la no aparelho, com barra de progresso e
tela mantida ligada, na pasta pública **`Documents/NUN Recomp`**. Depois disso
o card mostra capa, título, engrenagem e **JOGAR**; o jogo roda no processo
`:game`.

- **Menu Recomp Settings nativo e translúcido**, moderno, responsivo e com
  rolagem vertical + barra de rolagem, compartilhado entre a lista de jogos e
  o jogo, aberto na partida pelo ícone translúcido de **3 barras**:
  - **Gráficos:** resolução interna Automática (classe da tela: 1080p→3x,
    1440p→4x, 4K→6x) ou manual 1x/2x/3x/4x/6x — presets acima da classe da
    tela são permitidos e marcados **“acima da tela”** (1080p real na tela
    2340×1080); proporção `Auto`/`16:9`/`4:3`/`21:9`/`32:9`; filtro;
    anisotropia; modo 30/60 Retime. Sem queda dinâmica de resolução.
  - **Controles:** layout **Clássico** ou **Toque na direita** (arraste o dedo
    na metade direita para a câmera; segurando o analógico esquerdo para cima
    surge o botão **RUN** que fixa L2 até soltar o analógico); opacidade dos
    botões; overlay de desempenho **Completo**/**Compacto**; editar posição;
    **Ativar vibração dos botões** (controle único). Os botões de face mudam a
    cor do contorno ao pressionar (X azul claro, Triângulo verde claro,
    Quadrado rosa claro, Bola vermelho claro) em todos os layouts. Durante a
    edição do layout aparece um botão **✓ OK** que salva os controles.
  - **Saves:** importar saves individuais `.psu`/`.cbs`/`.max` direto no Memory Card, imagem de Memory Card PS2 (8 MB), salvar estado e carregar estado.
  - **Sistema:** **Volume do jogo** (barra deslizante 0–100%),
    **Atualizar aplicativo** (em breve), **Adicionar ISO japonesa (animações
    CCS)** — altera as animações dos ultimate jutsus mantendo o restante do
    jogo original e avisa que são necessários ~1,7 GB livres —, **Adicionar ISO
    do jogo (SLES-55605)** somente enquanto o jogo não está preparado,
    **Limpar cache do aparelho**, manter tela ligada e **Fechar jogo**. O menu
    pausa o jogo enquanto está aberto; o **X** fecha o menu. O menu é rolável
    com inércia, tem letras maiores, barra de rolagem e obedece ao
    `game_settings.ini` em `Documents/NUN Recomp`.
- **Dados do jogo:** ficam na pasta pública e visível **`Documents/NUN Recomp`**
  (`jogo.iso`, `SLES_556.05`, `patches.txt`, `recompiled.txt`, `memcard.ps2`,
  `states/`, `game_settings.ini`, `recomp.log` e, opcionalmente, `ntsc_data/`
  gerado localmente a partir da ISO japonesa). O app pede acesso aos arquivos
  (Android 11+: Acesso a todos os arquivos; Android 10: permissão de
  armazenamento) para criar e usar a pasta em todas as versões suportadas.
  Também é possível usar `scripts/android/install_android.sh`/adb em
  desenvolvimento.
- Guia completo (arquitetura, build, menu, logs, comparação de desempenho e
  solução de problemas): [docs/android.md](docs/android.md).

Comandos resumidos de build:

```bash
# 1) biblioteca GSdx do serviço :gs (GPL-3.0, processo separado)
ARMSX2_DIR=/caminho/ARMSX2-master scripts/android/build_android_gsrunner.sh

# 2) APK release (sem libwgpu_native)
PS2_SDL2_DIR=/caminho/SDL2-2.30.11 \
scripts/android/build_android.sh

# 3) instalar APK e enviar dados do jogo via adb
scripts/android/install_android.sh
```

### Build web (opcional)

O motor também gera a versão de navegador (WebGPU). O pipeline genérico é
descrito em [docs/architecture.md](docs/architecture.md):

```bash
scripts/port.sh naruto /caminho/Naruto5.iso
python3 scripts/serve.py build/web-naruto games/naruto/disc.iso
# abra http://localhost:8620/
```

## Estrutura do projeto

```text
├── android/              app Android (Gradle + Java + CMake/NDK)
├── assets/               ícone do aplicativo
├── cmake/                helpers de build
├── config/               patches de referência (PAL→NTSC e widescreen)
├── docs/                 documentação por plataforma e desenvolvimento
├── host/                 executável nativo, janela SDL e ponte Android/JNI
├── menu/                 definição do Recomp Settings
├── patches/              patches de código do PCSX2/GSdx e ARMSX2
├── recomp/               recompilador estático MIPS (eerecomp/vurecomp) e backend ARM64 Bunshin64
├── runtime/              runtime PS2 (EE, IOP, VU, GS, SPU2, IPU)
├── scripts/              pipeline de portabilidade/build
│   ├── android/          build do APK, GSdx Android e instalação adb
│   └── dev/              utilitários de investigação de assets
├── web/                  shell e runtime da versão de navegador
├── CHANGELOG.md          histórico de mudanças
├── CREDITS.md            créditos e licenças de terceiros
├── CMakeLists.txt        build nativo e web
├── instalar.sh           instalador Linux (código-fonte)
├── jogar.sh              launcher Linux
└── desinstalar.sh        remove build e cache gerados
```

Diretórios gerados em tempo de build/uso (`build/`, `generated/`, `games/`,
`states/`, `android/.gradle/`, `android/app/.cxx/`, `android/app/build/`) não
são versionados.

## Uso e controles

- **Teclado:** setas = D-pad, `Z/X/A/S` = Cross/Circle/Square/Triangle,
  `Q/W/1/2` = L1/R1/L2/R2, `Enter/Backspace` = Start/Select.
- **Controle:** gamepads USB/Bluetooth via `SDL_GameController`.
- **Android:** botões touch na tela (D-pad em cruz estilo PS2); apenas o ícone
  translúcido de 3 barras no canto superior direito abre o Recomp Settings. O
  posicionamento dos controles é editável pelo menu (**Controles → Editar
  posição dos botões**).
- **Recomp Settings:** no desktop, renderer/API/resolução/filtro/anisotropia/FPS,
  Retime e **Game Settings → Adicionar ISO japonesa (CCS 30fps)**; no Android,
  menu moderno com rolagem suave, deslize horizontal animado entre abas, abas
  superiores reposicionadas, textos maiores, dicas totalmente visíveis com
  altura dinâmica, valores centralizados à direita, animações nos botões,
  volume do jogo, vibração única, layout dos controles, detecção de controle
  USB/Bluetooth (oculta os controles touch ao conectar; opção **Habilitar
  controles na tela**) com até **2 controles** (Jogador 1 e Jogador 2),
  escolha do controle de cada jogador em lista (mostrando o controle usado
  anteriormente e controles Bluetooth encontrados, inclusive não pareados) e
  **remapeamento de botões/gatilhos** por jogador (salvo em `[gamepad]` no
  INI), **navegação do launcher/menus/diálogos pelo controle** e
  **Select+Start** abrindo o Recomp Settings com o jogo pausado, resolução
  interna por classe de tela, proporção, filtro,
  anisotropia, **FPS 30/60/120**, Retime, overlay Completo/Compacto, aba
  **Saves** (states salvos com miniaturas), aba **Sobre** (versão, feito de fã
  para fã sem fins lucrativos, uso de IA, autor não-desenvolvedor `gmmelo`,
  GitHub e atualizador) e aba Sistema com patch CCS opcional da ISO japonesa.
  O Android roda em **NTSC 30 fps** (`--ntsc`, igual à versão japonesa). Save
  states são comprimidos com zlib (PC e Android). O app registra FPS
  baixo/variando, travamentos e crashes em
  `Documents/NUN Recomp/recomp/diagnostico.log` e mostra um aviso para cada
  nova falha (o marcador só é consumido ao exibir o popup); na primeira
  abertura há uma tela de boas-vindas e os diálogos/permissões de
  armazenamento do Android. A configuração fica em `game_settings.ini` (o app
  Android lê e grava esse INI) e nas preferências Android.

## Diagnóstico e problemas comuns

- Log principal: `games/naruto/last_run.log` (ou
  `files/recomp.log` no Android).
- Log do GSdx: `files/gsrunner.log` no Android ou saída do processo no
  desktop; procure `[gsdx] backend ready`.
- Tela preta: verifique o driver Vulkan (`vulkaninfo`) ou DirectX 12 e, em
  notebooks com GPU híbrida, force a GPU dedicada (`DRI_PRIME=1 ./jogar.sh` no
  Linux).
- Build lenta/antiga: remova `build/` e rode `./instalar.sh` novamente
  (Linux); no Windows, use `--clean`.
- Mais detalhes: [docs/linux.md](docs/linux.md),
  [docs/windows.md](docs/windows.md), [docs/android.md](docs/android.md).

## Documentação

- [docs/instalacao.md](docs/instalacao.md) — releases, toolchain, requisitos
  e instalação a partir do código-fonte
- [docs/licenses.md](docs/licenses.md) — licenças das ferramentas/componentes
  e obrigações da GPL-3.0
- [docs/linux.md](docs/linux.md) — instalação e build no Linux
- [docs/windows.md](docs/windows.md) — uso e desenvolvimento no Windows
- [docs/android.md](docs/android.md) — arquitetura, build e uso no Android
- [docs/architecture.md](docs/architecture.md) — notas técnicas do motor
- [docs/development/MODS-PAUSE.md](docs/development/MODS-PAUSE.md) —
  investigação do menu de pausa/assets (desenvolvimento)

## Licença e créditos

O código original deste repositório é **MIT** (veja [LICENSE](LICENSE)). O
backend GSdx/PCSX2 e o runner Android ARMSX2 são **GPL-3.0** e rodam como
processos separados; SDL2 é zlib, wgpu-native é MIT/Apache-2.0, Zig é MIT,
Python é PSF-2.0, CMake/Ninja e as bibliotecas auxiliares mantêm suas próprias
licenças. Resumo completo em [docs/licenses.md](docs/licenses.md) e
[CREDITS.md](CREDITS.md).
