# Guia de instalação — releases, toolchain e código-fonte

Este guia explica as três formas de obter o jogo, o que cada pacote contém e
quais são os requisitos. Nenhuma delas inclui a ISO, o ELF ou código gerado do
jogo: use sempre uma cópia legal da sua ISO (`SLES-55605`).

## Resumo rápido

| Forma | Para quem | Precisa compilar? | Onde obter |
| --- | --- | --- | --- |
| **Release pronta** | jogar no Windows/Linux/Android | não instala compilador; o instalador/app gera o código do jogo uma vez | aba **Releases** no GitHub |
| **Toolchain portátil** | usar em outra pasta/aparelho ou diagnosticar | compila o jogo com o Zig/Python incluídos (Windows) | arquivo `.7z`/`.tar.xz` na aba Releases |
| **Código-fonte** | desenvolver, Android ou builds customizadas | sim | este repositório |

Links diretos da versão publicada:

- Releases: <https://github.com/gmmelo127/NUN5-Recomp/releases>
- Release 0.3 (Windows, Linux e Android): <https://github.com/gmmelo127/NUN5-Recomp/releases/tag/v0.3>

## 1. Releases (jogar sem configurar ambiente)

### Windows 10/11 x64

1. Baixe `naruto5-recomp-setup-0.3-win64.exe` (instalador) ou
   `naruto5-recomp-toolchain-0.3-win64.7z` (portátil).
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

1. Baixe `naruto5-recomp-toolchain-0.3-linux-x86_64.tar.xz`.
2. Extraia e execute o instalador:

```bash
tar -xJf naruto5-recomp-toolchain-0.3-linux-x86_64.tar.xz
cd naruto5-recomp-toolchain-0.3-linux-x86_64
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

### Android arm64

1. Baixe `naruto5-recomp-0.3-android-arm64.apk` na release 0.3.
2. Instale o APK (Android 10+ arm64) e abra **NUN Recomp**.
3. Conceda o acesso aos arquivos e toque em **ADICIONAR ISO** para preparar o
   jogo em `Documents/NUN Recomp` — a recompilação acontece no próprio
   aparelho. Opcionalmente, adicione a ISO japonesa pelo menu para atualizar
   apenas as animações CCS de 30 fps dos ultimate jutsus.
4. O APK não contém ISO, ELF, código derivado do jogo nem save states; o
   backend GSdx ARM64/Vulkan do ARMSX2 (`libgsrunner_direct.so`, GPL-3.0) roda
   em processo separado `:gs`.

### Verificar integridade

Cada release publica um arquivo `SHA256SUMS-0.x` com todos os seus pacotes.
Para conferir:

```bash
# Linux
sha256sum -c SHA256SUMS-0.3
```

```powershell
# Windows PowerShell
Get-FileHash .\naruto5-recomp-setup-0.3-win64.exe -Algorithm SHA256
```

### Importar saves individuais do PS2 (PC)

Além da imagem completa de Memory Card, o PC aceita saves `.psu`, `.cbs` e
`.max`, inserindo-os (ou substituindo o save do mesmo jogo) no `memcard.ps2`:

```bash
# Linux (a partir da pasta do projeto)
./jogar.sh --importar-save "/caminho/save.max"
# ou direto na ferramenta:
build/native-naruto/ps2save-import --memcard games/naruto/memcard.ps2 "/caminho/save.psu"
```

No Windows, use a mesma ferramenta compilada com o projeto
(`build\native-naruto\ps2save-import.exe --memcard games\naruto\memcard.ps2
"caminho\save.cbs"`). O arquivo original do Memory Card é preservado em
`memcard.ps2.bak`; saves de outros jogos permanecem no cartão.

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

O APK da release 0.3 pode ser usado diretamente; para gerar o seu localmente,
os requisitos são: Android SDK (`platforms;android-35`, `build-tools;35.0.0`,
`cmake;3.22.1`, `ndk;27.2.12479018`), JDK 17/21, SDL2 2.30.11 e o código do
ARMSX2 para o backend GSdx no processo `:gs`
(`libgsrunner_direct.so`; sem wgpu-native). O build Android usa o
recompilador ARM64 genérico no aparelho e não inclui `generated/naruto/`.
Comandos:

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
  `/sdcard/Documents/NUN Recomp/` no Android).
- No Android, o app abre na lista de jogos e o menu nativo translúcido
  **Recomp Settings** (engrenagem ao lado do nome do jogo na lista, ou ícone de
  3 barras durante o jogo) controla resolução interna por classe de tela
  (presets acima da tela são marcados “acima da tela”), proporção de tela
  (`Auto`/`16:9`/`4:3`/`21:9`/`32:9`), filtro, anisotropia, FPS/Retime,
  controles touch, overlay Completo/Compacto, importação de save do PS2
  (`.psu`/`.cbs`/`.max` no Memory Card, imagem de Memory Card ou save state),
  limpeza de cache do aparelho,
  salvar/carregar estado e **Fechar jogo** (volta à lista sem fechar o app); o
  jogo pausa enquanto o menu está aberto. No desktop controla
  renderer/API/resolução.
- No Android, a pasta pública **`Documents/NUN Recomp`** guarda os dados do
  jogo. Sem jogo preparado, o launcher não mostra capa nem nome e oferece
  **ADICIONAR ISO**: selecione a imagem `.iso` para preparar o jogo no próprio
  aparelho, com barra de progresso e tela ligada (Android 10 pede permissão de
  armazenamento; Android 11+ pede Acesso a todos os arquivos). Em
  desenvolvimento, `scripts/android/install_android.sh`/adb também envia os
  arquivos para essa pasta.
- Para remover a build mantendo ISO, saves e memory card: `./desinstalar.sh`
  no Linux ou o desinstalador do instalador no Windows.

## 6. Licenças em resumo

O código do recomp é MIT. O backend GSdx/PCSX2 e o runner Android ARMSX2 são
GPL-3.0 e rodam como processos separados; SDL2 é zlib; wgpu-native é
MIT/Apache-2.0; Zig é MIT; Python é PSF-2.0. Os detalhes e obrigações de cada
componente estão em [docs/licenses.md](licenses.md) e [CREDITS.md](../CREDITS.md).
