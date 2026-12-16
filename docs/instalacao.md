# Guia de instalação — releases, toolchain e código-fonte

Este guia explica as três formas de obter o jogo, o que cada pacote contém e
quais são os requisitos. Nenhuma delas inclui a ISO, o ELF ou código gerado do
jogo: use sempre uma cópia legal da sua ISO (`SLES-55605`).

## Resumo rápido

| Forma | Para quem | Precisa compilar? | Onde obter |
| --- | --- | --- | --- |
| **Release pronta** | jogar no Windows/Linux | não instala compilador; o instalador gera o código do jogo uma vez | aba **Releases** no GitHub |
| **Toolchain portátil** | usar em outra pasta/aparelho ou diagnosticar | compila o jogo com o Zig/Python incluídos (Windows) | arquivo `.7z`/`.tar.xz` na aba Releases |
| **Código-fonte** | desenvolver, Android ou builds customizadas | sim | este repositório |

Links diretos da versão publicada:

- Releases: <https://github.com/gmmelo127/NUN5-Recomp/releases>
- Release 0.2: <https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.2>

## 1. Releases (jogar sem configurar ambiente)

### Windows 10/11 x64

1. Baixe `naruto5-recomp-setup-0.2-win64.exe` (instalador) ou
   `naruto5-recomp-toolchain-0.2-win64.7z` (portátil).
2. Para o instalador, execute-o e escolha a pasta de instalação e a ISO.
   Para o `.7z`, extraia em uma pasta e execute `instalar.bat`.
3. Marque o patch NTSC/60 Hz se a sua ISO for PAL (`SLES-55605`).
4. Aguarde a compilação única do jogo (o console mostra o progresso). Depois
   use o atalho criado ou `jogar.bat`.

O pacote já traz Zig, Python, SDL2/3, wgpu-native, `eerecomp.exe`,
`vurecomp.exe` e o backend GSdx (`toolchain\gsdx`). **Não é necessário**
instalar Visual Studio, CMake, Git ou Python para jogar. É preciso apenas um
driver Vulkan ou DirectX 12 atualizado. A primeira build gera os arquivos em
`games\`, `generated\` e `build\` na pasta de instalação.

Log principal: `games\naruto\last_run.log`. Guia detalhado:
[docs/windows.md](windows.md).

### Linux x86_64

1. Baixe `naruto5-recomp-toolchain-0.2-linux-x86_64.tar.xz`.
2. Extraia e execute o instalador:

```bash
tar -xJf naruto5-recomp-toolchain-0.2-linux-x86_64.tar.xz
cd naruto5-recomp-toolchain-0.2-linux-x86_64
./instalar.sh "/caminho/para/Naruto5.iso"
./jogar.sh
```

Requisitos do pacote Linux:

- driver Vulkan funcionando (Mesa/RADV, NVIDIA ou Intel);
- `g++` 13+ **ou** `clang++` 14+ (C++20 `<format>`);
- `cmake` 3.20+, `ninja` e `python3`;
- SDL2, wgpu-native, `eerecomp`, `vurecomp` e o backend GSdx já vêm no pacote.

```bash
# Debian / Ubuntu / Mint
sudo apt install g++ cmake ninja-build python3 libvulkan1 mesa-vulkan-drivers
# Fedora
sudo dnf install gcc-c++ cmake ninja-build python3 vulkan-loader mesa-vulkan-drivers
# Arch / Manjaro
sudo pacman -S gcc cmake ninja python vulkan-radeon
# openSUSE
sudo zypper install gcc-c++ cmake ninja python3 libvulkan1 Mesa-libvulkan1
```

Guia detalhado e problemas comuns: [docs/linux.md](linux.md).

### Verificar integridade

Na página da release há `SHA256SUMS-0.2`. Para conferir:

```bash
# Linux
sha256sum -c SHA256SUMS-0.2
```

```powershell
# Windows PowerShell
Get-FileHash .\naruto5-recomp-setup-0.2-win64.exe -Algorithm SHA256
```

## 2. Toolchain (pacote portátil)

O que chamamos de **toolchain** é o conjunto de ferramentas de build embutido
nos pacotes para o usuário final compilar o jogo sem baixar nada:

- **Windows (`toolchain/`):** Zig (compilador C++), Python 3.12, SDL2/SDL3,
  wgpu-native, `eerecomp.exe`, `vurecomp.exe` e `gsdx/` (runner PCSX2/GPL-3.0).
  Também inclui os arquivos de licença dos componentes (`zig/LICENSE`,
  `python/LICENSE.txt`, `sdl2/LICENSE.txt`, `gsdx/SOURCE.txt`).
- **Linux (`toolchain/`):** SDL2, wgpu-native, bibliotecas C++ auxiliares e
  `gsdx/pcsx2-gsrunner` + `resources/`. O compilador C++, CMake, Ninja e Python
  do sistema são usados para compilar o C++ gerado.

### Usar o toolchain fora do instalador

**Windows:** extraia o `.7z` para uma pasta e rode `instalar.bat`. Se quiser
gerar a build manualmente (ou em outra pasta), use o `toolchain/` extraído:

```powershell
python scripts\port_win.py naruto "C:\caminho\Naruto5.iso" `
  --toolchain "C:\caminho\do\toolchain" `
  --pnach "config\PALtoNTSC_fixed.pnach" --pnach-section "NTSC Video Mode"
```

**Linux (release):** o `instalar.sh` já usa o `toolchain/` extraído. Para
escolher outra pasta de saída, passe a ISO normalmente; os arquivos gerados
ficam em `build/native-naruto/`, `generated/naruto/` e `games/naruto/`.

O toolchain **não pode ser commitado no GitHub** por causa dos limites de
tamanho; ele é distribuído apenas nos arquivos de release.

## 3. Código-fonte (desenvolvimento)

O repositório contém apenas código original e patches; não contém toolchain,
ISO, ELF gerado ou código C++ do jogo.

### Linux (do código-fonte)

```bash
git clone --recurse-submodules <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp
# SDL2 de desenvolvimento é necessária porque a source não traz toolchain/sdl2
sudo apt install g++ cmake ninja-build python3 libsdl2-dev libvulkan1 mesa-vulkan-drivers
./instalar.sh /caminho/Naruto5.iso
./jogar.sh
```

O primeiro `scripts/setup.sh` baixa o wgpu-native e compila `eerecomp` e
`vurecomp`. O backend GSdx é opcional para compilar (precisa Clang e do
submódulo `third_party/pcsx2`); sem ele o jogo usa o WebGPU interno. Mais
detalhes em [docs/linux.md](linux.md).

### Windows (do código-fonte)

Para jogar no Windows, prefira a release pronta. Para desenvolver, instale
Visual Studio 2022 (carga C++), CMake, Git e Python 3, inicialize os submódulos
e use `scripts/port_win.py`/`scripts/build_win.py`. O guia completo, incluindo
como recompilar o backend GSdx, está em [docs/windows.md](windows.md).

### Android (arm64)

O APK não é publicado como binário pronto; ele é gerado localmente. Requisitos:
Android SDK (`platforms;android-35`, `build-tools;35.0.0`, `cmake;3.22.1`,
`ndk;27.2.12479018`), JDK 17/21, SDL2 2.30.11, wgpu-native arm64 e o código do
ARMSX2 para o backend GSdx (ou um `libgsrunner.so` próprio). Comandos:

```bash
scripts/android/build_android_gsrunner.sh   # opcional, backend GSdx
scripts/android/build_android.sh
scripts/android/install_android.sh          # instala APK e envia dados via adb
```

Guia completo, tabela de arquivos enviados ao aparelho, logs e variáveis de
ambiente: [docs/android.md](android.md).

## 4. Requisitos do jogo

- ISO legal de **Naruto Shippuden: Ultimate Ninja 5** (`SLES-55605`). O
  instalador também aceita pasta extraída com `DATA/`, `PRG/` e `MODULES/`.
- Espaço em disco para a ISO (≈1,8 GB), código gerado e build (≈1–3 GB,
  dependendo da plataforma; o toolchain Windows extraído ocupa ≈0,5 GB).
- GPU com Vulkan (Linux/Android) ou DirectX 12/Vulkan (Windows).
- Não é necessário ter o jogo original de PS2 conectado nem BIOS: o runtime
  emula o hardware e lê os arquivos da sua ISO.

## 5. Primeiro uso, logs e desinstalação

- O jogo grava `game_settings.ini`, `states/`, `games/naruto/last_run.log` e o
  memory card em `games/naruto/memcard.ps2` (ou em
  `/sdcard/Android/data/com.nun5.recomp/files/` no Android).
- No menu do jogo: **Recomp Settings** controla renderer (GSdx/WebGPU), API,
  resolução, filtro, FPS e Retime.
- Para remover a build mantendo ISO, saves e memory card: `./desinstalar.sh`
  no Linux ou o desinstalador do instalador no Windows.

## 6. Licenças em resumo

O código do recomp é MIT. O backend GSdx/PCSX2 e o runner Android ARMSX2 são
GPL-3.0 e rodam como processos separados; SDL2 é zlib; wgpu-native é
MIT/Apache-2.0; Zig é MIT; Python é PSF-2.0. Os detalhes e obrigações de cada
componente estão em [docs/licenses.md](licenses.md) e [CREDITS.md](../CREDITS.md).
