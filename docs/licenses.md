# Licenças e créditos das ferramentas

Este documento resume as licenças dos componentes distribuídos no código-fonte
e nos pacotes de release. O texto legal completo de cada componente acompanha
os arquivos indicados e prevalece sobre este resumo.

## Tabela de licenças

| Componente | Onde aparece | Licença | Observações |
| --- | --- | --- | --- |
| Código original do recomp (`host/`, `recomp/`, `runtime/`, scripts, docs) | repositório e pacotes | **MIT** | veja `LICENSE` |
| GSdx / PCSX2 (`pcsx2-gsrunner`, `pcsx2-gsrunner.exe`) | `toolchain/gsdx/` nos pacotes; processo separado | **GPL-3.0** | derivado do PCSX2 + `patches/pcsx2-gsdx-backend.patch` e `patches/pcsx2-d3d12-upscale-guard.patch` |
| ARMSX2 / `libgsrunner_direct.so` | APK Android, processo `:gs` separado | **GPL-3.0** | derivado do PCSX2/GSdx para ARM64 Vulkan; patch `patches/armsx2-android-gsrunner.patch` |
| SDL2 | janela, áudio, input | **zlib** | `sdl2/LICENSE.txt` nos pacotes e `android/app/src/main/java/org/libsdl/app` |
| wgpu-native / wgpu / Dawn | apresentação WebGPU no desktop/web (não usada no Android) | **MIT / Apache-2.0** | ver licenças do release `wgpu-native`; build de navegador via Emscripten (MIT/UIUC) |
| Zig | toolchain Windows | **MIT** | `toolchain/zig/LICENSE` no pacote Windows |
| Python | toolchain Windows | **PSF-2.0** | `toolchain/python/LICENSE.txt` no pacote Windows |
| CMake, Ninja | build Linux/desenvolvimento | **BSD-3-Clause** (CMake) / **Apache-2.0** (Ninja) | ferramentas de build; não são linkadas ao runtime |
| plutovg, plutosvg, rapidyaml | dependências de build do backend GSdx | **MIT** | obtidas por `scripts/build_gsdx_deps.sh`; não linkadas ao runtime MIT |
| Tabelas VLC do decoder de vídeo | `runtime/src/ipu/tables.hpp` | **BSD-2-Clause** | derivadas do Play!; aviso em `runtime/src/ipu/NOTICE` |
| Dados do jogo (ISO, ELF, texturas, som, código gerado) | não distribuídos | **pertencem aos titulares do jogo** | cada usuário gera a build com sua própria ISO |

## GPL-3.0 (GSdx/PCSX2 e ARMSX2)

O runtime do recomp é MIT, mas o backend de renderização por hardware é
derivado do **PCSX2/GSdx** (GPL-3.0) e, no Android, do **ARMSX2** (também
GPL-3.0). Para manter essa separação:

- o GSdx roda em um **processo separado** (`pcsx2-gsrunner`;
  no Android, `libgsrunner_direct.so` no processo `:gs` do app) e se comunica com o runtime MIT apenas por IPC (pipes,
  memória compartilhada e arquivos de estado);
- os patches que produzem esses binários estão no repositório
  (`patches/pcsx2-gsdx-backend.patch`, `patches/pcsx2-d3d12-upscale-guard.patch`,
  `patches/armsx2-android-gsrunner.patch`), junto com os scripts de build em
  `scripts/build_gsdx_backend.sh`, `scripts/build_gsdx_backend_win.ps1` e
  `scripts/android/build_android_gsrunner.sh`;
- o código-fonte correspondente é o submódulo `third_party/pcsx2` na revisão
  indicada (`0ccef7d` / PCSX2) mais os patches do projeto, ou a árvore do
  ARMSX2 usada no build Android.

Quem redistribuir os binários do backend deve cumprir a GPL-3.0: disponibilizar
o código-fonte correspondente (incluindo os patches) e os avisos de licença,
sem misturar o código GPL ao código MIT de forma que remova essa separação.
Os arquivos `toolchain/gsdx/SOURCE.txt` dos pacotes indicam a revisão usada.

O backend é opcional: sem ele, ou definindo `PS2_GS_BACKEND=software`, no
desktop/web o jogo usa o renderer WebGPU interno do runtime MIT e no Android o
fallback de raster por software sobre SDL (mais lento em ambos os casos).

## Outras ferramentas e marcas

- Ferramentas externas usadas apenas em pesquisa e desenvolvimento — **não
  redistribuídas**: `cvm_tool` (JayFoxRox/roxfan), Blender CCS Importer
  (Al-Hydra), 7-Zip, NumPy. Consulte [CREDITS.md](../CREDITS.md).
- **Naruto Shippuden: Ultimate Ninja 5**, PlayStation e marcas associadas
  pertencem a seus respectivos titulares. Este projeto não é afiliado nem
  endossado por eles e não distribui dados do jogo.

## Uso de releases e código-fonte

- **Código MIT:** pode ser usado, modificado e redistribuído mantendo o aviso
  de copyright e a licença MIT.
- **Binários GPL-3.0:** podem ser redistribuídos sob GPL-3.0 com oferta de
  código-fonte correspondente; não há garantia de qualquer tipo.
- **Conteúdo do jogo:** não é licenciado por este projeto. Use somente uma ISO
  que você possua legalmente e não publique o C++ gerado, ELFs ou saves
  extraídos do jogo.
