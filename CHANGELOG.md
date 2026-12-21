# Changelog

Todas as mudanças relevantes do projeto. O formato segue uma organização por
versão e por tipo de mudança (adicionado, alterado, corrigido, desempenho).

## 0.3 — 2026-12-20

Primeira versão com o porte Android arm64 oficial (APK sem código derivado do
jogo, com recompilação no próprio aparelho), patch opcional de animações CCS
de 30 fps da ISO japonesa, correção do flash branco ao segurar L2/zoom,
velocidade original de 30 fps restaurada e melhorias de áudio, renderização e
desempenho.

### Adicionado

- **Patch opcional de animações CCS da ISO japonesa (PC e Android):**
  - **PC:** `scripts/ntsc_ccs.py` lê `DATA/DATA.CVM` das ISOs PAL e japonesa,
    descriptografa o diretório ROFS, substitui somente os 194 streams CCS de
    30 fps (187 `STR/D*.CCS` + 7 `SCENE/PPT*.CCS`) e gera o overlay local
    `games/naruto/ntsc_data/DATA/DATA.CVM` (~785 MB) + `NTSC_CCS.FLAG` sem
    modificar a ISO PAL. O runtime aplica o overlay via `--disc-overlay`
    (`host/main.cpp` / `disc.cpp`), mantendo localização, textos, menus e
    texturas PAL.
  - **Setup Linux:** `./instalar.sh --iso-jp <iso>` (ou prompt opcional e
    variável `ISO_JP`) gera o overlay no setup;
    `./jogar.sh --adicionar-iso-jp <iso>` refaz o patch e
    `--remover-ccs-jp` volta às animações PAL.
  - **Recomp Settings (PC):** nova ação **Game Settings → Adicionar ISO
    japonesa (CCS 30fps)** abre o seletor de arquivo, executa o patch a
    qualquer momento e grava `games/naruto/ntsc_data`; ativa na próxima
    inicialização.
  - **Android:** `NtscCcsPatcher` (Java) faz o mesmo patch no aparelho via
    acesso aleatório ao descritor SAF, em streaming para
    `Documents/NUN Recomp/ntsc_data/DATA/DATA.CVM.tmp` e troca atômica; o
    launcher/jogo explica que a opção altera as animações dos ultimate jutsus
    e exige cerca de 1,7 GB de espaço livre, com progresso e aviso de sucesso.
    O runtime Android detecta `ntsc_data/` automaticamente (`--disc-overlay`).
  - **Correção de seleção:** streams com conteúdo descompactado idêntico mas
    metadados gzip diferentes (ex.: `/SCENE/PPT2290_ST00.CCS`) são ignorados,
    mantendo exatamente os 194 streams corretos.
- **Recomp Settings Android reformulado:** visual moderno e responsivo com
  rolagem vertical e barra de rolagem, cartões com descrição, **Volume do
  jogo** (slider 0–100% aplicado no áudio via `nativeSetVolume`), botão único
  **Ativar vibração dos botões**, seletor de **Layout dos controles** e botão
  provisório **Atualizar aplicativo**.
- **Novo layout de controles touch Android e vibração:**
  - Layout **Toque na direita**: o analógico direito é controlado arrastando
    o dedo na metade direita da tela; segurar o analógico esquerdo para cima
    mostra o botão pequeno **RUN** acima, que fixa L2 até soltar o analógico
    esquerdo.
  - Contorno dos botões de face ao pressionar: X azul claro, Triângulo verde
    claro, Quadrado rosa claro e Bola/Círculo vermelho claro, em todos os
    layouts.
  - Vibração configurável ao pressionar os botões touch (X, Quadrado,
    Triângulo, Bola, Start, Select, R1, R2, L1, L2/RUN e setas direcionais).
- **Cache A64 Android:** `GameStorage.A64_CACHE_VERSION` alinhado à versão 3
  do runtime (`kCacheVersion`), forçando recompilação no aparelho quando
  necessário.

- **Ajustes do app Android (launcher, Recomp Settings, controles e diagnóstico):**
  - **Launcher:** nuvens `fundo_app_nuvens1..6` distribuídas uniformemente por
    toda a tela (3 colunas × 6 faixas verticais), mesma orientação da arte
    original e mesma direção com velocidades levemente diferentes para manter
    a distribuição; engrenagem de configurações movida para o lado esquerdo do
    nome do jogo.
  - **Recomp Settings:** texto ampliado, rolagem com inércia ao soltar o dedo,
    nova aba **Saves** (importar save, salvar/carregar estado), vibração
    reduzida ao único botão **Ativar vibração dos botões**, opção **Adicionar
    ISO do jogo (SLES-55605)** exibida somente enquanto não há ISO recompilada
    e remoção das menções incorretas de que o jogo estaria em português.
  - **INI obrigatório:** `GameSettingsIni` lê
    `Documents/NUN Recomp/game_settings.ini` com prioridade sobre as
    preferências e grava de volta as alterações do menu (preservando opções e
    comentários), incluindo `resolution`, `aspect`, `texture_filter`, `aniso`,
    `retime`, `fps` e chaves `[android]` de volume, vibração, opacidade,
    layout dos controles, overlay e tela ligada.
  - **Edição dos controles:** botão flutuante **✓ OK** na tela durante a
    edição salva o layout e sai do modo de edição.
  - **Diagnóstico e crashes:** `DiagnosticsLogger`, `UiHangGuard` e handler de
    sinais nativo gravam FPS baixo/variando, jogo sem quadros, UI sem resposta e
    crashes Java/nativos em `Documents/NUN Recomp/recomp/diagnostico.log`;
    `falha_motivo.txt`/`sessao_ativa` geram o popup **“Falha anterior no jogo”**
    com o motivo na próxima abertura, e saídas normais limpam os marcadores.
  - Rótulos do patch CCS opcional no PC/Android atualizados para não afirmar
    que o jogo está localizado em português.

- **Android: OSD do ARMSX2 desativado:** `GSRunner::SettingsOverride` e
  `GSRenderer` do `libgsrunner_direct.so` não exibem mais mensagens/estatísticas
  OSD no canto superior esquerdo; o app mantém apenas seu overlay próprio.
- **Android em NTSC 30 fps (igual ao japonês):** o host Android passa
  `--ntsc` ao runtime (lógica 30 Hz / 60 campos NTSC); antes rodava PAL nativo
  a 25 Hz. Com o overlay CCS os ultimate jutsus rodam a 30 fps nativos.
- **Save states compactos com zlib (PC e Android):** estados de 40–80 MB caem
  para ~4–6 MB (formato `N5STZ01`), mantendo leitura dos states antigos.
- **Menu de states salvos no Android com miniaturas:** nova tela
  `SaveStatesDialog` lista `states/*.ps2` com miniatura JPEG (capturada da
  `SurfaceView` via `PixelCopy`), data, tamanho, carregar/apagar e salvar novo
  estado com timestamp; estado rápido `naruto.ps2` também gera miniatura.
- **Recomp Settings Android — ajustes desta rodada:** texto maior, 5 abas
  (**Sobre** com versão, link do GitHub e atualizador movido para lá), deslize
  horizontal troca de aba, opção **FPS (apresentação) 30/60/120**, botão
  **Habilitar controles na tela** (controles touch ocultados automaticamente ao
  detectar controle USB/Bluetooth via `InputManager`), animação de escala/
  realce nos botões e linhas.
- **Launcher Android:** nuvens uniformes agora saem da tela ao tocar em
  **JOGAR**/configurações e reaparecem ao voltar; título do jogo à esquerda e
  engrenagem à direita; capa com transparência suave nas bordas; animação de
  escala nos botões.
- **PC:** save states também comprimidos com zlib (`N5STZ01`), carregando
  states antigos sem compressão.

- **Android: tela de boas-vindas e permissões na primeira abertura:** o
  launcher mostra uma tela inicial explicando o projeto (feito de fã para fã,
  sem fins lucrativos, usa IA, autor `gmmelo`) e em seguida um diálogo de
  permissão de armazenamento antes de abrir a tela do Android.
- **Android: OSD "Dump Frame"/"Packet Number" do ARMSX2 removido:** além do
  `SettingsOverride`, o `GSDumpReplayer::RenderUI()` também fica fora do
  runner embarcado (`PS2_GSRUNNER_LIBRARY`).
- **Android: correção do travamento ao voltar da tela inicial:** o host pausa
  a emulação em segundo plano e retoma após a `SurfaceView` ser reentregue ao
  GSdx; o `libgsrunner_direct.so` mantém uma referência extra do
  `ANativeWindow` até a troca segura do swapchain Vulkan e o `ServeLoop` drena
  as tarefas de host (`PumpMessagesOnCPUThread`) com `poll()` de timeout curto
  para aplicar a nova superfície mesmo com o runtime pausado. A medição de FPS
  é reiniciada ao retomar para não gerar `FPS_BAIXO` falso.
- **Diagnóstico repetido:** falhas novas reescrevem o marcador, que só é
  apagado após o popup; `RECUPERADO` não apaga mais o erro e o fechamento
  normal preserva falhas não exibidas. O popup volta a aparecer para cada
  nova ocorrência (inclusive dentro da mesma sessão/processo), e o launcher
  não consome mais a sessão ativa quando o processo `:game` continua rodando
  em segundo plano.
- **Recomp Settings:** abas superiores reposicionadas (5 em uma linha no modo
  largo; 3 + 2 centralizadas no celular), dicas com quebra completa e altura
  dinâmica sem cortes, valores/estados centralizados à direita sem sobrepor
  a dica, deslize horizontal das abas animado e suave, textos maiores; aba
  **Sobre** com texto de fã sem fins lucrativos, uso de IA, autor
  não-desenvolvedor `gmmelo`.
- **Launcher:** engrenagem centralizada à direita do card; efeito reticulado
  (grade + retículo) ao fundo do botão **JOGAR**; nuvens convertidas para PNG
  RGBA com decodificação de fallback.

- **Android: controles físicos USB/Bluetooth remapeáveis para 2 jogadores:**
  novo `GamepadManager` + diálogos em **Controles**: escolha do controle do
  **Jogador 1** e **Jogador 2** em lista (Automático/Nenhum/aparelhos
  conectados, com troca automática para o mesmo aparelho nunca controlar os
  dois ports), mapeamento individual dos 16 comandos do PS2 por captura de
  botão/eixo/gatilho (incluindo L2/R2 por eixos e D-Pad por HAT/eixos),
  restauração do padrão e persistência em `[gamepad]` no
  `game_settings.ini`. O app Android passou a decodificar os eventos de
  gamepad via `GamepadManager`/`nativeGamepadState` (SDL GameController
  desativado no Android) e os menus suspendem os controles físicos enquanto
  abertos. Diálogos do app agora usam tema escuro legível.

- **Android: controle USB/Bluetooth na interface e pausa no menu:**
  launcher, Recomp Settings e diálogos navegáveis por D-pad/analógico/A/B/L1/R1
  com foco visual; **Select+Start** abre/fecha o Recomp Settings e, com o menu
  aberto, a emulação fica realmente pausada no vblank (inclusive no modo
  threaded); salvar/carregar estado fecha o menu antes de processar o pedido.
- **Android: menu de controle com busca Bluetooth e controle anterior:** o
  diálogo **Controle do Jogador 1/2** mostra o controle usado anteriormente,
  os conectados por `InputManager` e os Bluetooth pareados/descobertos
  (inclusive não pareados), pedindo as permissões de Bluetooth e iniciando a
  busca ao abrir; selecionar um dispositivo não pareado inicia o pareamento
  (`createBond()`). Controles touch são ocultados automaticamente ao conectar
  um controle físico (limpando o override anterior).
- **Android: correção do congelamento por aborto do GSdx:** atualizações
  duplicadas da mesma `SurfaceView` são ignoradas e pedidos de troca de
  superfície são coalescidos (`s_surface_update_pending`), evitando recriações
  seguidas do swapchain Vulkan que abortavam o driver Adreno ao voltar de
  outras telas do Android (`gsrunner.log`).

- **Android: correção definitiva do travamento em FMV/logo (`LOGO_C.PSS`):**
  o `ServeLoop` do `libgsrunner_direct.so` passou a usar `setvbuf(cmd_in,
  nullptr, _IONBF, 0)`. Sem isso, o `poll()` adicionado anteriormente não
  enxergava comandos já pré-lidos pelo `stdio` no buffer de usuário, deixando
  o `kCmdVramDownload` (4 MB) preso e o runtime parado em `fetch_vram()` no
  início do FMV. Também foi adicionada deduplicação de `sendSurfaceToGs()` no
  `MainActivity` para não recriar o swapchain duas vezes ao retomar.
- **App Android arm64 (`android/`):**
  - **Lista de jogos como tela inicial:** `LauncherActivity` no processo
    principal abre sem iniciar o jogo nem `:game`/`:gs`; tela responsiva em
    retrato por padrão com suporte a paisagem (o jogo abre sempre em paisagem).
    **Sem jogo preparado, não mostra capa nem nome**: exibe o fundo
    `fundo_app.png` com as nuvens `fundo_app_nuvens1..6.png` passando
    lentamente na horizontal em posições e velocidades levemente diferentes
    (~20 fps, leve), estado vazio e botão **ADICIONAR ISO**. Com o jogo preparado, mostra card com capa
    carregada em tempo de execução (sem arte protegida no APK, com cache e
    fallback offline) exibida como **miniatura média**, título, engrenagem ao
    lado do nome e botão **JOGAR**, na estética escura/translúcida do Recomp
    Settings. Textos de cabeçalho e código do jogo removidos do launcher.
  - **Pasta pública de dados em `Documents/NUN Recomp`:** visível no
    gerenciador de arquivos em todas as versões suportadas (Android 10:
    armazenamento legado + permissão de armazenamento; Android 11+: Acesso a
    todos os arquivos, solicitado automaticamente na primeira execução). Contém
    `jogo.iso`, `SLES_556.05`, `patches.txt`, `recompiled.txt`, `memcard.ps2`,
    `states/`, `game_settings.ini` e `recomp.log`.
  - **Preparação/recompilação no aparelho a partir da ISO:** seletor SAF de
    `.iso`, cópia em streaming de uma passagem com buffer de 4 MiB para
    `Documents/NUN Recomp/jogo.iso`, leitura ISO9660 somente do necessário
    (`SYSTEM.CNF` + ELF de boot), extração de `SLES_556.05`, aplicação dos
    patches de vídeo e gravação do marcador de conclusão; tela de progresso
    responsiva (`RecompileProgressView`) com fase, percentual, tamanho copiado e
    **tela mantida ligada** (`FLAG_KEEP_SCREEN_ON` + wake lock) durante o
    processo. No aparelho de referência, ISO de 1,8 GB preparada em ~3–4 s.
  - App renomeado para **NUN Recomp**, novo ícone adaptativo/legado a partir de
    `assets/naruto.ico` e permissão de internet para baixar a capa.
  - `MainActivity` sobre `SDLActivity` no processo `:game` (paisagem,
    fullscreen imersivo, 60 Hz solicitados ao SurfaceFlinger); runtime + código
    gerado em `libmain.so`; SDL2 para áudio/controles. Sem WebGPU no APK
    (removido `libwgpu_native.so`).
  - **Backend GSdx ARM64/Vulkan do ARMSX2 (`libgsrunner_direct.so`,
    GPL-3.0) em processo separado (`:gs`)** via `GsService`/`bindService`
    (grupo foreground), com apresentação direta na `SurfaceView` pela swapchain
    Vulkan do GSdx e IPC por Unix socket + `SCM_RIGHTS` (memfd, anel GIF
    compartilhado e pipes); runtime MIT nunca carrega a biblioteca GPL.
  - Reassemblagem de FMV por upload direto (`kCmdUploadImage`), supressão de
    strips e `GSgifTransferAtomic`; cache de snapshot/render target; supressão
    do `Placement` (`PS2_GS_DISABLE_PLACEMENT=1`) para não prender o helper aos
    little cores.
  - Compatibilidade com páginas de 16 KB (`max-page-size=16384`) em
    `libmain.so`, `libSDL2.so` e `libgsrunner_direct.so`.
  - Extração dos shaders/fontes do ARMSX2 para o armazenamento privado no
    primeiro boot.
  - Fallback de raster por software (`gpu_stub.cpp`) + SDL quando o serviço
    GSdx/Vulkan não inicia.
- **Menu Recomp Settings Android (translúcido, compartilhado):**
  - Aberto pelo ícone translúcido de **3 barras** no jogo (os antigos botões de
    texto da barra superior foram removidos) ou pela engrenagem do card na
    lista; o jogo fica pausado enquanto o menu está aberto e o **X** fecha.
  - **Gráficos:** resolução interna Automática por classe de tela (720p→2x,
    1080p→3x, 1440p→4x, 4K→6x; na tela 2340×1080 o padrão é 3x/1080p real,
    1536×1344) ou manual 1x/2x/3x/4x/6x — presets acima da classe da tela
    continuam disponíveis e são marcados **“acima da tela”**; sem resolução
    dinâmica adaptativa; proporção de tela `Auto`, `16:9`, `4:3`, `21:9` e
    `32:9` (FOV do runtime + `AspectRatioType` do GSdx via `kCmdAspect`);
    filtro de textura; anisotropia; modo 30 nativo/60 Retime; resolução da
    tela.
  - **Controles:** opacidade dos botões touch; overlay de desempenho
    **Completo**/**Compacto**/**Off**; editar posição dos botões.
  - **Sistema:** **Adicionar ISO do jogo** (somente no launcher); **Importar
    save do PS2 (Memory Card ou arquivo de save)**
    (aceita apenas Memory Card PS2 ~8 MB ou save state do projeto compatível
    com PCSX2/ARMSX2), **Limpar cache do aparelho** (remove somente caches
    temporários), manter tela ligada, salvar/carregar estado e **Fechar jogo**
    (encerra `:game`/`:gs` e volta à lista sem fechar o aplicativo). Removidos
    “Fechar menu” e “Importar dados do jogo”.
- **Overlay de desempenho Android:**
  - Centralizado no topo, em duas apresentações: **Completo** (FPS, frametime,
    CPU/GPU reais, RAM do jogo e do aparelho, com avisos térmicos/bateria) e
    **Compacto** (uma única linha horizontal com FPS, frametime, RAM do jogo e
    RAM do aparelho). Cores do FPS: verde em 30, azul em 60, laranja/vermelho
    em queda.
  - `PS2_STATS=1` grava uma linha por segundo no log; `PS2_OVERLAY=0` oculta o
    texto de desempenho do runtime.
- **Otimizações MediaTek/Mali e latência no Android:**
  - Detecção de GPU via EGL; em Mali entry-level (G57 etc.) o perfil inicial
    aplica Anisotropia Off e Filtro Nearest (o filtro anisotrópico em shader
    do GSdx caía de ~30 fps para ~15 fps em 1080p 3x no Galaxy A15/Helio G99).
  - `MainActivity` envia as métricas físicas da tela via JNI e o runtime não
    usa mais o tamanho de evento SDL para a classe de resolução — elimina as
    quedas dinâmicas 3x→2x→1x observadas no log do A15.
  - `nativeVirtualPad` aplica o pad PS2 diretamente pela thread da UI, sem
    esperar o `poll()` do render thread, reduzindo a latência dos controles
    touch mesmo em 720p.
- **Apagar jogo (ISO):** nova opção em **Recomp Settings → Sistema** (launcher
  e jogo) com confirmação; remove ISO/ELF/patch/marcador e retira o jogo da
  lista, preservando saves, save states e memory card.
- **Controles touch Android:**
  - Botões do pad PS2 (face, L1/L2/R1/R2, L3/R3, Select/Start e sticks
    analógicos L/R) desenhados sobre o jogo; layout normalizado persistido em
    `SharedPreferences` (`touch_overlay`).
  - D-pad com quatro botões direcionais separados em cruz no estilo PS2, sem
    sobreposição e com centro livre, mantendo a estética translúcida; somente o
    ícone de 3 barras permanece na tela para abrir o menu do jogo.
  - Edição de posição pelo menu (**Controles → Editar posição dos botões**):
    arraste de botões; os quatro botões de face movem-se em grupo e os quatro
    direcionais também.
  - Formatos: L1/L2/R1/R2 quadrados arredondados; Select/Start retangulares.
- **Build web/nativo e desenvolvimento:** preservada a versão de navegador
  (WebGPU) e documentação técnica em `docs/architecture.md`.

### Corrigido

- **Flash branco ao segurar L2/zoom (`bug_aproxima.ps2`, PC e Android):**
  - causa raiz: o `XGKICK` do VU1 entrega o endereço do pacote ao PATH1 e o
    VU continua executando; os dados são lidos aos poucos, alguns ciclos
    depois do kick, e os jogos gravam o restante do pacote logo após a
    instrução. O runtime lia o pacote inteiro imediatamente no `XGKICK`; em
    um pacote de estado do jogo, o segundo registro A+D ainda tinha lixo de
    vértices do frame e, quando o endereço caía em `0x49` (PABE) com bit 0
    ligado, o GS ficava com PABE=1 e um overlay semitransparente (alpha 35)
    era desenhado branco opaco.
  - `XGKICK` agora mantém o pacote vivo durante o programa VU1, avança a
    leitura por quadword e envia o prefixo antes de uma escrita reutilizar
    um quadword já lido. Vale para o VU1 recompilado do PC, o interpretador
    e o recompilador AArch64 do Android. O frame 11393/11394 do estado de
    teste deixou de ficar branco em GSdx, raster por software e renderer
    interno, sem alterar os frames normais.
- **Timing das animações/cutscenes no PC — CCS NTSC-J 30 fps portados:**
  - causa raiz: os pacotes CCS de cenas/personagens da ISO PAL são gravados a
    25 Hz (ex.: `d57_50.tmp` tem 11.856.108 bytes/521 quadros de animação,
    contra 14.142.964 bytes/625 quadros no NTSC-J), mas o `--ntsc` roda a
    lógica a 30 Hz; o acumulador de quadros do ator (`unit_002E`, 0x001B8FFC)
    avançava 1 quadro por tick e as animações rodavam **1,2× rápidas**.
  - 194 streams de animação CCS (187 `STR/D*.CCS` + 7 `SCENE/PPT*.CCS`, os
    que contêm blocos `CCCC0601` de quadros) foram extraídos diretamente da
    ISO japonesa e inseridos numa cópia remontada do `DATA/DATA.CVM` PAL em
    `games/naruto/ntsc_disc/`; todos os demais streams PAL (textos, menus,
    localização, scripts e assets) foram preservados. A ISO PAL original
    (`jogo.iso`) não foi alterada. O `jogar.sh` usa essa pasta por padrão e o
    runtime a reconhece pela marca `DATA/NTSC_CCS.FLAG`.
  - com os streams de 30 fps, `ps2::anim_step_accum()` usa o acumulador
    nativo do engine (1 quadro por tick a 30 Hz) e aplica **1/2** exato por
    atualização quando o retime de 60 Hz roda duas atualizações por campo;
    o fallback para a ISO PAL original em `--ntsc` mantém a escala 5/6
    anterior. O gancho em `unit_002E.cpp` é reaplicado de forma idempotente
    por `scripts/retime_patch.py` após o `eerecomp`.
  - as animações ficam em **30 poses únicas/s** nativas (25 no fallback PAL);
    em 60/120 Hz o retime apresenta os quadros nativos sem interpolar (repetição
    de quadros). Save states antigos feitos com os streams PAL de 25 Hz podem
    ficar incompatíveis e precisam ser recriados; `memcard.ps2`,
    `game_settings.ini` e `states/naruto_jap.ps2` não foram alterados.
  - o `cvm_tool` foi consultado apenas como referência de
    formato/ferramenta externa; os dados portados vieram da ISO japonesa do
    usuário (créditos de ferramentas em `CREDITS.md`).
- **Sincronia da animação de entrada do título/menus no PC (`--ntsc`):**
  os nós de animação de cena/MAX PAL guardam passo por tick `0x133`/`0x170`
  (compensação para a lógica PAL de 25 Hz); com a lógica de 30 Hz do `--ntsc`
  a introdução do título (`title_s.tmp`, novo jogo/carregar jogo) e cenas ADV
  avançavam ~20% mais rápido que o áudio em tempo real do `SOUND.AFS`.
  `ps2::scene_anim_step()` (gancho idempotente em `unit_002F.cpp` via
  `scripts/retime_patch.py`) escala a faixa compensada por 25/30 (5/6) com
  resto fracionário por objeto, mantendo passos `0x100` de gameplay e `--pal`
  nativo intactos; a intro volta a sincronizar com o áudio em Retime Off e On.
  No Android, o JIT ARM64 (`recomp/a64_codegen.cpp`) recebeu os mesmos ganchos
  em `0x001BF9A0` (passo de cena/MAX) e `0x001B8FFC` (acumulador de quadros do
  ator/CCS), com `kCacheVersion` incrementado para forçar a recompilação do
  cache A64 antigo no aparelho; o fallback PAL da ISO no Android mantém a
  escala 5/6 já usada no PC para os CCS de 25 Hz.
- **Bloom/fantasma ao redor dos personagens no GSdx (PC e Android):**
  o host sintético do `pcsx2-gsrunner` não carrega o GameDB do PCSX2, então os
  fixes de hardware do `SLES-55605` (`halfPixelOffset: 2` e `nativeScaling: 2`,
  que alinham/corrigem os post-effects) não eram aplicados; a pirâmide de
  bloom lia os render targets em escala errada e duplicava/deslocava o brilho
  ao redor dos personagens nas cenas de diálogo. `runtime/src/gs/gsdx_ipc.cpp`
  agora passa `UserHacks_HalfPixelOffset=2` e `UserHacks_native_scaling=2` para
  upscale 2x–4x (6x mantém o workaround existente `native_scaling=3`);
  `PS2_GS_OPTS` continua podendo sobrescrever. No Android, o mesmo par de
  opções é enviado ao backend ARMSX2 (`libgsrunner_direct.so`), cujo comando de
  troca de resolução em tempo real (`cmd == 9`) agora mantém
  `native_scaling=Aggressive` em 2x–4x em vez de desligar o hack; a biblioteca
  e o APK release foram recompilados.
- **Atraso do áudio / modos de FPS 30/60/120 e áudio nativo:**
  - o backend GSdx de `:gs` abria uma segunda saída Oboe/AAudio (o
    `SettingsOverride` do GSRunner ainda usava a chave antiga `OutputModule`);
    o helper agora roda com `SPU2/Output/Backend=Null` e o app fica com uma
    única track MMAP de baixa latência;
  - o `:game` passou a abrir AAudio com `AAUDIO_USAGE_GAME` e buffer de 2
    bursts (4 ms) em vez de 3; o timestamp do AAudio fica em ~13–15 ms;
  - o pacing deixou de dormir o campo inteiro (20 ms) no vblank: um callback
    de ~4 ms de tempo emulado (inclusive dentro de `preempt` de um trecho
    longo do jogo) mantém a fila de áudio curta e estável, e a apresentação
    não bloqueia mais a emulação quando o render/GPU atrasa (frames são
    coalescidos em vez de dar underrun);
  - **PC Linux — saída PipeWire direta:** o `ps2run` usa um stream PipeWire
    nativo (`node.latency=64/48000`, callback RT, buffer de 64 frames) em vez
    do SDL/PulseAudio com `pthread` de ~16 ms; sem `libpipewire-0.3` no build
    ele continua no SDL. Ativo o PipeWire, o pacing usa piso de 14 ms e teto de
    18 ms na fila; no SDL/Android permanece 18/24 ms. Medição objetiva no PC
    (beep gerado no SPU2 × captura do monitor do sink): o caminho direto
    PipeWire com folga de 10–14 ms deu **34,6 ms → 13,7 ms** de mediana até o
    monitor; a folga final de 14–18 ms (para não ter underruns em batalha)
    fica em ~17–18 ms, ainda ~16 ms abaixo do SDL/PulseAudio, com ~2 ms de
    fila no ALSA (`delay 96` frames) e 30 fps de render / 60 Hz / lógica 30 Hz
    (`--ntsc`).
  - o seletor de FPS 30/60/120 agora funciona de fato: o valor salvo em
    `game_settings.ini` não é mais sobrescrito pelo toggle de Retime no boot,
    e o alvo de apresentação usa o cap escolhido. Sem `--ntsc` a lógica fica
    no PAL nativo (25 Hz); com `--ntsc` fica em 30 Hz. **“Nativo” não era a
    solução**: o jogo já é ARM64 recompilado nativo e o atraso era o
    buffer/saída do host, não o modo Retime nem a apresentação.
- **GSdx no PC Linux (evitava cair no WebGPU):** o runner Linux do PCSX2 não
  aceitava `-set SPU2/Output/Backend=Null` e encerrava com código 1 antes do
  handshake, então o `ps2run` caía no renderer WebGPU interno. O build do
  GSdx agora aplica `patches/pcsx2-gsrunner-settings.patch` (parser de `-set`
  e `Backend=Null` no `SettingsOverride`), e `scripts/build_gsdx_backend.sh`
  copia `resources/` também de `third_party/pcsx2/bin/resources`; o log passa
  a mostrar `[gsdx] backend ready` e o overlay usa `GSdx` (Vulkan hardware).
- **GSdx em instalação limpa (Android 15):** o app cria
  `files/armsx2_data/ARMSX2/inis` e `cache` em `MainActivity`/`GsService`; sem
  eles o `EmuFolders::SetDataDirectory` falhava no primeiro boot e o backend
  caía silenciosamente para o raster por software (FPS muito baixo e GPU 0%).
- **Uso de GPU real em MediaTek/Mali:** o serviço `:gs` passa a publicar em
  `files/gs_stats.txt` a medição real de uso/tempo de GPU das Vulkan timestamp
  queries do GSdx; o runtime usa KGSL em Adreno e a medição do GSdx quando o
  sysfs MediaTek (`gpu_busy`/GED/devfreq) é inacessível ou fica em 0%. O
  overlay e a linha `[stats]` mostram GPU real em Mali (A05: ~4–17% em jogo).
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
- **Memória no Android (aparelhos de 4 GB):** remoção do `libwgpu_native.so` e
  do GS WebGPU do APK; o PSS do processo principal caiu de ~364 MB para
  ~252 MB, com fallback de raster por software quando o GSdx não inicia.
- **Master Mode / pause:** menu e dica usam a palavra de estado do próprio
  jogo (`0x617CE8`, bit `0x800`); evita heurísticas de raster/textura e o
  aviso `Botón START : Abrir menú` foi removido do HUD.
- **Estabilidade Android:** pausa/retomada em segundo plano libera e recria a
  superfície Vulkan; pacer de apresentação usa timestamps reais do
  `Choreographer` (`32–33 ms` estáveis em 30 Hz).
- **GSdx acima de 1080p:** guardas de upload/readback D3D12 e Vulkan evitam
  corrupção/travamento em 1440p/4K; a superfície é limitada à área útil da
  tela e o aspecto não expande a janela além dela.
- **Diagnósticos:** removidos caminhos fixos de ambiente de desenvolvimento;
  dumps/CSV opcionais usam `PS2_DEBUG_DIR` ou o diretório temporário do
  sistema.

### Desempenho

- **GSdx/Service e IPC no Android:**
  - GSdx Vulkan como padrão, com apresentação direta na `SurfaceView` (sem
    WebGPU, sem readback GPU→CPU e sem blit de apresentação).
  - Processo `:gs` separado vinculado por `bindService` para manter prioridade
    foreground; anel GIF compartilhado, memfd e pipes via `SCM_RIGHTS`.
  - Roteamento do VU1 em thread própria (MTVU On fixo no Android) e remoção
    de `getenv` em hot paths.
  - Reassemblagem de FMV por upload direto, sem strips costurados.
  - Ouvinte de vsync (`Choreographer` por JNI), pacer com fase segura e
    margem de 12 ms, e período real do painel no pace NTSC.
- **Resolução interna e comparação de processos:**
  - Classes de escala por tela curta (720p→2x, 1080p→3x, 1440p→4x, 4K→6x);
    em 2340×1080 o padrão é 3x/1080p real (1536×1344), com presets manuais
    acima da tela permitidos e marcados na interface. Sem redução dinâmica
    adaptativa durante o jogo.
  - Comparação no aparelho de referência (Samsung SM-S916B, Adreno 740, tela
    2340×1080), mesmo save state (`velocidade_ani_luta.ps2`), 2x, alvo 30 fps:
    Service `:gs` = 29,95 fps, CPU real 51,2%, GPU real 47,2%, RAM jogo
    395,7 MB, PSS total 744 MB (main 252 MB + `:gs` 492 MB); in-process =
    29,93 fps, CPU real 49,5%, GPU real 50,8%, RAM jogo 555,9 MB, PSS total
    731 MB. Sem perda mensurável de FPS no Service separado.
- **Renderização/áudio:** otimizações em NEON (IPU YCbCr/IDCT, VU1
  `vfix`/`mac_bits`/`vftoi`), caches de kernel EE/IOP, interpretador IOP e
  wake do ring sem RMW atômico.
- **Runtime Android (Helio G85/Mali):** compilação com `-fvisibility=hidden`,
  acessos à memória guest com globais ocultas (sem GOT) e sem as checagens de
  watchpoints de diagnóstico no release (`PS2_NO_MEM_HOOKS=1`), além de cópia
  em pares de 64 bits nos caminhos de FMV (`fmv_store_strip`/`feed_image`). No
  Galaxy A05, cenas pesadas de FMV/3D subiram de ~10–11 para ~12–14 fps render
  (~21 → ~23–26 campos/s lógicos) em 1x e 2x, com título/menus em 30 fps; o
  limite restante é a CPU do G85 (EE recompilado + IPU + IOP em thread única e
  throttling do big cluster).
- **Builds:** `build_win.py` usa hash de conteúdo no cache de objetos;
  `--march native` por padrão no Windows com opção `--march haswell`.

### Limitações conhecidas

- No Galaxy A05 (Helio G85/Mali-G52) o título/menus rodam a 30 fps, mas cenas
  pesadas de FMV/3D ficam em ~12–14 fps render (~23–26 campos/s) por limite de
  CPU/throttling do aparelho; o perfil Mali (Aniso Off + Nearest) e as
  otimizações de memória/FMV melhoram o resultado sem atingir 30 fps pleno
  nessas cenas.
- O retime de 60 fps continua opcional e **em andamento**: acelera animações
  de luta em 2x; o padrão recomendado é Retime Off (30 fps nativos).
- Código gerado, ELF, ISO, texturas, áudio e save states não fazem parte do
  repositório.
- `libgsrunner_direct.so` é GPL-3.0 (ARMSX2/PCSX2) e roda no processo separado
  `:gs`; o shaderc do zip do ARMSX2 exige baixar glslang/SPIRV-Tools/SPIRV-Headers
  no build Android.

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
