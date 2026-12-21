# Windows x64 — uso, build e GSdx

Este guia cobre o pacote pronto e o desenvolvimento a partir do código-fonte.
O pacote de release é o caminho recomendado para jogar: ele inclui Zig, Python,
SDL2, wgpu-native e o runner GSdx.

## 1. Jogar com o pacote pronto

1. Baixe `naruto5-recomp-setup-0.3-win64.exe` ou o `.7z` portátil na aba de
   releases do projeto: <https://github.com/gmmelo127/NUN5-Recomp/releases>.
2. Execute o instalador (ou extraia o `.7z` e rode `instalar.bat`).
3. Escolha a pasta de instalação e a ISO legal do jogo.
4. Aguarde a compilação terminar; use o atalho criado ou `jogar.bat`.

Requisitos: Windows 10/11 x64, driver **DirectX 12** ou **Vulkan** atualizado e
uma ISO do jogo (`SLES-55605`). Confirme no log
`games\naruto\last_run.log`:

```text
[gsdx] backend ...\toolchain\gsdx\pcsx2-gsrunner.exe (upscale 2x, ...)
[gsdx] backend ready (320x240)
```

Se o runner não existir ou falhar, o jogo usa o renderer WebGPU interno
(`[gsdx] backend binary not found ... using software GS`), bem mais lento.

### Menu e opções úteis

- **Recomp Settings:** no Mode Select abra com **A/Quadrado**; no Master Mode
  use **Select+Start** (`Backspace+Return` no teclado ou `Back+Start` no
  controle). No controle touch Android, use o botão Quadrado/Select+Start.
- **Renderer:** GSdx (padrão) ou WebGPU (fallback). Trocar reinicia o processo
  e salva o estado em `states/recomp_restart.ps2`.
- **API:** Auto / D3D12 / D3D11 / Vulkan. Auto usa D3D12 e tenta D3D11/Vulkan
  se o device falhar. O runner incluso usa o PCSX2 + patches do repositório.
- **Resolução e desempenho:** o upscale interno é limitado pela altura que
  cabe na tela; em painel 1080p, 1440p/4K não renderizam acima de 3x. Um
  fallback adaptativo reduz o upscale interno se o backend não sustentar 30
  capturas/s, mantendo a resolução de apresentação.
- **MTVU:** no Windows o padrão é **Off**; On pode adicionar latência no
  handoff da VU1 em cenas 3D.
- **Comandos de diagnóstico:** `PS2_STATS=1` imprime desempenho no log;
  `PS2_LOOP_STATS=1`/`PS2_PERF=1` adicionam overhead e são só para
  diagnóstico. `PS2_GS_BACKEND=software` força o renderer WebGPU.

## 2. Compilar a partir do código-fonte

O repositório de código não inclui o toolchain pronto. São necessários:

- Windows 10/11 x64;
- Visual Studio 2022 com **Desenvolvimento para desktop com C++** (MSVC v143 +
  Windows SDK);
- CMake 3.25+ e Git;
- Python 3;
- Zig (para o build cruzado de `ps2run.exe`) e pacotes SDL2/wgpu-native, ou o
  diretório `toolchain/` extraído de um pacote de release;
- checkout com submódulos: `git submodule update --init --recursive`.

Use o **x64 Native Tools Command Prompt for VS 2022** e confira `cl`, `cmake`
e `git`. Para gerar o C++ do jogo e compilar o runner nativo:

```powershell
git clone --recurse-submodules <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp

python scripts\port_win.py naruto "C:\caminho\jogo.iso" `
  --toolchain "C:\caminho\toolchain" `
  --pnach "config\PALtoNTSC_fixed.pnach" --pnach-section "NTSC Video Mode"
```

O script extrai a ISO, aplica os patches, gera o C++, compila `ps2run.exe`
com `scripts/build_win.py` e grava os logs em `games\naruto\`. Para builds
incrementais, rode apenas o `build_win.py` apontando `--root`, `--generated`,
`--out`, `--zig`, `--sdl2` e `--wgpu` (veja `scripts/build_win.py --help`).

**Saves individuais (.psu/.cbs/.max):** o projeto inclui a ferramenta
`ps2save-import`, que insere saves `.psu`, `.cbs` e `.max` no Memory Card
(`games\naruto\memcard.ps2`, com backup `.bak` e preservando outros saves):

```powershell
build\native-naruto\ps2save-import.exe --memcard games\naruto\memcard.ps2 "C:\caminho\save.max"
```

Ela é compilada pelo build CMake do projeto (alvo `ps2save-import`).

## 3. Recompilar o backend GSdx no Windows

O runner GSdx (`pcsx2-gsrunner.exe`) é um processo separado GPL-3.0. Para
recompilar:

1. Tenha o checkout com `third_party/pcsx2` e submódulos atualizados.
2. Instale Visual Studio 2022 (carga C++), CMake e Git.
3. No terminal x64 Native Tools:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1
```

O script aplica `patches\pcsx2-gsdx-backend.patch` se necessário, configura o
CMake, compila o alvo `pcsx2-gsrunner` e instala em
`build\native-naruto\gsdx\` (`pcsx2-gsrunner.exe` + `resources\`). Opções
úteis:

```powershell
# build limpa
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 -Clean

# instalar direto em outra pasta (ex.: toolchain\gsdx do pacote)
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Out "C:\caminho\da\instalacao\toolchain\gsdx"

# usar checkout externo do PCSX2
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Pcsx2Src "C:\caminho\pcsx2" -Out "C:\caminho\da\instalacao\toolchain\gsdx"
```

Parâmetros principais: `-Configuration` (`Release`), `-Generator`
(`Visual Studio 17 2022`), `-BuildDir` (`build\pcsx2-gsdx-win`), `-Out`
(`build\native-naruto\gsdx`), `-Pcsx2Src` (`third_party\pcsx2`) e `-Clean`.

## 4. Solução de problemas

| Sintoma | Causa provável | Solução |
| --- | --- | --- |
| `cl` não encontrado | Terminal sem MSVC | Use o “x64 Native Tools Command Prompt for VS 2022” |
| `cmake`/`git` não encontrado | Fora do PATH | Reinstale marcando PATH ou use o terminal do VS |
| `python` não encontrado | Python fora do PATH | Instale Python 3 marcando “Add to PATH” |
| Build do GSdx falha por dependências | Submódulos do PCSX2 incompletos | `git submodule update --init --recursive`; atualize CMake/VS |
| `backend binary not found` | Runner fora do caminho | Copie `pcsx2-gsrunner.exe` + `resources/` para `toolchain\gsdx\` |
| Tela preta / `no Vulkan device` | Driver D3D12/Vulkan ausente | Atualize o driver; teste `vulkaninfo`; alterne a API no menu |
| Artefatos em textos 2D no D3D12 | Driver DirectX | Selecione **API = Vulkan** no Recomp Settings |
| Jogo lento | Renderer WebGPU ou aniso/resolução alta | Confirme `[gsdx] backend ready`; reduza AA/aniso/resolução |
| Instalação lenta na primeira vez | Compilação única do jogo | Aguarde o console de build; builds seguintes são incrementais |

Para apagar a build sem tocar na ISO/saves, use `desinstalar.bat` (ou remova
`build\` manualmente). Logs úteis: `games\naruto\last_run.log` e
`games\naruto\explore.log`.
