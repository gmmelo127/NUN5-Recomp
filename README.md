# NUN5-Recomp

Recompilação estática de **Naruto Shippuden: Ultimate Ninja 5** (`SLES-55605`,
PlayStation 2) para Linux, Windows, Android e web. O código MIPS da Emotion
Engine é traduzido para C++ e compilado nativamente; o restante do console
(VU1, GS, IOP, SPU2, IPU) é implementado no runtime.

> **Legal:** este repositório não contém ISO, ELF, código gerado, texturas,
> áudio ou qualquer outro dado do jogo. Use apenas uma cópia legal da sua ISO.

## Versão e documentação

- **Versão publicada: [0.2](https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.2)**,
  com melhorias em desenvolvimento no código (porte Android arm64, correção da
  velocidade das animações e desempenho acima de 720p).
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
[v0.2](https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.2)).
Guia comparativo de releases, toolchain e código-fonte:
[docs/instalacao.md](docs/instalacao.md).

- **Windows 10/11 x64:** execute `naruto5-recomp-setup-0.2-win64.exe` ou
  extraia o `.7z` e rode `instalar.bat`. O pacote já inclui Zig, Python, SDL2,
  wgpu-native e o backend GSdx.
- **Linux x86_64:** extraia `naruto5-recomp-toolchain-0.2-linux-x86_64.tar.xz`
  e rode `./instalar.sh /caminho/Naruto5.iso`; depois `./jogar.sh`.
  Guia completo: [docs/linux.md](docs/linux.md).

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

O app Android usa SDL2, apresentação wgpu e o backend GSdx ARM64/Vulkan do
ARMSX2 como processo auxiliar, com fallback para o renderer WebGPU interno.
Inclui overlay de performance, botões touch customizáveis e acesso ao Recomp
Settings pelos controles na tela.

- Build do APK, backend GSdx e instalação dos dados via adb:
  [docs/android.md](docs/android.md).
- Comandos resumidos:

```bash
# 1) backend GSdx (opcional se já houver android/app/src/main/jniLibs/arm64-v8a/libgsrunner.so)
ARMSX2_DIR=/caminho/ARMSX2-master scripts/android/build_android_gsrunner.sh

# 2) APK release
PS2_SDL2_DIR=/caminho/SDL2-2.30.11 \
PS2_WGPU_DIR=/caminho/wgpu-android \
scripts/android/build_android.sh

# 3) instalar APK e enviar SLES_556.05 / jogo.iso / patches / memcard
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
├── recomp/               recompilador estático MIPS (eerecomp/vurecomp)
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
- **Android:** botões touch na tela; arraste no modo EDITAR; ocultar deixa
  apenas o ícone translúcido de 3 barras para reabrir. O Recomp Settings abre
  com Quadrado no Mode Select, Select+Start no Master Mode e pode ser navegado
  pelos botões touch.
- **Recomp Settings:** renderer (GSdx/WebGPU), API, resolução, filtro,
  anisotropia, FPS e Retime; a configuração é salva em `game_settings.ini`.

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
