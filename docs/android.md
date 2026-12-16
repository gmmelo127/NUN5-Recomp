# Android (arm64) — build, instalação e uso

App Android local (`com.nun5.recomp`) para **Naruto Shippuden: Ultimate Ninja
5**. O APK contém o runtime C++, SDL2, a apresentação wgpu e o backend GSdx
ARM64/Vulkan do ARMSX2 (`libgsrunner.so`, GPL-3.0) como processo auxiliar. O
renderer WebGPU interno permanece como fallback.

Nenhum dado do jogo (ELF, ISO, C++ gerado ou save state) é distribuído: cada
usuário gera a build a partir da própria ISO.

## Arquitetura

```text
App (com.nun5.recomp)
├── libmain.so        SDL2 host + runtime + C++ gerado do jogo
├── libSDL2.so        janela, áudio, gamepad (SDL_GameController)
├── libwgpu_native.so apresentação wgpu (Vulkan → ANativeWindow)
├── libgsrunner.so    GSdx ARM64/Vulkan do ARMSX2 (GPL-3.0, processo separado)
└── assets/armsx2/resources/{shaders,fonts}  (extraídos no primeiro boot)
```

O runtime envia pacotes GIF/registradores GS pelo protocolo IPC (pipes +
memória compartilhada) ao GSdx, que renderiza em Vulkan e devolve quadros RGBA;
o app apenas apresenta. A reassemblagem de FMV do recomp é suportada (upload
direto de imagem + draw sintético atômico + supressão dos strips originais).

## Requisitos de build

- Android SDK com `platforms;android-35`, `build-tools;35.0.0`,
  `platform-tools`, `cmake;3.22.1` e `ndk;27.2.12479018`.
- JDK 17 ou 21.
- Fonte do SDL2 2.30.11 (`PS2_SDL2_DIR`) e release Android arm64 do
  wgpu-native v29.0.1.1 (`PS2_WGPU_DIR`).
- Fonte do ARMSX2 para o backend GSdx (`ARMSX2_DIR`), ou um
  `libgsrunner.so` já compilado.
- Código gerado do jogo em `generated/naruto/` e o ELF patchado em
  `games/naruto/patched/SLES_556.05`.

Todos os módulos nativos são linkados com suporte a páginas de 16 KB
(`-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384`).

## 1. Backend GSdx (ARMSX2)

```bash
export ANDROID_HOME="$HOME/Android/Sdk"
export ARMSX2_DIR=/caminho/ARMSX2-master
scripts/android/build_android_gsrunner.sh
```

O script aplica `patches/armsx2-android-gsrunner.patch` na árvore do ARMSX2,
baixa os submódulos do shaderc que faltam (glslang, SPIRV-Tools,
SPIRV-Headers), compila `pcsx2-gsrunner` com o NDK, instala o binário
stripped em `android/app/src/main/jniLibs/arm64-v8a/libgsrunner.so` e copia
`shaders/` e `fonts/` para `android/app/src/main/assets/armsx2/resources/`.

O patch adiciona o modo `-serve` (stream GIF/registradores via stdin + quadros
via pipe/fd compartilhado), seed sintético, cache de snapshot, upload direto
de imagem, supressão de strips de FMV e `GSgifTransferAtomic`.

Sem `libgsrunner.so` o APK ainda compila e usa o renderer WebGPU interno.

## 2. Compilar o APK

```bash
export ANDROID_HOME="$HOME/Android/Sdk"
export PS2_SDL2_DIR=/caminho/SDL2-2.30.11
export PS2_WGPU_DIR=/caminho/wgpu-android
export PS2_GENERATED="$PWD/generated/naruto"

scripts/android/build_android.sh
```

Saída: `android/app/build/outputs/apk/release/app-release.apk` (release
otimizado, assinado com a chave de debug para instalação local).

## 3. Instalar e enviar os dados do jogo

```bash
scripts/android/install_android.sh
# ou escolhendo um aparelho: scripts/android/install_android.sh <serial>
```

O script instala o APK, mantém a tela ligada via USB, cria
`/sdcard/Android/data/com.nun5.recomp/files/` e envia quando existirem:

| arquivo no PC | destino no aparelho | descrição |
| --- | --- | --- |
| `games/naruto/patched/SLES_556.05` | `SLES_556.05` | ELF patchado do jogo |
| `jogo.iso` | `jogo.iso` | imagem do disco (obrigatória) |
| `games/naruto/patches.txt` | `patches.txt` | patches de código/timing |
| `games/naruto/memcard.ps2` | `memcard.ps2` | memory card (opcional) |

Para transferências grandes por Wi‑Fi, conecte via TCP:

```bash
adb tcpip 5555
adb connect <ip-do-aparelho>:5555
adb -s <ip-do-aparelho>:5555 push jogo.iso /sdcard/Android/data/com.nun5.recomp/files/
```

## 4. Logs e ajustes sem recompilar

- Log principal: `/sdcard/Android/data/com.nun5.recomp/files/recomp.log`
- Log do GSdx: `.../files/gsrunner.log` (`PerfLog`)
- Configurações do menu: `.../files/game_settings.ini`
- `.../files/env.txt`: variáveis `CHAVE=VALOR`, uma por linha.

| variável | efeito |
| --- | --- |
| `PS2_STATS=1` | linha por segundo no log com FPS, escala, CPU, GPU e RAM |
| `PS2_LOOP_STATS=1` | tempos detalhados por vblank (diagnóstico) |
| `PS2_GS_BACKEND=webgpu` | força o renderer WebGPU interno |
| `PS2_GS_UPSCALE=2` | força o multiplicador interno do GSdx (diagnóstico) |
| `PS2_GS_OPTS=...` | opções `EmuCore/GS` extras ao GSdx |
| `PS2_OVERLAY=0` | esconde o overlay de desempenho |
| `PS2_LOAD_STATE=/caminho/estado.ps2` | carrega um save state no boot |
| `PS2_DEBUG_DIR=/caminho` | diretório dos dumps/CSV de diagnóstico |

## 5. Comportamento e recursos

- Janela paisagem, fullscreen imersivo; `MainActivity` solicita 60 Hz ao
  SurfaceFlinger e extrai os resources do ARMSX2 no primeiro boot.
- Segundo plano: pausa a emulação e libera a superfície Vulkan; ao voltar,
  recria a superfície e continua do mesmo ponto.
- **Renderer:** GSdx Vulkan é o padrão; WebGPU interno é o fallback. O menu
  mantém GSdx/Vulkan no Android.
- **MTVU:** fixo em On no Android (thread VU1 separada), necessário para o
  Master Mode ficar em 30 fps.
- **Overlay de desempenho:** FPS render/lógica, frametime, uso real de CPU/GPU,
  clock médio da CPU em GHz, RAM do jogo (processo principal + GSdx), RAM do
  aparelho, resolução interna/escala do GSdx, além de status térmico e economia
  de bateria.
- **Botões touch:** D-pad, botões de face, L1/L2/R1/R2, L3/R3, Select/Start e
  sticks analógicos L/R. L1/L2/R1/R2 são quadrados arredondados e Select/Start
  retangulares. No modo EDITAR, os quatro botões de face movem-se juntos e os
  quatro direcionais também. As posições ficam em `SharedPreferences`
  (`touch_overlay`); `SALVAR` grava o layout.
- **Barra do overlay:** `FPS ON/OFF`, `EDITAR`, `SALVAR` e `OCULTAR`. Ao
  ocultar, todo o overlay some e fica apenas um ícone translúcido de 3 barras no
  canto superior direito para reabrir.
- **Recomp Settings:** abre com Quadrado no Mode Select e Select+Start no
  Master Mode, inclusive pelos botões touch; D-pad, L1/R1, Cross e Círculo
  navegam, trocam seção, confirmam e voltam.
- **Velocidade e resolução:** o timing original de 30 fps foi restaurado (sem o
  reescalamento 25/30 do pnach PAL→NTSC); `config/PALtoNTSC_fixed.pnach`
  contém apenas os patches de modo de vídeo/MSF. O upscale interno do GSdx é
  limitado pela altura que cabe na tela e há fallback adaptativo se o backend
  não sustentar 30 fps, mantendo a resolução de apresentação.

## 6. Problemas comuns no Android

- **App fecha ao abrir:** verifique memória livre; em aparelhos com 4 GB, o
  backend GSdx foi otimizado para pular pipelines WebGPU não usadas. Confira o
  log em `files/recomp.log`.
- **Sem imagem / tela preta:** confirme `SLES_556.05` e `jogo.iso` na pasta de
  dados e o driver Vulkan do aparelho; tente `PS2_GS_BACKEND=webgpu` no
  `env.txt`.
- **USB debugging não autoriza:** desbloqueie o aparelho, aceite o diálogo
  “Permitir depuração USB?”, desative o Auto Blocker temporariamente e, em
  último caso, use **Depuração sem fio** (`adb pair` + `adb connect`).
- **Jogo lento:** veja `PerfLog` do GSdx e o status térmico/economia no
  overlay; reduza resolução, anisotropia ou anti-aliasing no Recomp Settings.

## Licença

O runtime do recomp é MIT. `libgsrunner.so` é derivado do PCSX2/ARMSX2
(GPL-3.0), distribuído como processo separado; fonte e patch estão em
`patches/armsx2-android-gsrunner.patch`. SDL2 (zlib) e wgpu-native mantêm suas
licenças.
