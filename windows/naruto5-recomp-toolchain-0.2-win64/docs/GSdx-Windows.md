# Guia: GSdx no Windows (usar e recompilar)

O **GSdx** é o renderer padrão do recomp. O pacote Windows já inclui o runner
em `toolchain\gsdx\`:

```text
<instalação>\toolchain\gsdx\pcsx2-gsrunner.exe
<instalação>\toolchain\gsdx\*.dll          (runtime do PCSX2)
<instalação>\toolchain\gsdx\D3D12\...
<instalação>\toolchain\gsdx\resources\...
```

**Para jogar não precisa compilar nada.** Basta ter um driver **DirectX 12**
(Windows) ou **Vulkan** (Linux) funcionando e abrir o jogo (Renderer = GSdx é
o padrão).

Este guia serve para:

- conferir/forçar o renderer;
- **recompilar** o runner (atualizar o PCSX2, gerar em outro PC, ou se o
  binário incluído não abrir no seu Windows);
- resolver problemas.

Se o runner não estiver presente ou não abrir, o jogo cai automaticamente no
**WebGPU** interno, que é bem mais lento. O log mostra:

```text
[gsdx] backend binary not found (set PS2_GS_BACKEND_BIN); using software GS
```

---

## Resumo

**Só para jogar:**

1. Tenha um driver **DirectX 12** (ou Vulkan) atualizado.
2. Abra o jogo normalmente (`jogar.bat`).
3. Confira `[gsdx] backend ready` em `games\naruto\last_run.log`.

**Só se precisar recompilar o runner:**

1. Instale o **Visual Studio 2022** com “Desenvolvimento para desktop com C++”.
2. Instale **CMake** e **Git**.
3. Tenha o **checkout completo do projeto** (com `third_party/pcsx2` e submódulos).
4. Rode `scripts\build_gsdx_backend_win.ps1` com `-Out` para `toolchain\gsdx`.
5. Abra o jogo e confira `[gsdx] backend ready` no log.

---

## 1. Pré-requisitos

| Item | Detalhe |
|---|---|
| Sistema | Windows 10/11 x64 |
| GPU | Driver **DirectX 12** ou **Vulkan** atualizado (AMD, NVIDIA ou Intel) |
| Visual Studio | 2022 (Community basta) com a carga **“Desenvolvimento para desktop com C++”** |
| CMake | 3.25 ou mais novo, com “Add CMake to the system PATH” |
| Git | Git for Windows (necessário para os submódulos e para aplicar o patch) |
| Projeto | Checkout completo, com `third_party/pcsx2` e submódulos baixados |
| Disco | ~10–15 GB livres para a build do PCSX2 |
| Tempo | Primeira build: ~30–60 min (depois é incremental) |

### 1.1 Instalar o Visual Studio 2022

1. Baixe em <https://visualstudio.microsoft.com/vs/community/>.
2. No **Visual Studio Installer**, clique em **Modificar** (ou instale).
3. Marque a carga de trabalho:
   - **Desenvolvimento para desktop com C++**
4. Em **Componentes individuais**, confirme que estão presentes:
   - **MSVC v143 – VS 2022 C++ x64/x86 build tools**
   - **Windows 10 SDK** ou **Windows 11 SDK**
5. Conclua a instalação.

> Não precisa da carga “Desenvolvimento para desktop com .NET” nem da
> “Desenvolvimento web”. O build do PCSX2 usa MSVC + Windows SDK.

### 1.2 Instalar CMake e Git

- **CMake**: <https://cmake.org/download/> — marque a opção de adicionar ao
  `PATH`.
- **Git**: <https://git-scm.com/download/win> — padrão já adiciona ao `PATH`.

Abra um terminal novo e confira:

```powershell
cmake --version
git --version
```

Se algum não for reconhecido, reinstale marcando a opção de `PATH` ou use o
**“x64 Native Tools Command Prompt for VS 2022”** (Menu Iniciar), que já traz
o compilador no `PATH`.

---

## 2. Obter o projeto completo

O script precisa de `third_party/pcsx2` (o código-fonte do PCSX2) e dos
submódulos. **A pasta instalada pelo pacote não tem `third_party/`**, então
use o checkout do projeto.

```powershell
git clone <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp
git submodule update --init --recursive
```

Se você já tem o projeto:

```powershell
cd C:\caminho\ps2-web-recomp
git pull
git submodule update --init --recursive
```

Confira se o arquivo existe:

```powershell
Test-Path third_party\pcsx2\pcsx2-gsrunner\Main.cpp
```

Deve responder `True`.

> Se você só tem o ZIP do projeto (sem `.git`), ainda é possível, mas o
> `git submodule` não funciona. Nesse caso baixe também o PCSX2 na mesma
> revisão usada pelo projeto e passe `-Pcsx2Src` (veja a seção 4).

---

## 3. Abrir o terminal certo

O mais seguro é usar o **“x64 Native Tools Command Prompt for VS 2022”**:

1. Menu Iniciar → digite `x64 Native Tools`.
2. Abra o **x64 Native Tools Command Prompt for VS 2022**.
3. Entre na pasta do projeto:

```bat
cd /d C:\caminho\ps2-web-recomp
```

Se preferir PowerShell normal, tudo bem, desde que `cmake`, `git` e o MSVC
estejam no `PATH`. Para testar o compilador:

```powershell
cl
```

Deve mostrar a versão do MSVC (não “comando não encontrado”).

---

## 4. Rodar o script de build

Na raiz do projeto:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1
```

O `-ExecutionPolicy Bypass` evita o erro de política de execução do
PowerShell. O script vai:

1. conferir se o patch `patches\pcsx2-gsdx-backend.patch` já foi aplicado
   (se não, aplica com `git apply`);
2. configurar o CMake com o gerador **Visual Studio 17 2022**;
3. compilar o alvo `pcsx2-gsrunner`;
4. copiar o resultado para:

```text
build\native-naruto\gsdx\pcsx2-gsrunner.exe
build\native-naruto\gsdx\resources\
```

### Opções úteis

```powershell
# Limpar a build anterior e começar do zero
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 -Clean

# Gerar direto na pasta da instalação do jogo (recomendado se você usa o pacote)
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Out "C:\caminho\da\instalacao\toolchain\gsdx"

# Usar um checkout externo do PCSX2 (mesma revisão/patch do projeto)
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Pcsx2Src "C:\caminho\pcsx2" -Out "C:\caminho\da\instalacao\toolchain\gsdx"

# Escolher outra pasta de build (se o caminho padrão tiver problema)
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -BuildDir "D:\build-pcsx2"
```

Parâmetros completos:

| Parâmetro | Padrão | Para que serve |
|---|---|---|
| `-Configuration` | `Release` | `Release`, `Devel` ou `Debug` |
| `-Generator` | `Visual Studio 17 2022` | Gerador do CMake |
| `-BuildDir` | `build\pcsx2-gsdx-win` | Onde o CMake compila |
| `-Out` | `build\native-naruto\gsdx` | Onde o runner é instalado |
| `-Pcsx2Src` | `third_party\pcsx2` | Checkout alternativo do PCSX2 |
| `-Clean` | desligado | Apaga a pasta de build antes |

### O que é “sucesso”

No fim deve aparecer algo como:

```text
== instalado: C:\...\build\native-naruto\gsdx\pcsx2-gsrunner.exe
   (GPL-3.0; sem este arquivo o recomp usa o raster por software/WebGPU)
```

E os arquivos devem existir:

```powershell
Get-Item build\native-naruto\gsdx\pcsx2-gsrunner.exe
Get-ChildItem build\native-naruto\gsdx\resources | Select-Object -First 5
```

O `.exe` tem dezenas de MB e a pasta `resources` contém
`GameIndex.yaml`, `RedumpDatabase.yaml`, shaders etc.

---

## 5. Usar na instalação do jogo

> O pacote oficial já vem com `toolchain\gsdx\` preenchido. Esta seção vale
> apenas quando você recompila o runner (atualização, outro PC, etc.).

Há dois jeitos:

### A. Gerar direto na instalação (mais simples)

Rode o script com `-Out` apontando para a pasta da instalação:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Out "C:\Naruto5Recomp\toolchain\gsdx"
```

Troque `C:\Naruto5Recomp` pela pasta onde o instalador colocou o jogo.

### B. Copiar depois de compilar

Se já compilou no checkout do projeto:

```powershell
$dst = "C:\Naruto5Recomp\toolchain\gsdx"
New-Item -ItemType Directory -Force -Path $dst | Out-Null
Copy-Item -Recurse -Force build\native-naruto\gsdx\* $dst
```

A pasta `toolchain\gsdx\` é **preservada pelo desinstalador**. Também é aceita
a pasta `build\native-naruto\gsdx\` da instalação, mas ela é apagada pelo
`desinstalar`.

Estrutura final esperada dentro da instalação:

```text
<instalação>\
  build\native-naruto\ps2run.exe        (o jogo)
  toolchain\gsdx\pcsx2-gsrunner.exe     (o runner do GSdx)
  toolchain\gsdx\*.dll                  (runtime do PCSX2)
  toolchain\gsdx\D3D12\...              (D3D12Core, se presente)
  toolchain\gsdx\resources\...          (shaders/dados do PCSX2)
```

---

## 6. Testar

1. Abra o jogo pelo atalho ou por `jogar.bat`.
2. Abra o log:

```text
<instalação>\games\naruto\last_run.log
```

3. Procure por estas linhas:

```text
[gsdx] backend ...\toolchain\gsdx\pcsx2-gsrunner.exe (upscale 3x, ...)
[gsdx] backend ready (320x240)
```

Se aparecer `backend ready`, o GSdx está renderizando. Se aparecer
`backend binary not found`, o jogo não achou o `.exe` (caminho errado ou build
não copiada).

### Conferir/forçar no menu

No jogo, abra **Recomp Settings** e veja **Renderer**:

- `GSdx` — padrão; usa o runner.
- `WebGPU` — fallback interno; aplique e **reinicie** o jogo.

A troca vale no próximo início. Pela linha de comando/ambiente:

```bat
set PS2_GS_BACKEND=gsdx
set PS2_GS_BACKEND=software
```

Para ver os logs internos do PCSX2 (diagnóstico):

```bat
set PS2_GS_BACKEND_LOG=1
jogar.bat
```

Sem essa variável, a saída do runner vai para o “nulo” para não poluir o log.

---

## 7. Problemas comuns

| Sintoma | Causa provável | Solução |
|---|---|---|
| `cl` não encontrado | Terminal sem o MSVC | Use o “x64 Native Tools Command Prompt for VS 2022” |
| `cmake` não encontrado | CMake sem PATH | Reinstale marcando PATH ou use o terminal do VS |
| CMake não acha um pacote (`plutovg`, `plutosvg`, `rapidyaml`, `ECM`...) | Submódulos/dependências do PCSX2 incompletos | Rode `git submodule update --init --recursive`; se persistir, compile as dependências como no build oficial do PCSX2 |
| `git apply` falha | Árvore do PCSX2 já modificada ou revisão diferente | `git -C third_party\pcsx2 checkout -- .` e rode de novo; ou use a revisão correta do PCSX2 |
| `pcsx2-gsrunner.exe não encontrado na build` | A compilação falhou antes | Leia as mensagens acima do erro; rode com `-Clean` |
| Build trava/cai | Falta de RAM/disco ou antivírus | Feche programas, libere espaço, adicione exclusão no Defender |
| `Failed to map the shared frame buffer` / `GIF ring` | Versão do runner diferente do protocolo | Recompile com o patch do projeto (mesma revisão) |
| `backend binary not found` no log | `.exe` não está em `toolchain\gsdx` nem em `build\native-naruto\gsdx` | Copie a pasta gerada para o lugar certo |
| `no Vulkan device` / tela preta | Driver Vulkan | Atualize o driver da GPU; teste com `vulkaninfo` |
| Jogo abre mas continua lento | Renderer = WebGPU | Menu Renderer = GSdx e reinicie; confirme `backend ready` no log |

### Se precisar “resetar” o PCSX2 para aplicar o patch de novo

```powershell
cd third_party\pcsx2
git checkout -- .
cd ..\..
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 -Clean
```

Isso descarta alterações locais no PCSX2. O script reaplica o patch do projeto.

---

## 8. Enviar o resultado para integrar ao pacote

Se quiser que o `.exe` passe a acompanhar o instalador Windows:

1. Gere o runner (seção 4).
2. Compacte **a pasta inteira**:

```powershell
Compress-Archive -Path build\native-naruto\gsdx\* `
  -DestinationPath pcsx2-gsrunner-win64.zip -Force
```

3. Envie o `.zip` (ou copie a pasta para o projeto e informe o caminho).
4. Inclua também a revisão usada:

```powershell
git -C third_party\pcsx2 rev-parse --short HEAD
```

Com isso eu:

- copio `pcsx2-gsrunner.exe` + `resources\` para
  `dist\windows\...\toolchain\gsdx\`;
- regero o `.7z`, o instalador `.exe` e o `SHA256SUMS-0.2`;
- atualizo as notas e faço o commit/tag.

> **Licença:** o runner é GPL-3.0 (PCSX2 + `patches/pcsx2-gsdx-backend.patch`).
> O recomp continua MIT. Ao distribuir o binário, a fonte correspondente é o
> PCSX2 na revisão indicada + o patch do projeto.

---

## 9. Referência rápida

```powershell
# 1. Pré-requisitos (uma vez)
#    Visual Studio 2022 + carga C++, CMake e Git

# 2. Checkout
git clone <URL> ps2-web-recomp
cd ps2-web-recomp
git submodule update --init --recursive

# 3. Build + instalação direto na pasta do jogo
powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1 `
  -Out "C:\Naruto5Recomp\toolchain\gsdx"

# 4. Verificar
Get-Item "C:\Naruto5Recomp\toolchain\gsdx\pcsx2-gsrunner.exe"

# 5. Jogar e conferir o log
#    <instalação>\games\naruto\last_run.log  ->  [gsdx] backend ready
```

Se algo falhar, guarde a saída completa do PowerShell e o
`games\naruto\last_run.log`.

## GSdx API (Windows)

O Windows usa **D3D12** por padrão. Se o device falhar, o jogo tenta **D3D11**
e depois **Vulkan** automaticamente (só quando a API está em Auto). A
apresentação DirectX 12 também cai para o backend padrão da plataforma se não
conseguir criar o device, em vez de ir para o blit por software.

No jogo: **Recomp Settings > API** = Auto / D3D12 / D3D11 / Vulkan.

O PCSX2 2.x tem **D3D11, D3D12, OpenGL e Vulkan**; não tem D3D9/D3D10.

O runner deve ser compilado da revisão **0ccef7d** (`third_party/pcsx2` do
projeto), não da 8f1: a 8f1 era mais lenta nos nossos testes. O Vulkan no
Windows/AMD (LLPC) também pode ser mais lento que D3D12/D3D11; por isso o
padrão deixou de ser Vulkan.

## MTVU / VU thread (importante)

No Windows, **MTVU = On** deixa o thread VU1 ocioso enquanto o EE espera o
handoff (`sync_vu_thread` / `wait_for_work`); cenas 3D caem para ~30 fps.
**MTVU = Off** mantém 60 fps, inclusive em batalha. No Linux não há essa
regressão, mas Off também é o padrão mais seguro. On continua disponível no
menu.

`PS2_PERF=1`/`PS2_VU_STATS=1` adicionam overhead e só imprimem no fechamento
limpo; os launchers deixam desligados. Use só para diagnóstico.

## Apresentação e API única

O menu tem uma única opção **API**, que controla o **GSdx** (PCSX2) e a
apresentação wgpu ao mesmo tempo: Auto/D3D12/D3D11/Vulkan.

- **Auto** usa o padrão da plataforma (D3D12 no Windows, Vulkan no Linux).
- **D3D12/D3D11** usam o DirectX do GSdx com apresentação **DirectX 12**.
- **Vulkan** usa Vulkan nos dois.

A antiga opção **Graphic API** foi removida para não duplicar. O DirectX
continua disponível. O runner GSdx e a apresentação DX12 usam o
`dxcompiler.dll` incluído no pacote.

Se algum driver mostrar artefatos nos contornos de textos 2D com D3D12,
selecione **API = Vulkan**. Configuração recomendada: `renderer = GSdx`,
`gsdx_api = Auto` (ou `D3D12`), `mtvu = Off`.

## Resolução acima de 1080p

O GSdx e o WebGPU usam a escala nativa do PCSX2: **720p/900p = 2x, 1080p = 3x,
1440p = 4x, 4K = 6x** (3072x2688). A corrupção acima de 1080p vinha do
caminho **D3D12**, que aceitava retângulos de upload fora da textura
(`CopyTextureRegion`/`Map`); isso removia o device e deixava a tela
travada/corrompida. O patch `patches/pcsx2-d3d12-upscale-guard.patch` (já
incluído no patch principal) valida esses retângulos em `GSTexture12.cpp` e
no readback (`GSDownloadTexture12`), como o renderer Vulkan já fazia.

O pacote Windows agora traz o **runner recompilado com esse guard**; 1440p/4K
funcionam no **D3D12** normalmente. Se o seu driver ainda mostrar artefatos
em 4x/6x, selecione **API = Vulkan** no menu. Para recompilar o runner:
`scripts\build_gsdx_backend_win.ps1` (aplica o patch do guard se a árvore
ainda não o tiver).

Em janela, a superfície é limitada à área útil do desktop; para 4K real use
tela cheia (F11), que troca o modo de vídeo.

## Menu do Master Mode (GSdx)

O runtime identifica a cena 4 (mundo do Master Mode e seu pause) por
`0x617D00`/`0x617D0C`. A dica de recomp **não aparece** nessa cena; o
RECOMP SETTINGS abre com **Select+Start** (Backspace+Return no teclado,
Back+Start no controle), tanto no mundo quanto no pause. O Mode Select
continua com A/□ e a dica “OPÇÕES”.

O aviso desenhado pelo jogo, `Botón START : Abrir menú`, também foi removido:
o runtime reescreve o upload PSMT8 512x256 em `0x3E00` e zera as duas tarjas
de texto da textura do HUD antes de enviá-la ao GSdx (e no shadow do
renderer de software).

## Troca de renderer/API em tempo real

Não é uma troca in-place: a API é criada quando o processo `pcsx2-gsrunner`
inicia. Ao aplicar Renderer ou API no menu, o runtime:

1. grava a escolha em `game_settings.ini`;
2. salva o estado da máquina + VRAM em `states/recomp_restart.ps2`;
3. encerra o backend e re-executa o jogo com a nova API/renderer;
4. recarrega o estado salvo.

A transição leva ~1–2 s (tela preta). A troca de resolução em si é ao vivo
(o runner já tem os guards de 4x/6x); o restart só acontece ao mudar
Renderer/API. Para forçar outro backend sem o menu, use
`PS2_GS_RENDERER`/`PS2_GS_BACKEND` no launcher.

## ISO extraída em pasta

`--disc` aceita uma pasta extraída da ISO (com `DATA/`, `PRG/`, `MODULES/`).
O runtime atribui LSNs sintéticos e lê os arquivos reais, então dá para editar
assets/scripts fora da ISO. No Windows, edite `iso_path.txt` (ou passe a pasta
em `jogar.bat`) para apontar para a pasta; no Linux, `jogar.sh /pasta/iso`.
`scripts/disc.py` e os instaladores também aceitam a pasta como origem.

O menu de pausa fica em `DATA/DATA.CVM` (ROFS com streams gzip): `home.ccs`
(menu principal), `continue.ccs`, `maptip.ccs`, `mapsel1.ccs` e `modesel1.ccs`.
Use `python scripts/cvm.py list DATA.CVM` / `extract DATA.CVM pasta home` para
inspecionar. O jogo lê o `DATA.CVM` inteiro; para trocar um `.ccs` é preciso
reempacotar o CVM (o script extrai, não reempacota).

O FPS do menu é a taxa **apresentada**. Com Retime Off (jogo nativo a 30 fps) o
padrão é 30, então o MSI Afterburner lê 30; o retime de 60 fps usa 60 e o 120
fica para monitores de alta taxa. O título mostra `FPS Lógica` e `FPS Render`.

## Build do `ps2run.exe` para o Windows

O instalador compila o jogo **na máquina Windows** com o Zig do pacote. Esse é o
build recomendado.

O cross-build feito no Linux (`zig c++ -target x86_64-windows-gnu`) gera um
binário com o mesmo código, mas o pause do Master Mode fica bem mais lento.
Para o pacote/entrega, use o `ps2run.exe` compilado no Windows; não substitua
pelo cross-build do Linux.

