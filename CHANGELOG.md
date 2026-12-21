# Changelog

Histórico das versões publicadas. Cada versão lista as mudanças em relação à
versão anterior.

## 0.3 — 2026-12-20

### Adicionado

- **Android arm64 oficial (NUN Recomp, `com.nun5.recomp`):**
  - App com lista de jogos, adição de ISO, preparação/recompilação no próprio
    aparelho e Recomp Settings compartilhado entre o launcher e o jogo.
  - **Bunshin64:** backend de recompilação AArch64 próprio do projeto, que
    traduz o código do Emotion Engine (R5900) e os microprogramas de VU1/VU0
    para ARM64 nativo no aparelho. O código gerado fica no cache local; o APK
    não contém código derivado do jogo.
  - Backend **GSdx ARM64/Vulkan (ARMSX2, GPL-3.0)** em processo separado
    (`:gs`), com apresentação direta na `SurfaceView` e fallback de raster por
    software. O runtime MIT não carrega a biblioteca GPL no próprio processo.
  - Controles touch com layouts Clássico e Toque na direita, botão RUN para L2,
    edição de posição, vibração e opacidade configuráveis.
  - Suporte a controles USB/Bluetooth remapeáveis para dois jogadores e
    navegação dos menus por controle.
  - Overlay de desempenho (Completo/Compacto), FPS 30/60/120, resolução interna
    automática por classe de tela ou manual, proporção, filtro e anisotropia.
  - Aba Saves com miniaturas, importação de Memory Card/save compatível,
    salvar/carregar estado e opção de remover o jogo preparado.
  - Modo NTSC 30 fps (como na versão japonesa) e suporte a páginas de 16 KB.
- **Patch opcional de animações CCS a 30 fps (PC e Android):** gera um overlay
  local usando a ISO japonesa (*Narutimate Accel 2*) para substituir apenas as
  animações dos ultimate jutsus, mantendo textos, menus, texturas e scripts da
  ISO PAL original (o jogo não é localizado em pt-BR).
- **Save states compactos (PC e Android):** compressão zlib com leitura
  compatível dos estados antigos; no Android, lista de estados com miniaturas.
- **Importação direta de saves individuais do PS2 (`.psu`, `.cbs`, `.max`) no
  PC e Android:** os saves são convertidos e inseridos (ou substituem o save
  do mesmo jogo) no Memory Card do projeto, preservando os demais e criando
  backup `memcard.ps2.bak`. No Android fica em **Saves → Importar save do
  PS2**; no PC use `./jogar.sh --importar-save arquivo` ou
  `ps2save-import --memcard ... arquivo`.
- **Master Mode / pausa:** menu e dica usam o estado real do jogo, sem
  heurísticas de raster nem aviso desenhado no HUD.

### Corrigido

- **Flash branco ao segurar L2/zoom (PC e Android):** o `XGKICK` do VU1 agora
  entrega o pacote de forma assíncrona, mantendo os dados válidos enquanto o
  VU1 continua escrevendo.
- **Velocidade e sincronia em 30 fps (PC e Android):** correções de timing do
  modo NTSC; animações de luta voltam à velocidade original e intro/cutscenes
  sincronizam com o áudio.
- **Android — estabilidade gráfica e de renderização:** corrigida a corrupção
  de pacotes GIF no recompilador ARM64 que causava artefatos de linhas/vértices,
  crescimento do stream Vulkan e queda do backend GSdx; corrigido o travamento
  do backend GSdx/Vulkan em carregamentos pesados que deixava o jogo no raster
  por software (~3 fps); corrigidos travamentos ao retomar o app em segundo
  plano, ao recriar a superfície Vulkan e durante FMV/logo.
- **GSdx (PC e Android):** removido o bloom/fantasma ao redor dos personagens
  em 2x–4x; corrigidos upload/readback em 1440p/4K e a inicialização do backend
  no Linux.
- **Áudio (PC e Android):** corrigidos atraso e saída duplicada no Android,
  bloqueio do render pelo áudio e latência no Linux (PipeWire).
- **Build e instalação:** instalador Windows e toolchain mais confiáveis,
  correção de caminhos e remoção de artefatos obsoletos.

### Melhorado

- **Desempenho Android:** otimizações ARM64/NEON, renderização GSdx no processo
  `:gs`, perfil automático para GPUs Mali entry-level, resolução fixa por
  classe de tela (sem quedas dinâmicas), input touch de baixa latência e áudio
  AAudio de baixa latência.
- **Desempenho PC:** saída PipeWire nativa no Linux, apresentação sem prender a
  emulação quando a GPU atrasa e build incremental.
- **Estabilidade geral:** correções de memória, superfície e serviço GSdx no
  Android; ajustes de frame pacing e renderização no PC.

### Limitações conhecidas

- O jogo é PAL (textos/menus em espanhol/inglês conforme a ISO), sem tradução
  em pt-BR.
- O Retime de 60/120 fps é opcional e está em desenvolvimento; o modo
  recomendado é 30 fps nativos.
- No Android, o GSdx exige Vulkan; sem ele o jogo usa o raster por software,
  lento em cenas 3D.
- É necessária uma ISO própria (`SLES-55605`); nada do jogo é distribuído.

## 0.2 — 2026-12-13

### Adicionado

- **GSdx como renderer padrão no PC**, com seleção de API
  (Auto/D3D12/D3D11/Vulkan) e fallback para o WebGPU interno; backend incluído
  nos pacotes Windows e Linux.
- **Troca de renderer/API com reinício automático** do backend e retomada do
  jogo.
- **Aspecto Automático** pela proporção do monitor e escala **6x (4K)** no
  GSdx/WebGPU.
- Pacotes Windows (instalador NSIS e `.7z` portátil com toolchain) e Linux
  (`tar.xz`), com instalação mais rápida e build incremental.
- Suporte a ISO extraída em diretório.

### Corrigido

- Corrupção da paleta da fumaça/poeira depois das FMVs.
- Imagem corrompida ou travada em resoluções acima de 1080p no WebGPU.
- Queda de FPS em cenas 3D no Windows causada pelo MTVU (agora desligado por
  padrão).
- Menu de pausa do Master Mode fechando sozinho e dica indevida na tela.
- Falhas de build/instalação e processos pendentes no instalador Windows.
- Seleção de API DirectX (D3D11/D3D12) no GSdx.

### Melhorado

- Padrão de 30 fps nativos (velocidade original); modo 60 fps opcional em
  desenvolvimento.
- Frame pacing, apresentação e IPC em lote; otimizações de renderização e
  build.
- Menu DEBUG removido da build normal (disponível apenas com
  `PS2_DEV_BUILD=ON`).

## 0.1 — 2026-11-15

Versão inicial para Windows e Linux.

### Adicionado

- Recompilação estática do Emotion Engine (R5900) para C++ nativo e VU1 AOT.
- Runtime PS2 (EE, VU, GS por WebGPU/raster por software, SPU2, IPU e IOP) e
  launcher.
- Pacotes Windows (instalador e toolchain portátil) e Linux (toolchain).
- Instalação com detecção de ISO, geração de build, atalhos e criação de
  memory card novo.
- Recomp Settings (display, save states, câmera invertida e R1/L1), escala
  interna e filtro bilinear.
- Frame pacing por vblank de 60 Hz e otimizações do caminho de draw.
