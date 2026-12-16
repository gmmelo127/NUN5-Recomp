# Linux — instalação, uso e solução de problemas

Este guia cobre o código-fonte e os pacotes Linux x86_64. Para jogar com o
pacote pronto, extraia `naruto5-recomp-toolchain-0.2-linux-x86_64.tar.xz` e
execute `./instalar.sh /caminho/Naruto5.iso`.

## 1. Requisitos

- Linux x86_64 com driver **Vulkan** funcionando (Mesa/RADV, NVIDIA ou Intel).
- Compilador com C++20 `<format>`: `g++` 13+ ou `clang++` 14+.
- `cmake` 3.20+, `ninja` e `python3`.
- **SDL2 com headers de desenvolvimento** (`libsdl2-dev` / `SDL2-devel`). Sem
  os headers o runner é compilado sem janela e não abre o jogo.
- Para o backend GSdx (opcional): `clang++`, os submódulos do PCSX2
  (`git submodule update --init --recursive`) e as dependências de build do
  PCSX2 (`plutovg`, `plutosvg`, `rapidyaml`; veja abaixo).

Pacotes por distribuição:

```bash
# Debian / Ubuntu / Mint
sudo apt install g++ cmake ninja-build python3 libsdl2-dev libvulkan1 mesa-vulkan-drivers

# Fedora
sudo dnf install gcc-c++ cmake ninja-build python3 SDL2-devel vulkan-loader mesa-vulkan-drivers

# Arch / Manjaro
sudo pacman -S gcc cmake ninja python sdl2 vulkan-radeon
# Intel: vulkan-intel | NVIDIA: vulkan-nvidia

# openSUSE
sudo zypper install gcc-c++ cmake ninja python3 SDL2-devel libvulkan1 Mesa-libvulkan1
```

Confirme as versões:

```bash
g++ --version    # 13+
cmake --version  # 3.20+
ninja --version
python3 --version
```

Se o `g++` for antigo: `CXX=clang++ ./instalar.sh /caminho/Naruto5.iso`.

## 2. Instalar a partir da ISO

```bash
git clone --recurse-submodules <URL-do-repositorio> ps2-web-recomp
cd ps2-web-recomp
./instalar.sh /caminho/Naruto5.iso
```

O `instalar.sh`:

1. verifica as dependências e o compilador;
2. chama `scripts/port.sh` para extrair a ISO, traduzir o ELF para C++ em
   `generated/naruto/` e compilar `build/native-naruto/ps2run`;
3. tenta compilar o backend GSdx (GPL-3.0) quando o submódulo PCSX2 e o Clang
   estão disponíveis. Sem ele, o jogo cai no renderer WebGPU interno (mais
   lento).

Se a ISO não for informada, o script procura `jogo.iso` na pasta atual e nas
pastas acima.

Builds subsequentes são incrementais. O primeiro build leva alguns minutos.

## 3. Jogar

```bash
./jogar.sh
./jogar.sh /caminho/outra.iso
```

O log principal fica em `games/naruto/last_run.log`. O backend GSdx é o padrão
quando disponível; o renderer e a API podem ser trocados em **Recomp Settings**
no jogo. Para forçar pela linha de comando:

```bash
PS2_GS_BACKEND=software ./jogar.sh   # força o renderer WebGPU interno
PS2_GS_BACKEND=gsdx ./jogar.sh       # força o GSdx (se instalado)
```

## 4. Backend GSdx (opcional)

O GSdx usa o PCSX2 como processo separado. Para compilar a partir do código:

```bash
git submodule update --init --recursive
scripts/build_gsdx_deps.sh       # plutovg/plutosvg/rapidyaml em build/deps
scripts/build_gsdx_backend.sh    # pcsx2-gsrunner + resources em build/native-naruto/gsdx
```

O script aplica `patches/pcsx2-gsdx-backend.patch` e
`patches/pcsx2-d3d12-upscale-guard.patch` na árvore `third_party/pcsx2` e
compila com Clang. Para usar dependências instaladas em outro prefixo:

```bash
PCSX2_PREFIX="/opt/plutovg;/opt/plutosvg;/opt/ryml" scripts/build_gsdx_backend.sh
```

O backend também é procurado ao lado do `ps2run` (`gsdx/pcsx2-gsrunner`) e em
`toolchain/gsdx/` nos pacotes. Sem o binário ou sem Vulkan, o jogo usa o
renderer WebGPU interno.

## 5. Problemas comuns

- **`Build ausente`** — rode `./instalar.sh` primeiro.
- **Erro de `<format>` ou `g++` antigo** — instale GCC 13+ ou use
  `CXX=clang++ ./instalar.sh ...`.
- **Faltam `cmake`/`ninja`/Python/SDL2** — instale os pacotes da seção 1. O
  `instalar.sh` lista exatamente o que está faltando.
- **Tela preta / `no Vulkan device` / `WebGPU unavailable`** — teste o driver
  com `vulkaninfo`; em notebook com GPU híbrida use
  `DRI_PRIME=1 ./jogar.sh`.
- **Jogo lento** — confira no log se `[gsdx] backend ready` aparece. Se estiver
  usando WebGPU interno, instale o backend GSdx; se já estiver no GSdx, reduza
  resolução/anti-aliasing/anisotropia no Recomp Settings.
- **Remover build e cache** — `./desinstalar.sh` (não toca na ISO nem nos saves).

## 6. Conteúdo do pacote Linux

Os pacotes de release incluem `toolchain/` com SDL2, wgpu-native, GSdx e
ferramentas de build. A árvore de código-fonte não inclui `toolchain/`: ela
baixa `wgpu-native` no primeiro setup e usa a SDL2 do sistema.

Nada no repositório é código do jogo. O código gerado em `generated/` e a build
em `build/` são derivados da sua ISO e não devem ser publicados.
