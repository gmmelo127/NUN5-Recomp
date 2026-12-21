# Android (arm64) — arquitetura, build, uso e menu

App Android local **NUN Recomp** (`com.nun5.recomp`) para **Naruto Shippuden:
Ultimate Ninja 5**. O renderer de hardware é o **GSdx ARM64/Vulkan do ARMSX2**,
executado em um **processo Android separado (`:gs`)** por meio de um `Service`
JNI. O runtime MIT nunca carrega a biblioteca GPL-3.0 no próprio processo.

Nenhum dado do jogo (ISO, ELF, código gerado ou save state) é distribuído:
cada usuário gera/importa os dados na própria máquina/aparelho. No Android, a
recompilação no aparelho é feita pelo **Bunshin64**, o backend AArch64 próprio
do projeto (`recomp/a64*`, `runtime/src/jit/a64*` e `runtime/src/vu_*a64*`).

## Arquitetura

```text
Processo principal (MIT)          Processo :game (MIT)              Processo :gs (GPL-3.0)
com.nun5.recomp                   com.nun5.recomp:game              com.nun5.recomp:gs
├── LauncherActivity              ├── MainActivity (SDLActivity)    └── libgsrunner_direct.so
├── lista de jogos + engrenagem   ├── libmain.so (runtime + jogo)       GSdx/PCSX2/ARMSX2
└── Recomp Settings (launcher)    ├── libSDL2.so (áudio/controles)      swapchain Vulkan própria
                                  ├── SurfaceView + controles touch
                                  └── Recomp Settings + overlay

runtime (:game) ── Unix socket + SCM_RIGHTS (memfd/anel GIF/pipes) ──► GSdx (:gs)
SurfaceView (:game) ───────────── Surface (Intent/Binder) ───────────► apresenta direto
```

- **Lista de jogos como tela inicial:** o app abre em `LauncherActivity`, no
  processo principal, sem iniciar o jogo nem os processos `:game`/`:gs`. A tela
  é responsiva: abre em pé (retrato) por padrão e se adapta ao girar para
  paisagem; ao abrir o jogo (`MainActivity`), a orientação é forçada para
  paisagem (`sensorLandscape`). **Sem nenhuma recompilação/preparação no
  aparelho, o launcher não mostra capa nem nome do jogo**: exibe o fundo
  `assets/fundo_app.png` com as seis camadas `assets/fundo_app_nuvens1..6.png`
  distribuídas uniformemente por toda a largura e altura (3 colunas x 6
  faixas verticais), todas na mesma orientação e movendo-se devagar na mesma
  direção com velocidades levemente diferentes (efeito de nuvens no céu,
  animação leve a ~20 fps), o estado vazio e o botão **ADICIONAR ISO** (e a
  engrenagem de configurações no canto). Quando existe um jogo preparado, o
  card mostra a capa como **miniatura média** com **transparência suave nas
  bordas**, o título à esquerda, a engrenagem **centralizada na direita** e o
  botão **JOGAR** com **efeito reticulado** (grade + retículo) ao fundo, sem
  textos de cabeçalho nem código de plataforma/jogo. Ao tocar em
  **JOGAR** ou na engrenagem as nuvens deslizam para fora da tela e voltam a
  aparecer quando o launcher é retomado/fechado o menu; os botões têm uma
  pequena animação de escala ao pressionar.
- **Capa sob demanda (sem arquivo protegido no APK):** a capa não é embutida no
  pacote; o app baixa a imagem da URL oficial configurada em `CoverLoader`,
  guarda em cache (removido por **Limpar cache**) e mostra um placeholder se
  estiver offline. Também é possível usar um arquivo local `cover.jpg` em
  `Documents/NUN Recomp`. O ícone do app usa a arte de `assets/naruto.ico`
  (ícones adaptativo e legados em `mipmap-*`). O nome do app é
  **NUN Recomp**.
- **Pasta pública de dados:** todos os dados do jogo ficam em
  **`/sdcard/Documents/NUN Recomp`** (`Documents/NUN Recomp`), visível no
  gerenciador de arquivos. O acesso é pedido automaticamente na primeira
  execução conforme a versão do Android: no Android 10 (API 29), permissão de
  armazenamento com armazenamento legado (`requestLegacyExternalStorage`); no
  Android 11+ (API 30–35), **Acesso a todos os arquivos**
  (`MANAGE_EXTERNAL_STORAGE`/`Environment.isExternalStorageManager()`). A
  pasta é criada em todas as versões suportadas (minSdk 29). Além de
  `jogo.iso`, `SLES_556.05`, `recompiled.txt`, `patches.txt`, `memcard.ps2`,
  `states/`, `game_settings.ini` e `recomp/`, pode conter o overlay opcional
  `ntsc_data/` gerado a partir da ISO japonesa.
- **Jogo em processo próprio:** **JOGAR** inicia `MainActivity` no processo
  `:game`; o `MainActivity` permanece sobre `SDLActivity` (paisagem, fullscreen
  imersivo, 60 Hz solicitados ao SurfaceFlinger).
- **Sem WebGPU na apresentação nem fallback WebGPU:** o GSdx renderiza e
  apresenta o próprio quadro na `SurfaceView` via swapchain Vulkan. Não há
  readback GPU→CPU, cópia por shared memory nem blit de apresentação. O APK não
  inclui `libwgpu_native.so`.
- **Sem queda dinâmica de resolução:** a resolução interna escolhida é fixa
  durante o jogo (não existe mais o upscale adaptativo que caía sozinho).
- **Resolução interna por classe de tela:** no modo **Automático**, a escala é
  escolhida pela menor aresta da tela — 720p→2x, 1080p→3x, 1440p→4x,
  4K→6x (abaixo de 720p→1x). Em uma tela 2340×1080, o padrão é **3x, classe
  1080p (1536×1344)**: 1080p real. O usuário também pode escolher manualmente
  1x, 2x, 3x, 4x ou 6x; opções acima da classe da tela continuam disponíveis,
  mas aparecem marcadas como **“acima da tela”**. Para o framebuffer PS2
  512×448, 3x = 1536×1344, 4x = 2048×1792 e 6x = 3072×2688.
- **Fallback por software:** se o serviço GSdx/Vulkan não iniciar, o runtime
  usa o rasterizador de software (`gpu_stub.cpp`) e a apresentação SDL (mais
  lento, mas funcional em aparelhos sem Vulkan).
- O `Service` é vinculado à Activity (`bindService`), mantendo o processo
  `:gs` na prioridade de foreground enquanto o jogo está aberto.

### Licença

- Runtime/recomp/menu Android: **MIT**.
- `libgsrunner_direct.so` (GSdx/PCSX2/ARMSX2): **GPL-3.0**, processo separado,
  comunicação apenas por IPC/Surface do Android. O fonte correspondente está
  em `patches/armsx2-android-gsrunner.patch`, no submódulo `third_party/pcsx2`
  e no script `scripts/android/build_android_gsrunner.sh`.

## Preparação do jogo no aparelho (ISO)

O APK não distribui ISO, ELF, patches derivados nem save states. Na primeira
execução o app mostra uma **tela de boas-vindas** (projeto de fã sem fins
lucrativos, uso de IA, autor `gmmelo`, necessidade de permissão de
armazenamento) e em seguida explica e abre os **diálogos/permissões do
Android** para acesso aos arquivos. Depois disso, o launcher mostra o estado
vazio e **ADICIONAR ISO** (também
disponível em **Recomp Settings → Sistema → Adicionar ISO do jogo
(SLES-55605)** enquanto não há jogo preparado; a opção some depois que a ISO
já está recompilada no app). O fluxo:

1. O seletor de documentos do Android (SAF) pede uma imagem `.iso`.
2. O app copia a ISO para `Documents/NUN Recomp/jogo.iso` em streaming com
   buffer de 4 MiB, atualizando o progresso a cada ~1% (sem varrer a imagem
   inteira: a cópia é uma única passagem sequencial).
3. Lê apenas a estrutura ISO9660 (`SYSTEM.CNF` e o programa de boot), extrai o
   ELF `SLES_556.05` e aplica os quatro fix-ups de modo de vídeo NTSC.
4. Grava `patches.txt`, `recompiled.txt` (marcador de conclusão) e mantém
   `memcard.ps2`/`states/` existentes. Se algo falhar, os arquivos temporários
   são removidos e o jogo anterior permanece intacto.

A tela de progresso (`RecompileProgressView`) é responsiva, mostra fase,
percentual e tamanho copiado, e **mantém a tela ligada** durante o processo
(`FLAG_KEEP_SCREEN_ON` + wake lock de tela com timeout de segurança de 30 min).
Em aparelhos Android recentes, a preparação de uma ISO de 1,8 GB leva poucos
segundos (cópia + extração + patches).

> Nota técnica: o APK não contém código derivado do jogo. O `libmain.so` traz
> apenas o runtime e o **Bunshin64**, o recompilador AArch64 próprio do
> projeto; a partir da ISO/ELF do usuário o app extrai os payloads PRG e
> executa o recompilador **no próprio aparelho**, gravando o cache executável
> em `files/a64cache` (carregado com mmap no processo `:game`). Se o cache
> ainda não existir (por exemplo após limpar os dados do app), o launcher
> recompila automaticamente com barra de progresso. O mesmo recompilador fica
> no processo do jogo como fallback.

## Patch opcional de animações CCS (ISO japonesa)

Em **Recomp Settings → Sistema → Adicionar ISO japonesa (animações CCS)**
(disponível no launcher e no jogo), o app pede a ISO japonesa
(*Naruto Shippuden: Narutimate Accel 2*) pelo seletor SAF, explica que o patch
**altera as animações dos ultimate jutsus** para as versões de 30 fps mantendo
o restante do jogo PAL (menus, textos, texturas e scripts originais) inalterado
— o jogo não é localizado em pt-BR — e avisa
que são necessários **cerca de 1,7 GB de espaço livre** no armazenamento antes
de continuar. O app confere o espaço livre e recusa com aviso se for
insuficiente.

O patch é aplicado localmente pelo `NtscCcsPatcher` (Java, sem copiar a ISO
inteira): lê `DATA/DATA.CVM` das duas ISOs por acesso aleatório ao descritor
do SAF, descriptografa o diretório ROFS interno, substitui somente os 194
streams CCS de 30 fps (187 `STR/D*.CCS` + 7 `SCENE/PPT*.CCS`) e reescreve o
`DATA.CVM` PAL com os demais arquivos intactos, em streaming, para
`Documents/NUN Recomp/ntsc_data/DATA/DATA.CVM.tmp` (~785 MB); ao terminar,
substitui `DATA.CVM` atomicamente e grava `DATA/NTSC_CCS.FLAG`. Em caso de
falha o temporário é removido e o overlay anterior permanece.

O `host/main.cpp` detecta `Documents/NUN Recomp/ntsc_data/DATA/NTSC_CCS.FLAG`
e passa `--disc-overlay` ao runtime, que aplica o overlay sem modificar a ISO
PAL original. O patch pode ser refeito/trocado a qualquer momento; reinicie o
jogo (volte à lista e abra **JOGAR** novamente) para ativar o novo overlay.
Nenhum dado derivado das ISOs é incluído no APK/repositório. **Apagar jogo
(ISO)** também remove `ntsc_data/`.

## Desempenho em MediaTek/Mali, latência e remoção do jogo

- **Instalação limpa do GSdx no Android 15:** `MainActivity.ensureGsdxResources()`
  e `GsService.onCreate()` criam `files/armsx2_data/ARMSX2/inis` e
  `files/armsx2_data/ARMSX2/cache`. Sem isso, `EmuFolders::SetDataDirectory`
  falhava (`ENOENT`) no primeiro boot, o backend saía com código 0 e o runtime
  caía silenciosamente no raster por software (FPS muito baixo, sem uso de GPU).
  Com GSdx Vulkan ativo, o Galaxy A05 (Helio G85/Mali-G52 MC2) abriu o jogo com
  renderização por hardware; o log do serviço mostra `Vulkan`/`Mali-G52 MC2`.
- **Uso real de GPU em MediaTek/Mali:** em muitos kernels MediaTek o GED/devfreq
  é root-only e `/sys/kernel/gpu/gpu_busy` fica em `0%` mesmo com a GPU
  trabalhando. O serviço `:gs` publica a cada ~0,2 s em `files/gs_stats.txt` a
  medição real das Vulkan timestamp queries do GSdx (uso e ms médio por quadro);
  o runtime usa KGSL em Adreno e, quando o contador sysfs não existe, usa essa
  medição do GSdx para **Uso GPU real** e **Uso GPU GS** no overlay e na linha
  de estatísticas. No A05 isso passou a mostrar ~4–17% em jogo (1x/2x) em vez
  de `0%`; no título a 30 fps ~15–17%.
- **OSD/notificações do ARMSX2 desativados:** o `GSRunner::SettingsOverride` e
  o `GSRenderer` do `libgsrunner_direct.so` não habilitam mais o OSD de
  estatísticas/mensagens do ARMSX2 no canto da tela, e `GSDumpReplayer::RenderUI()`
  (texto "Dump Frame"/"Packet Number" no canto superior direito) também é
  compilado fora do runner embarcado; o app usa apenas seu próprio overlay de
  desempenho no topo central.
- **Otimizações de CPU no runtime Android:** no release Android o runtime é
  compilado com `-fvisibility=hidden`, os acessos à memória guest usam globais
  ocultas (endereçamento PC-relativo em vez de GOT) e as checagens de
  watchpoints de diagnóstico ficam compiladas fora (`PS2_NO_MEM_HOOKS=1`). O upload/reassemblagem de FMV (`fmv_store_strip` e
  `feed_image`) copia pares de pixels PSMCT32 em blocos de 64 bits. No A05
  (Helio G85, big cluster com throttling em ~0,85–1,2 GHz sob carga), cenas
  pesadas de FMV/3D subiram de ~10–11 fps render (~21 campos/s lógicos) para
  ~12–14 fps (~23–26 campos/s) em 1x e 2x; título/menus continuam em 30 fps.
  O restante do custo nessas cenas é o código EE recompilado, o decodificador
  IPU de FMV e o interpretador IOP em uma única thread; 30 fps plenos em cenas
  pesadas não são atingíveis no Helio G85.
- **Perfil automático para Mali entry-level:** na primeira execução o app
  consulta o renderer EGL (cacheado em `recomp_android_settings`). Em GPUs
  **Mali-G31/G51/G52/G57/G68/G76/G77/G78** (por exemplo Mali-G57 MC2 do
  Helio G99/A15), o perfil inicial desliga **Anisotropia** e usa **Filtro
  Nearest**: o filtro anisotrópico do GSdx é implementado em shader e, nessas
  GPUs, derrubava 1080p real (3x) de ~29–30 fps para ~15 fps com GPU 100%. Os
  dois valores continuam editáveis no menu; a migração acontece uma única vez
  por instalação (`mali_profile_v1`). Medido no Galaxy A15 (Helio G99, Mali-G57
  MC2, tela 1080p, state salvo, 3x/1080p real): anisotropia > 0 ficava em
  ~15,7 fps com GPU 100%; com Off + Nearest ficou em ~29,5–30 fps. Em 2x a
  30 fps também é estável.
- **Métricas físicas da tela:** `MainActivity` envia a resolução física do
  aparelho ao runtime (`nativeSetScreenSize`). Eventos de redimensionamento do
  SDL não alteram mais a classe de resolução (o SDL podia reportar 1280×720 em
  vez do drawable 2340×1080 e causar quedas dinâmicas 3x→2x→1x). Assim, a
  resolução interna escolhida permanece estável durante o jogo.
- **Latência dos controles touch:** `nativeVirtualPad` agora aplica o estado do
  pad PS2 diretamente no processo `:game` pela thread da UI, sem esperar o
  render thread executar `poll()` (que podia ficar ocupado submetendo/apresentando
  frames). `poll_port()` continua mesclando teclado/controle físico.
- **Apagar jogo (ISO):** em **Recomp Settings → Sistema → Apagar jogo (ISO)**
  (no launcher ou no jogo) há confirmação; a ação remove `jogo.iso`,
  `SLES_556.05`, `patches.txt`, `recompiled.txt` e o overlay opcional
  `ntsc_data/` e retira o jogo da lista. Save states, `memcard.ps2` e
  `game_settings.ini` são preservados. No jogo, o jogo é fechado antes e a
  exclusão termina no launcher.
- **Timing NTSC nativo (30 fps):** o host Android sempre passa `--ntsc` ao
  runtime (lógica a 30 Hz / 60 campos NTSC, como na versão japonesa), em vez
  do modo PAL 25 Hz; com o overlay `ntsc_data` os CCS rodam a 30 Hz nativos e,
  sem ele, os CCS PAL de 25 Hz usam a escala 5/6.
- **Timing das animações (título/cenas/atores) no Android:** o JIT ARM64
  (`recomp/a64_codegen.cpp`) aplica os mesmos ganchos do PC em `0x001BF9A0`
  (passo de animação de cena/MAX, escala 5/6 em lógica NTSC) e `0x001B8FFC`
  (acumulador de quadros do ator/CCS, escala 5/6 para os streams PAL de 25 Hz
  quando o jogo roda em NTSC). O `kCacheVersion` do cache A64 foi incrementado:
  no primeiro boot após atualizar, o cache antigo é descartado e o jogo é
  recompilado automaticamente no aparelho.
- **Bloom/post-effects no GSdx Android:** o runtime envia ao backend ARMSX2 os
  fixes do GameDB do `SLES-55605` (`UserHacks_HalfPixelOffset=2` e
  `UserHacks_native_scaling=2`) em 2x–4x; o comando de troca de resolução em
  tempo real mantém `native_scaling=Aggressive` nessa faixa (6x continua com o
  `native_scaling=3` já usado para o cenário). Isso remove o fantasma/halo
  duplicado ao redor dos personagens nas cenas de diálogo.

## Controles touch e overlay

- **Menu do jogo:** na tela do jogo existe apenas um **ícone translúcido de 3
  barras** no canto superior direito. Os antigos botões de texto da barra
  (MENU, FPS, EDITAR, SALVAR etc.) foram removidos. Tocar nas 3 barras abre o
  Recomp Settings; o jogo e o áudio ficam pausados enquanto o menu está aberto.
- **D-pad:** quatro botões direcionais separados em cruz, no estilo do controle
  de PS2, com espaçamento central livre (sem sobreposição entre os braços) e a
  mesma estética translúcida dos demais botões. Os quatro botões direcionais
  movem-se juntos no modo de edição.
- **Editar posição:** em **Controles → Editar posição dos botões** o menu
  fecha e os controles podem ser arrastados; toque no botão flutuante **✓ OK**
  para salvar o layout em `SharedPreferences` (`touch_overlay`) e sair da
  edição.
- **Controle físico USB/Bluetooth (até 2 jogadores):** `InputManager` detecta
  gamepads/joysticks USB/Bluetooth conectados; os controles na tela são
  ocultados automaticamente (o ícone de 3 barras continua acessível). Em
  **Controles → Habilitar controles na tela** o jogador pode forçar a exibição
  dos controles mesmo com um controle conectado; a preferência fica em
  `[android] touch_controls` no INI.
  - **Escolher o controle na lista:** em **Controles → Controle do Jogador 1**
    e **Controle do Jogador 2** um diálogo lista `Automático`, `Nenhum`, o
    **controle usado anteriormente** (mesmo desconectado), os controles
    conectados via `InputManager` e os **controles Bluetooth encontrados**,
    inclusive **não pareados**. Ao abrir, o app pede as permissões de
    Bluetooth (Android 12+: `BLUETOOTH_SCAN`/`BLUETOOTH_CONNECT`; Android
    10/11: localização) e inicia uma busca curta; dispositivos pareados e
    descobertos aparecem na hora. Selecionar um dispositivo Bluetooth não
    pareado grava a preferência e dispara `createBond()` (diálogo de
    pareamento do Android); quando o controle conectar como `InputDevice`, ele
    é associado pelo nome guardado. Cada controle físico fica exclusivo de um
    jogador: escolher o mesmo aparelho do outro jogador troca as atribuições;
    o `Automático` reserva primeiro os escolhidos explicitamente e depois
    entrega os livres em ordem. Controles além dos dois primeiros são ignorados.
  - **Remapear botões:** **Controles → Remapear botões — Jogador 1/2** abre um
    diálogo escuro com os 16 comandos do PS2 (Cross, Círculo, Quadrado,
    Triângulo, L1/L2/R1/R2, L3/R3, Start/Select e D-Pad). Toque no comando e
    pressione um botão ou use um gatilho/eixo do controle para capturar; o
    diálogo permite alternar entre Jogador 1/2, restaurar o padrão e fecha
    com o mapeamento salvo na hora. O padrão reconhece botões Android
    (`KEYCODE_BUTTON_*`), D-Pad por teclas ou eixos HAT e gatilhos por
    `LTRIGGER`/`RTRIGGER`/`BRAKE`/`GAS` ou eixos `Z/RZ`/`RX/RY` unidirecionais;
    o analógico direito é detectado automaticamente (Xbox em RX/RY, demais em
    Z/RZ).
  - **Persistência compartilhada:** atribuições e mapas ficam em
    `SharedPreferences` e no `game_settings.ini` na seção `[gamepad]`
    (`player1_device`, `player2_device`, `player1/2_device_name`,
    `p1_*`/`p2_*`), lidos pelo processo `:game` ao retomar e gravados a cada
    alteração. No Android o subsistema de gamepad do SDL não é usado: o
    `GamepadManager` decodifica os eventos Android e envia o estado já
    remapeado por `nativeGamepadState` para os ports 0/1 do runtime (o menu de
    configurações suspende os controles físicos enquanto está aberto).
  - **Controle na interface do app:** o launcher, o Recomp Settings e os
    diálogos (lista de controles e remapeamento) navegam com o controle
    físico: D-pad ou analógico esquerdo move o foco (com repetição), `A`
    confirma, `B`/Voltar retorna, `L1`/`R1` trocam de aba (ou de jogador no
    remapeamento) e no launcher o foco tem contorno branco/laranja. Ao abrir
    o remapeamento, use D-pad para escolher o comando e `A` para capturar.
  - **Select+Start:** em qualquer tela do jogo, pressionar **Select+Start**
    juntos abre o **Recomp Settings**; repetir o combo (ou `B`) fecha/pausa.
    Com o menu aberto a emulação **fica pausada** no vblank (`g_menu_paused`
    também é respeitado no modo threaded) e o áudio para; ao fechar o jogo
    retoma. Salvar/carregar estado fecha o menu antes de pedir a gravação para
    que o pedido seja processado na hora.
  - **Controles na tela:** ao conectar um controle USB/Bluetooth, os controles
    touch são ocultados automaticamente (mesmo que "Habilitar controles na
    tela" estivesse ligado antes; a opção é redefinida nessa conexão e pode
    ser reativada em **Controles** enquanto o controle estiver conectado).
- **Layouts:** em **Controles → Layout dos controles** escolha entre
  **Clássico** (com o analógico direito na tela) e **Toque na direita**. No
  novo layout o analógico direito some: arraste o dedo em qualquer área livre
  da metade direita da tela para controlar a câmera (o deslocamento desde o
  ponto inicial vira o eixo direito, com feedback visual translúcido).
- **Botão RUN (L2):** no layout **Toque na direita**, ao segurar o analógico
  esquerdo para cima aparece um botão pequeno **RUN** acima dele; leve um
  segundo dedo até esse botão para fixar **L2** pressionado (correr) até
  soltar o analógico esquerdo. O L2 virtual também fica aceso enquanto o RUN
  estiver fixado.
- **Cores dos botões de face:** ao pressionar, o contorno de **X** fica azul
  claro, **Triângulo** verde claro, **Quadrado** rosa claro e **Bola/Círculo**
  vermelho claro, em todos os layouts.
- **Vibração:** quando **Ativar vibração** e o botão correspondente estiverem
  ligados em **Controles**, o aparelho vibra brevemente ao pressionar X,
  Quadrado, Triângulo, Bola, Start, Select, R1, R2, L1, L2 (inclusive pelo
  botão RUN) e as setas direcionais.
- **Overlay de desempenho:** centralizado no topo, com três modos em
  **Controles → Overlay de desempenho**:
  - **Completo:** FPS (render e lógica), frametime, CPU/GPU reais do aparelho,
    RAM do jogo e RAM do aparelho/dispositivo, com avisos de economia de
    bateria e estado térmico quando aplicáveis.
  - **Compacto:** uma única linha horizontal, centralizada, com
    `FPS · frametime · RAM do jogo · RAM do aparelho`.
  - **Off:** oculta o overlay.
- **Cores do FPS:** verde em 30 fps (`>= 29,5`), laranja em queda moderada
  (`25–29,5`) e vermelho em queda forte (`< 25`); para o modo 60 Retime, azul
  em 60 fps (`>= 55`), laranja em `45–55` e vermelho abaixo de `45`.

## Menu Recomp Settings (Android)

O menu é uma interface nativa translúcida (`RecompMenuView`) compartilhada
entre a lista de jogos (`LauncherActivity`) e o jogo (`MainActivity`), com
layout moderno e responsivo: painel centralizado com largura máxima, cartões
de opção com descrição em **texto ampliado**, rolagem vertical por arraste com
**inércia ao soltar o dedo** (`OverScroller`/`VelocityTracker`), barra de
rolagem à direita, **deslize horizontal animado troca de aba** (o conteúdo
acompanha o dedo e desliza suavemente, com retorno elástico se não trocar) e
cinco abas em pílulas: **Gráficos**, **Controles**, **Saves**, **Sistema** e
**Sobre**, reposicionadas em uma linha no modo largo e em duas linhas
centralizadas (3 + 2) no celular estreito. Textos ampliados, dicas que
**quebram em quantas linhas forem necessárias** (altura dinâmica das linhas,
sem cortar texto) e valores/estados **centralizados verticalmente à direita**,
sem sobrepor a dica. Animação de escala/realce ao pressionar linhas, abas e
botões.

As preferências ficam em `SharedPreferences` (`recomp_android_settings`), mas
o app **obedece e sincroniza `Documents/NUN Recomp/game_settings.ini`** nos
dois sentidos (`GameSettingsIni`): ao abrir o menu/iniciar o jogo os valores do
INI têm prioridade (`resolution`, `aspect`, `texture_filter`, `aniso`, `retime`,
`fps`, as chaves Android `volume`, `vibration`, `touch_alpha`,
`control_layout`, `perf_mode`, `keep_screen_on`, `touch_controls` e a seção
`[gamepad]`), e cada
alteração no menu é gravada no INI preservando comentários, seções e opções
não editadas pelo app.

### Abas

- **Gráficos**
  - **Resolução interna:** Automático (classe da tela) ou 1x/2x/3x/4x/6x.
    Presets acima da classe da tela são permitidos e marcados **“acima da
    tela”**; o upscale não cai sozinho durante o jogo.
  - **Proporção de tela:** `Auto`, `16:9`, `4:3`, `21:9` e `32:9`. `Auto`
    segue a proporção física do aparelho (e ajusta o FOV a ela); as demais
    ajustam o FOV do runtime e o `AspectRatioType` do GSdx via IPC
    (`kCmdAspect`), adicionando barras pretas quando necessário (na tela
    2340×1080, `16:9` exibe barras laterais corretas).
  - **Filtro de textura:** Bilinear (padrão), Nearest ou Auto.
  - **Anisotropia:** Off, 2x, 4x, 8x ou 16x.
  - **FPS (apresentação):** 30, 60 ou 120 fps (`nativeApplyFps` ajusta a
    apresentação em tempo real; a lógica NTSC continua a 30 Hz).
  - **Retime 60 (experimental):** lógica a 60 Hz com compensação experimental.
  - **Resolução da tela:** mostra a resolução física usada como referência.
- **Controles**
  - **Controle do Jogador 1 / Controle do Jogador 2:** escolhe na lista o
    controle USB/Bluetooth de cada jogador (Automático/Nenhum/aparelho), sem
    permitir que o mesmo controle controle os dois jogadores.
  - **Remapear botões — Jogador 1 / Jogador 2:** captura botões/gatilhos para
    cada comando do PS2, com opção de alternar o jogador e restaurar o padrão.
  - **Restaurar mapeamento padrão:** volta os mapas dos dois jogadores ao
    padrão Android.
  - **Layout dos controles:** Clássico ou Toque na direita (arraste na metade
    direita + botão RUN/L2 ao segurar o analógico esquerdo para cima).
  - **Opacidade dos botões touch:** 100% a 20%.
  - **Overlay de desempenho:** Completo, Compacto ou Off.
  - **Editar posição dos botões:** fecha o menu e entra no modo de arrastar
    (somente com o jogo em execução); durante a edição aparece na tela um
    botão circular **✓ OK** que salva o layout e sai da edição.
  - **Ativar vibração dos botões:** único controle de vibração, liga/desliga a
    vibração ao pressionar os botões touch (X, Quadrado, Triângulo, Bola,
    Start, Select, R1, R2, L1, L2/RUN e setas direcionais).
  - **Habilitar controles na tela:** força os controles touch mesmo com um
    controle USB/Bluetooth conectado (caso contrário são ocultados
    automaticamente).
- **Saves**
  - **States salvos (miniaturas):** abre o menu de states salvos em
    `Documents/NUN Recomp/states/` com miniatura, data, tamanho e botões
    **Carregar**/**Apagar**; no jogo também permite **Salvar novo estado**
    (arquivo `estado_AAAAMMDD_HHMMSS.ps2`). No launcher o menu é somente para
    visualizar/apagar.
  - **Importar save do PS2:** aceita saves individuais **`.psu`** (EMS/
    uLaunchELF), **`.cbs`** (CodeBreaker) e **`.max`** (Action Replay MAX), que
    são inseridos no `memcard.ps2` (substituindo o save do mesmo jogo e
    preservando os demais, com backup `memcard.ps2.bak`), imagem completa de
    Memory Card PS2 de 8 MiB (8.388.608 bytes crus ou 8.650.752 bytes com ECC)
    ou save state do projeto (`.ps2`, >= 20 MB). Disponível no launcher e no
    jogo.
  - **Salvar/Carregar estado rápido:** gravam/lêem `states/naruto.ps2` com
    miniatura quando o jogo está aberto (no launcher aparecem como “Somente
    no jogo”).
- **Sistema**
  - **Volume do jogo:** barra deslizante de 0% a 100%, aplicada ao áudio do
    jogo (`nativeSetVolume` escala as amostras na saída SDL/AAudio/PipeWire).
  - **Atualizar aplicativo:** movido para a aba **Sobre** (botão provisório
    “Em breve” para a futura busca/instalação de atualizações pelo GitHub).
  - **Sobre:** versão atual do app, texto **feito de fã para fã, sem fins
    lucrativos**, aviso de que o projeto **usa IA**, texto do autor (**não sou
    desenvolvedor, apenas um apaixonado por tecnologia aprendendo**, nick
    **gmmelo**), link clicável do projeto no GitHub
    (`https://github.com/gmmelo127/NUN5-Recomp`), atualizador e informações de
    log/licenças.
  - **Adicionar ISO japonesa (animações CCS):** seletor SAF da ISO japonesa
    com aviso sobre os ultimate jutsus e o espaço livre necessário (~1,7 GB);
    gera o overlay `Documents/NUN Recomp/ntsc_data`. Disponível no launcher e
    no jogo quando há jogo preparado.
  - **Adicionar ISO do jogo (SLES-55605):** aparece somente no launcher e
    somente enquanto a ISO ainda não foi recompilada no app; abre o seletor de
    ISO e prepara o jogo em `Documents/NUN Recomp` com barra de progresso.
  - **Limpar cache do aparelho:** remove os caches temporários do app
    (`cache/`, cache externo e code cache). Não apaga jogo, saves, memory card
    nem configurações.
  - **Manter tela ligada:** mantém o aparelho acordado durante o jogo.
  - **Apagar jogo (ISO):** remove a ISO e os arquivos preparados e tira o
    jogo da lista; saves, save states e memory card são mantidos.
  - **Fechar jogo:** encerra o processo do jogo (`:game`) e o `GsService`
    (`:gs`) e volta para a lista de jogos (`LauncherActivity`) sem fechar o
    aplicativo — o processo principal permanece vivo.

Não há mais **“Fechar menu”** no Sistema (use o **X** no canto superior do
painel) nem os antigos **“Importar dados do jogo”** / **“Sair do jogo”**; a
ISO é selecionada pelo próprio app (ou enviada por adb/script em
desenvolvimento).

## Save states compactos e menu de states

O runtime grava os save states com compactação **zlib** (`N5STZ01` + tamanho
bruto + tamanho comprimido + dados): um state típico de 40–80 MB cai para
~4–6 MB (5–15%), tanto no PC quanto no Android. O carregador aceita também os
states antigos sem compressão (`PS2STATE`), mantendo compatibilidade. No
Android, cada state salvo pelo jogo ganha uma miniatura JPEG capturada da
`SurfaceView` via `PixelCopy` em `states/thumbnails/<nome>.jpg`; o menu
**Saves → States salvos (miniaturas)** lista os arquivos com miniatura, data e
tamanho, permitindo salvar novos estados, carregar ou apagar.

## Segundo plano, retomada e diagnóstico repetido

O app pausa a emulação (`nativeSetAppPaused`) ao ir para segundo plano e só
retoma depois que a `SurfaceView` recriada é entregue ao backend GSdx; o
`libgsrunner_direct.so` mantém uma segunda referência (`ANativeWindow_acquire`)
para o swapchain Vulkan até `UpdateDisplayWindow` trocar de janela com
segurança. No modo serve, o `ServeLoop` também drena `Host::RunOnCPUThread`
com timeout curto no `poll()` do pipe de comandos, para que a troca de
superfície seja aplicada mesmo com o runtime pausado. O `FILE*` do pipe de
comandos é configurado com `setvbuf(_IONBF)`: o `poll()` no fd não enxerga
comandos que o stdio já teria pré-lido para o buffer de usuário, o que
travava o runtime em `fetch_vram()` (4 MB de VRAM) ao iniciar um FMV. No lado
Java, `sendSurfaceToGs()` ignora callbacks duplicados da mesma superfície e
`ps2_gsrunner_set_android_surface()` coalesce pedidos
(`s_surface_update_pending`): duas recriações rápidas do swapchain no mesmo
`ANativeWindow` também podiam abortar o driver Adreno
(`gsrunner.log: Aborting application`).

Cada nova falha (hang, crash ou watchdog de UI) grava novamente
`recomp/falha_motivo.txt`, que só é apagado quando o popup é efetivamente
mostrado. A recuperação (`RECUPERADO`) não apaga mais o marcador e o
fechamento normal mantém falhas ainda não exibidas, então erros sucessivos
voltam a aparecer no popup a cada ocorrência. O launcher verifica se o
processo `:game` ainda está vivo (`ActivityManager`) antes de consumir
`sessao_ativa`/`falha_motivo.txt`, evitando que abrir o app por cima do jogo
em segundo plano apague a sessão ou mostre uma falha falsa. A janela de
medição de FPS também é reiniciada ao pausar/retomar para não reportar queda
fictícia de FPS.

## Diagnóstico de FPS, travamentos e crashes

O app grava eventos em **`Documents/NUN Recomp/recomp/diagnostico.log`**
(rotação automática para `diagnostico.anterior.log` ao passar de 512 KB):

- **FPS baixo:** o `MainActivity` lê a telemetria nativa (`nativePerfText`, que
  funciona mesmo com o overlay desligado) a cada atualização (~1 s) e registra
  `[FPS_BAIXO]` quando o FPS render fica abaixo de 80% do alvo (30/60/120) por
  três amostras seguidas ou média de 72% em três amostras.
- **FPS variando:** registra `[FPS_VARIANDO]` quando a faixa min–max das
  últimas 6 amostras passa de `max(8, 35% do alvo)` com mínimo abaixo de 92%
  do alvo.
- **Jogo travado (frames parados):** se a telemetria nativa não muda por mais
  de 8 s com o jogo em primeiro plano e o menu fechado, grava
  `[FALHA] Jogo travou: sem atualização de quadros ...` em
  `recomp/falha_motivo.txt`; quando os quadros voltam, registra
  `[RECUPERADO]` e limpa o motivo pendente.
- **Interface/app travado:** `UiHangGuard` mantém um heartbeat de 500 ms na
  thread de UI em `LauncherActivity` e `MainActivity`; se a UI ficar mais de
  10 s sem responder, grava o motivo em `recomp/falha_motivo.txt`.
- **Crashes Java:** `CrashGuard` registra `[CRASH_JAVA]` com stack trace e o
  motivo em `falha_motivo.txt`.
- **Crashes nativos do jogo:** o host Android instala handlers de sinal
  (`SIGSEGV`, `SIGABRT`, `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGTRAP`) que gravam
  `[CRASH_NATIVO]` e o sinal em `falha_motivo.txt`/`diagnostico.log`.
- **Sessão ativa:** `MainActivity` mantém `recomp/sessao_ativa` durante a
  sessão e o remove em saída normal (`Fechar jogo`, `Apagar jogo` ou
  finalização da Activity). Se o processo for morto/morrer sem finalização
  normal, o marcador permanece.
- **Popup na próxima abertura:** ao voltar ao launcher (ou reabrir o app), se
  existir `falha_motivo.txt`/`sessao_ativa`, o app mostra o diálogo
  **“Falha anterior no jogo”** com o motivo detectado, os últimos eventos do
  log e o caminho de `diagnostico.log`, e consome os marcadores para não
  repetir o aviso.

## Requisitos de build

- Android SDK com `platforms;android-35`, `build-tools;35.0.0`,
  `platform-tools`, `cmake;3.22.1` e `ndk;27.2.12479018`.
- JDK 17 ou 21.
- Fonte do SDL2 2.30.11 (`PS2_SDL2_DIR`).
- Fonte do ARMSX2 para compilar o serviço GSdx (`ARMSX2_DIR`), ou um
  `libgsrunner_direct.so` já compilado.

O APK não usa `generated/naruto/`: o build Android ativa o recompilador ARM64
genérico no aparelho (`PS2_A64_RECOMP=ON` e `PS2_GENERATED=` vazio). O código
do jogo é gerado e armazenado no próprio aparelho a partir da ISO/ELF do
usuário (`files/a64cache`); nem o APK nem o repositório carregam código
derivado do jogo.

Todos os módulos nativos usam páginas de 16 KB
(`-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384`). O APK não inclui
mais `libwgpu_native.so`.

## 1. Backend GSdx (ARMSX2)

```bash
export ANDROID_HOME="$HOME/Android/Sdk"
export ARMSX2_DIR=/caminho/ARMSX2-master
scripts/android/build_android_gsrunner.sh
```

O script aplica `patches/armsx2-android-gsrunner.patch` na árvore do ARMSX2,
compila o alvo `gsrunner_direct`, instala o `.so` otimizado em
`android/app/src/main/jniLibs/arm64-v8a/libgsrunner_direct.so` e copia
`shaders/` e `fonts/` para `android/app/src/main/assets/armsx2/resources/`.

## 2. Compilar o APK

```bash
export ANDROID_HOME="$HOME/Android/Sdk"
export PS2_SDL2_DIR=/caminho/SDL2-2.30.11

scripts/android/build_android.sh
```

Saída: `android/app/build/outputs/apk/release/app-release.apk` (na release
0.3, o APK pronto também é distribuído como
`naruto5-recomp-0.3-android-arm64.apk`, sem dados nem código derivado do
jogo).

## 3. Instalar o APK e preparar o jogo

```bash
scripts/android/build_android.sh
adb install -r android/app/build/outputs/apk/release/app-release.apk
```

Abra **NUN Recomp**, conceda o acesso aos arquivos quando solicitado (a pasta
`Documents/NUN Recomp` é criada automaticamente) e toque em **ADICIONAR ISO**
para escolher a imagem `.iso` do jogo. O progresso aparece na tela e o jogo é
preparado em `Documents/NUN Recomp` sem precisar de PC.

Em desenvolvimento também é possível enviar os arquivos por adb/script:

```bash
scripts/android/install_android.sh
```

| arquivo no PC | destino em `Documents/NUN Recomp` | descrição |
| --- | --- | --- |
| `games/naruto/patched/SLES_556.05` | `SLES_556.05` | ELF do jogo com patches de vídeo |
| `jogo.iso` | `jogo.iso` | imagem do disco (obrigatória) |
| `games/naruto/patches.txt` | `patches.txt` | patches de runtime |
| `games/naruto/memcard.ps2` | `memcard.ps2` | memory card (opcional) |

O botão **JOGAR** só aparece/habilita quando `recompiled.txt`, `jogo.iso` e
`SLES_556.05` existem em `Documents/NUN Recomp`. Saves de PS2 podem ser
importados pelo menu (aba **Sistema**), tanto na lista de jogos quanto em jogo.

## 4. Logs e ajustes

- Log principal da activity/runtime:
  `/sdcard/Documents/NUN Recomp/recomp.log`
- Log do serviço GSdx (processo `:gs`):
  `/data/user/0/com.nun5.recomp/files/gsrunner.log` (via `run-as` em build
  debug).
- Telemetria de GPU do serviço GSdx (timestamp queries Vulkan):
  `/data/user/0/com.nun5.recomp/files/gs_stats.txt` (escrita pelo processo
  `:gs` e lida pelo runtime para o overlay).
- `env.txt` em `Documents/NUN Recomp` aceita `CHAVE=VALOR`, uma por linha. Exemplos:
  - `PS2_STATS=1` — linha por segundo no log.
  - `PS2_GS_MODE=service` (padrão) / `inprocess` (diagnóstico/comparação) —
    backend.
  - `PS2_GS_BACKEND=software` — força o fallback de raster por software.
  - `PS2_GS_UPSCALE=N` — sobrescreve a escala interna para testes.
  - `PS2_DEBUG_DIR=/caminho` — dumps/CSV de diagnóstico.
  - `PS2_OVERLAY=0` — esconde o texto de desempenho coletado pelo runtime.

### Serviço `:gs` e modo in-process

O padrão é o backend GSdx no processo separado `:gs`, que mantém o FPS do
renderer e isola o código GPL-3.0 do runtime MIT. O modo `inprocess` existe
apenas para diagnóstico e não deve ser distribuído, pois mistura o código MIT
ao backend GPL-3.0 no mesmo processo.

## 5. Problemas comuns

- **Tela preta/erro Vulkan:** confirme driver Vulkan do aparelho; o app cai
  para o raster de software se o GSdx não iniciar.
- **Serviço `:gs` lento:** mantenha o app em primeiro plano ao testar; o
  `bindService` mantém o processo `:gs` em grupo foreground.
- **Launcher sem capa/nome do jogo:** é o estado normal quando não há jogo
  preparado; toque em **ADICIONAR ISO**, conceda o acesso aos arquivos e
  selecione uma ISO válida (`SYSTEM.CNF`/`SLES-55605`). A pasta de dados é
  `Documents/NUN Recomp`.
- **Importação recusada:** confirme que a ISO é a do Naruto Shippuden: Ultimate
  Ninja 5 (SLES-55605), ISO9660, e que há espaço livre suficiente para a cópia.
- **Save recusado na importação:** use um save individual `.psu`/`.cbs`/`.max`,
  uma imagem de Memory Card PS2 de 8 MiB (8.388.608 ou 8.650.752 bytes) ou um
  save state do projeto (`.ps2`, >= 20 MB). Formatos como `.p2s`, `.psv`,
  `.xps`, `.sps` ou pastas de save extraídas não são aceitos diretamente.
