# Créditos e avisos de terceiros

O código original deste projeto é MIT, exceto onde indicado. Ferramentas
externas usadas durante o desenvolvimento e com licenças restritivas **não**
são redistribuídas nem copiadas para este repositório.

## Renderização gráfica

- **PCSX2 / GSdx** — <https://github.com/PCSX2/pcsx2> (GPL-3.0). O backend de
  hardware opcional é um processo separado compilado a partir do código do
  PCSX2 + `patches/pcsx2-gsdx-backend.patch` e
  `patches/pcsx2-d3d12-upscale-guard.patch`. O runtime do recomp permanece MIT.
- **ARMSX2 / pcsx2-gsrunner Android** — derivado do PCSX2/GSdx para ARM64
  Vulkan, distribuído como `libgsrunner.so` (GPL-3.0) separado do app; patch em
  `patches/armsx2-android-gsrunner.patch` e `patches/gsrunner-d3d-renderer-alias.patch`.
- **plutovg** (<https://github.com/sammycage/plutovg>, MIT), **plutosvg**
  (<https://github.com/sammycage/plutosvg>, MIT) e **rapidyaml**
  (<https://github.com/biojppm/rapidyaml>, MIT) — dependências de build do
  backend PCSX2, obtidas por `scripts/build_gsdx_deps.sh` e não linkadas ao
  runtime MIT.
- **wgpu-native / Dawn** — apresentação WebGPU (MIT/Apache-2.0), obtida em
  `scripts/fetch_wgpu.sh` ou embutida nos pacotes Android/Windows.
- **SDL2** — janela, áudio e gamepad (zlib).

## Pesquisa de assets e animação

- **cvm_tool** (JayFoxRox/roxfan) — usado apenas como ferramenta externa para
  inspecionar a ISO do usuário; não é redistribuído.
- **Blender CCS Importer** (Al-Hydra) — usado apenas como referência de
  documentação durante a investigação do formato CCS; nenhum código foi
  copiado e a ferramenta não é redistribuída.
- **7-Zip** (LGPL-2.1+ com restrição unRAR) — usado como ferramenta externa
  para extrair ISOs/containers.
- **pycdlib** (LGPL-2.0) — usado apenas como ferramenta externa de
  desenvolvimento para remontar o ISO9660 do `DATA.CVM` PAL com os streams
  CCS NTSC-J; não é redistribuído.

## Outras referências

- Tabelas VLC adaptadas do **Play!** (BSD 2-clause; aviso em
  `runtime/src/ipu/NOTICE`).
- **ps2sdk** e documentação pública do PS2 como referência de comportamento
  de hardware/sistema.
- **mymc** (Ross Ridge, domínio público) e documentação pública dos formatos
  PSU/MAX/CBS e do sistema de arquivos do Memory Card PS2 como referência para
  o importador em `runtime/src/ps2save.cpp`.

## Dados do jogo

Nenhum código de jogo, modelo, textura, áudio, animação, ISO ou ELF é
redistribuído. Use sua própria cópia legal do disco.
