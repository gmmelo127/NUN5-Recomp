# Changelog

Todas as mudanças relevantes do projeto. O formato segue uma organização por
versão e por tipo de mudança (adicionado, alterado, corrigido, desempenho).

## Em desenvolvimento — porte Android e melhorias

### Adicionado

- **App Android arm64 (`android/`):**
  - `MainActivity` sobre `SDLActivity` (paisagem, fullscreen imersivo, 60 Hz
    solicitados ao SurfaceFlinger).
  - Runtime + código gerado compilados em `libmain.so`; SDL2 para
    janela/áudio/controle; apresentação wgpu (`libwgpu_native.so`).
  - Backend GSdx ARM64/Vulkan do ARMSX2 (`libgsrunner.so`, GPL-3.0) como
    processo auxiliar via IPC (pipes + memória compartilhada), com:
    - modo `-serve` e seed sintético;
    - upload direto de imagem, supressão de strips e `GSgifTransferAtomic`
      para reassemblagem de FMV;
    - cache de snapshot/render target;
    - supressão do `Placement` (`PS2_GS_DISABLE_PLACEMENT=1`) para não prender
      o helper aos little cores.
  - Compatibilidade com páginas de 16 KB (`max-page-size=16384`) em
    `libmain.so`, `libSDL2.so` e `libgsrunner.so`.
  - Extração dos shaders/fontes do ARMSX2 para o armazenamento privado no
    primeiro boot.
- **Overlay de desempenho Android:**
  - FPS render/lógica, frametime, CPU/GPU reais do aparelho, clock médio da
    CPU em GHz, RAM do jogo (processo principal + GSdx), RAM do aparelho,
    resolução interna/escala do GSdx, status térmico e economia de bateria.
  - `PS2_STATS=1` grava uma linha por segundo no log; `PS2_OVERLAY=0` oculta o
    overlay.
- **Controles touch Android:**
  - Botões do pad PS2 (D-pad, face, L1/L2/R1/R2, L3/R3, Select/Start e sticks
    analógicos L/R) desenhados sobre o jogo; layout normalizado persistido em
    `SharedPreferences` (`touch_overlay`).
  - `EDITAR`: arraste de botões; os quatro botões de face movem-se em grupo e
    os quatro direcionais também. `SALVAR` grava o layout.
  - Formatos: L1/L2/R1/R2 quadrados arredondados; Select/Start retangulares.
  - Barra `FPS ON/OFF`, `EDITAR`, `SALVAR`, `OCULTAR`; ao ocultar, somente um
    ícone translúcido de 3 barras no canto superior direito permanece para
    reabrir o overlay.
  - Recomp Settings acessível pelos botões touch: Quadrado abre/fecha no Mode
    Select, Select+Start abre no Master Mode; D-pad, L1/R1, Cross e Círculo
    navegam, trocam seção, confirmam e voltam.
- **Pipeline Android:** `scripts/android/` com build do backend ARMSX2, build
  do APK e instalação via adb; `docs/android.md` documenta o fluxo completo.
- **Build web/nativo e desenvolvimento:** preservada a versão de navegador
  (WebGPU) e documentação técnica em `docs/architecture.md`.

### Corrigido

- **Velocidade original das animações de luta em 30 fps:**
  - O `PALtoNTSC_fixed.pnach` original reescalava 35 constantes de tempo
    (`3.6f -> 3.0f`) e ~8344 valores de RAM por 25/30, mantendo a velocidade
    PAL lenta. As constantes do código gerado voltaram a `0x40666667` e o
    pnach em `config/PALtoNTSC_fixed.pnach` mantém apenas os patches de modo
    de vídeo/MSF.
  - O `patches.txt` de runtime usa entradas `place 2` para restaurar os
    valores originais na RAM em todo boot/quadro, compatibilizando save states
    antigos (`training.ps2`, `battle_before_jump.ps2` etc.).
  - Medição no aparelho de referência (30/30 fps): pulo ~0,83 s (~25 atualizações) contra
    ~0,93 s antes e ~0,87 s (~26 atualizações) no PCSX2 a 30 fps.
- **Build desktop (`host/main.cpp`):** separação de `app_main()` e `main()`
  para Android; corrigido o linker do runner nativo que puxava `main` de um
  `vurecomp.cpp` gerado.
- **Memória no Android (aparelhos de 4 GB):** pipelines computacionais do GS
  WebGPU interno não são mais compiladas quando o GSdx está ativo; RSS caiu de
  ~2 GB (morte por LMK no boot) para ~0,5 GB.
- **Master Mode / pause:** menu e dica usam a palavra de estado do próprio
  jogo (`0x617CE8`, bit `0x800`); evita heurísticas de raster/textura e o
  aviso `Botón START : Abrir menú` foi removido do HUD.
- **Estabilidade Android:** pausa/retomada em segundo plano libera e recria a
  superfície Vulkan; pacer de apresentação usa timestamps reais do
  `Choreographer` (`32–33 ms` estáveis em 30 Hz).
- **GSdx acima de 1080p:** guardas de upload/readback D3D12 e Vulkan evitam
  corrupção/travamento em 1440p/4K; a superfície é limitada à área útil da
  tela e o aspecto não expande a janela além dela.
- **Diagnósticos:** removidos caminhos fixos de ambiente de desenvolvimento
  de ambiente de desenvolvimento; dumps/CSV opcionais usam `PS2_DEBUG_DIR` ou
  o diretório temporário do sistema.

### Desempenho

- **GSdx/WebGPU/GIF e IPC no Android:**
  - GSdx Vulkan como padrão; WebGPU interno como fallback.
  - Roteamento do VU1 em thread própria (MTVU On fixo no Android) e remoção
    de `getenv` em hot paths.
  - Reassemblagem de FMV por upload direto, sem strips costurados.
  - `writeTexture` RGBA8 + blit bilinear por hardware no swapchain para
    quadros externos do GSdx; o blit antigo de 4 leituras por pixel continua
    só para AA/overlay/dumps.
  - Ouvinte de vsync (`Choreographer` por JNI), pacer com fase segura e
    margem de 12 ms, e período real do painel no pace NTSC.
- **Resoluções acima de 720p:**
  - `effective_upscale_height()` limita o upscale interno do GSdx à altura que
    realmente cabe na tela (em painel 1080p, 1440p/4K usam 3x em vez de
    4x/6x, mantendo a saída configurada).
  - A largura de captura capada (ex.: `2340 -> 2304`) é arredondada para
    múltiplo de 64 pixels, mantendo o caminho rápido `writeTexture` em vez do
    shader pesado de 4 leituras por pixel.
  - Quadros repetidos do backend não são reenviados à GPU.
  - Fallback adaptativo: se o backend pular requisições de captura por
    backpressure e não sustentar 30 fps no upscale interno atual, reduz um
    passo o upscale interno mantendo a resolução de apresentação; o estado
    reinicia ao trocar de resolução.
  - Resultado no aparelho de referência (batalha, aniso 16x, vsync Off): 4K subiu de ~16 fps
    (GPU 96%) para 30/30 fps (`PerfLog` ~29–30 fps, GPU ~37–49%);
    1440p/1080p/1600x900 em 30/30 fps.
- **Renderização/áudio:** otimizações em NEON (IPU YCbCr/IDCT, VU1
  `vfix`/`mac_bits`/`vftoi`), caches de kernel EE/IOP, interpretador IOP e
  wake do ring sem RMW atômico.
- **Builds:** `build_win.py` usa hash de conteúdo no cache de objetos;
  `--march native` por padrão no Windows com opção `--march haswell`.

### Limitações conhecidas

- O retime de 60 fps continua opcional e **em andamento**: acelera animações
  de luta em 2x; o padrão recomendado é Retime Off (30 fps nativos).
- Código gerado, ELF, ISO, texturas, áudio e save states não fazem parte do
  repositório.
- `libgsrunner.so` é GPL-3.0 (ARMSX2/PCSX2) e roda como processo separado; o
  shaderc do zip do ARMSX2 exige baixar glslang/SPIRV-Tools/SPIRV-Headers no
  build Android.

## 0.2 — 2026-12-13

Versão focada em estabilidade e no timing correto do jogo. O padrão é a
velocidade nativa de 30 fps.

### Corrigido

- **Paleta de partículas após FMV:** o composite sintético de FMV não escreve
  mais sobre a CLUT de partículas (`CBP 0x2C84`); a região de VRAM é salva e
  restaurada ao final do filme.
- **MTVU Off como padrão no Windows:** MTVU On deixava a thread VU1 ociosa
  durante o handoff no EE e derrubava cenas 3D para ~30 fps; Off mantém 60 fps.
- **Nomes de renderer D3D:** compatibilidade `dx11/dx12` no IPC do GSdx e no
  patch do PCSX2.
- **Instalador/exploração headless:** usa renderer GS software (`PS2_GS=off`)
  nos testes de boot/exploração, evitando travamento aparente do setup.
- **Instalação mais rápida:** `entries.txt` e manifesto VU1 no pacote;
  instalação usa `--no-explore` e reaproveita `games/`, `generated/` e
  `build/`. Builds incrementais usam hash de conteúdo.
- **API única e apresentação DirectX:** opção `API` controla GSdx e
  apresentação (Auto/D3D12/D3D11/Vulkan); `dxcompiler.dll` incluído no pacote.
- **Corrupção acima de 1080p:** proteção de upload/readback D3D12/Vulkan.
- **FPS padrão 30:** com Retime Off o jogo nativo apresenta 30 fps (mostrando
  FPS Lógica e FPS Render no título).
- **Dica do Master Mode:** aparece somente com o pause aberto (flag do jogo em
  `0x617CE8`, bit `0x800`).
- **Instalador NSIS:** usa a lista de entry points, não bloqueia a janela
  durante o build, mostra log detalhado e encerra processos filhos ao fechar.
- **ISO extraída em pasta:** `--disc` aceita diretório com `DATA/`, `PRG/` e
  `MODULES/`, com LSNs sintéticos.
- **Dump de texturas e CCS:** dumps PSMT4/PSMT8 resolvem CLUT/alpha; adicionado
  `scripts/dev/ccs2cpp.py`.
- **Ferramentas de diagnóstico:** `PS2_PERF`/`PS2_VU_STATS` fora dos launchers.
- **Build Windows:** `memory.cpp` sem `<execinfo.h>`/backtrace no Windows e
  embedding de `hw.wgsl` corrigido.

### Alterado

- **Renderer:** GSdx (PCSX2) como padrão no Linux/Windows, com WebGPU interno
  como fallback; opção no Recomp Settings salva em `game_settings.ini`.
- **GSdx/PCSX2:** pacotes incluem runner (`pcsx2-gsrunner` + `resources/`),
  IPC Win32 (`CreateProcess`/pipes/seções herdadas) e patches do projeto.
- **Aspecto Auto:** lê a proporção do dispositivo (fallback 16:9) e ajusta FOV
  e apresentação; 4:3/16:9/21:9/32:9/Fit continuam no menu.
- **Filtro:** Bilinear é o padrão; Nearest/Auto permanecem opcionais.
- **Documentação e empacotamento:** scripts de setup/portabilidade, guia GSdx
  Windows e suporte a Wine/Proton para validação.

### Adicionado

- **Pacotes de release:** Windows (instalador NSIS e `.7z` portátil com
  toolchain) e Linux x86_64 (`toolchain-0.2`).
- **Investigação do menu de pausa:** extração de streams CCS/CVM e assets de
  UI (`scripts/dev/`), documentada em
  `docs/development/MODS-PAUSE.md`.
- **`PS2_DEV_BUILD=ON`:** menu DEBUG com atalhos e captura de tela.

## 0.1 — base inicial

- Recompilador estático MIPS (`eerecomp`), runtime PS2 (`runtime/`), runner
  nativo, pipeline de portabilidade e versão web WebGPU.
- Primeiros jogos suportados (Gran Turismo 4 e God of War II) e base para
  portar outros títulos.
