# Changelog

## 0.2 — correções finais (2026-12-13)

### Fixed
- **Resolution above 1080p no longer corrupts/freezes.** The wgpu upload
  buffer was fixed at 8 MB; a 1440p frame is 14.7 MB and 4K is 33 MB, so
  `wgpuQueueWriteBuffer` was rejected (`would end up overrunning the bounds`)
  and every present was dropped. The buffer is now sized for 4K; a live
  720p → 1440p change was verified without validation errors.
- **GSdx and WebGPU use PCSX2 native scaling:** 720p/900p=2x, 1080p=3x,
  1440p=4x, 4K=6x (3072x2688). The Windows `pcsx2-gsrunner.exe` was rebuilt
  with the D3D12/Vulkan upload/readback guards; 1440p/4K run on D3D12.
- **Renderer/API switch restarts reliably on Windows.** The restart now uses
  `CreateProcessW` (the MinGW/Zig `_execv` failed with spaces/redirected
  consoles); if the restart state cannot be loaded, the game boots normally
  instead of closing.
- **Master Mode menu on Select+Start stays open.** The auto-close used the
  pause-only flag (`master_mode_menu_active`), closing the menu one frame
  after opening it in the world. It now uses `master_mode_active` (scene 4:
  world and pause). There is no on-screen hint, and the game-drawn
  `Botón START : Abrir menú` prompt is removed from the HUD texture.
- **Aspect Auto** reads the device/monitor aspect (16:9 fallback) and adapts
  FOV and presentation; 4:3/16:9/21:9/32:9/Fit remain available.
- **Bilinear is the default texture filter.** Nearest/Auto remain in the menu.
- **Setup 0.2.** The wizard bitmap still said `RECOMP 0.1`; it now says
  `RECOMP 0.2` (title/metadata/GUI/registry were already 0.2).

## 0.2

Release focused on stability and on the original game timing. The default is
the native **30 fps** game speed.

### Fixed
- **FMV no longer corrupts the particle palette.** The synthetic FMV
  reassembly used to write its composite texture over the game's particle
  CLUT (`CBP 0x2C84`), so the battle smoke/dust rendered as hard opaque
  polygons. The runtime now saves the VRAM region the synthetic texture will
  cover and restores it when the movie ends (`[fmvsave]`/`[fmvrestore]`).
- **MTVU Off is now the default — this was the real cause of the Windows
  "30 fps" lag.** With MTVU On the VU1 worker thread is idle while the EE
  blocks in the VU-thread handoff (`sync_vu_thread`/`wait_for_work`); on
  Windows this added latency and dropped 3D scenes to ~30 fps. With MTVU Off
  the game keeps 60 fps. Linux does not show the regression, but Off is also
  slightly faster there and is the default on both platforms.
- **D3D renderer-name fix.** PCSX2's GSRunner accepts `dx11`/`dx12`, but the
  recomp sent `d3d11`/`d3d12`; the D3D12/D3D11 backends exited with code 1
  and silently fell back to Vulkan. The IPC now maps `d3d11 -> dx11` and
  `d3d12 -> dx12`, and the project patch also accepts both spellings.
- **Installer boot/exploration runs use the software GS.** With GSdx and no
  window the game stopped at `[iop-tty] SNDBASE:Debug Printf Off` during the
  installer's boot test/exploration, so the setup appeared frozen. The
  headless runs now set `PS2_GS_BACKEND=software` (port_win.py/port.sh).
- **Install no longer explores the whole game by default.** The packages ship
  `games/naruto/entries.txt` (a list of code entry-point addresses, no game
  code) and `scripts/vu1_manifest.txt`; the installers pass `--no-explore` and
  do a single build. The previous Windows flow ran up to 4 exploration passes
  of 12000 frames and rebuilt all 1500+ generated units each round, which
  could take a very long time. Reinstalls now reuse the existing folder
  (`games/`, `generated/`, `build/` are preserved), and `build_win.py` keys
  the object cache by source content instead of mtime, so rewriting identical
  generated files no longer triggers a full recompile. The Windows installer
  also detects the previous install (last path/common paths) and preselects
  it.
- **Single API option; DirectX presentation is back.** The redundant Graphic
  API item was removed. The single **API** item now controls both the GSdx
  renderer and the wgpu presentation: Auto/D3D12/D3D11/Vulkan. D3D12/D3D11
  pair the GSdx DirectX backend with a DirectX 12 presentation, Vulkan uses
  Vulkan for both, and Auto picks the platform default. The GSdx runner and
  the wgpu DX12 presentation both use the bundled `dxcompiler.dll`.
- **Fixed the >1080p screen corruption.** The GSdx internal upscale is capped
  at 3x (4x/6x corrupt the image above 1080p); the presentation scales the 3x
  image to 1440p/4K. A windowed surface is clamped to the desktop work area,
  and aspect correction no longer grows the window beyond it.
- **FPS default is the presented 30 fps for the native game.** The menu FPS
  is the presentation rate; with Retime Off the native 30 fps now defaults to
  30 instead of presenting duplicated 60 Hz frames, so external counters such
  as MSI Afterburner read 30. The 60 fps retime uses 60; 120 remains for
  high-refresh displays. The title shows both FPS Lógica and FPS Render.
- **Master Mode hint only while paused, with GSdx.** The game's menu-state
  word at `0x617CE8` sets bit `0x800` only while the Master Mode pause is
  open; the world, the opening cutscene and Mode Select keep it clear (battle
  uses `0x2020`). The runtime now uses that flag instead of raster/texture
  heuristics, so the hint/menu cannot appear in the world and work with GSdx.
- **NSIS installer uses the entry-point list instead of four long
  explorations.** The setup called `port_win.py --frames 12000 --rounds 4`
  even though the package ships `entries.txt`, so it spent a long time
  exploring with no visible progress. It now passes `--no-explore` when the
  list exists and shows the detail log; the first build still compiles the
  game on Windows (Zig cannot build under Wine).
- **Installer no longer hangs or leaves a headless process behind.** Headless
  exploration and the boot smoke test run with `PS2_GS=off` (no wgpu device)
  and have timeouts; closing the setup kills the child. A leftover headless
  process also made the game look slow, because it kept using the GPU/CPU.
- **Extracted ISO folder support.** `--disc` accepts a directory. The runtime
  assigns synthetic LSNs and reads the files from the tree, so the game can be
  run from an extracted ISO folder; `scripts/disc.py` and the installers
  accept a folder too.
- **Pause-menu modding.** The Master Mode Start screen is a 2D radial menu
  (`advgauge.ccs` plus `advmap/advstatus/advitem/continue/maptip`) drawn over
  the frozen world; `home.ccs` is the house/hub menu. `scripts/extract_pause.py`
  extracts those CCS scripts and their 393 asset paths/symbols, and
  `PS2_DUMP_TEX_ALL` captures the UI atlases from VRAM. The composed screen is
  captured with `PS2_PRESENT_DUMP`. See `docs/MODS-PAUSE.md`.
- **Texture dump uses the CLUT, RGBA alpha and a C/C++ view for CCS.** PSMT4/PSMT8 dumps
  now resolve the palette loaded by TEX0/TEXCLUT (the previous images wrote the
  raw palette index, so they looked corrupted). `PS2_DUMP_TEX_RGBA=1` writes
  PAM RGBA, preserving transparency, so the text does not blend into a black
  background; the menu's text atlas is readable after a vertical flip. `scripts/ccs2cpp.py` converts a `.ccs` into
  `.ccs.h`/`.ccs.cpp` (assets, symbols and the original bytecode) plus an
  annotated listing; it is a data representation, not a decompilation of the
  script VM.
- **Windows performance checked under Wine/Proton.** `build_win.py` now uses
  `--march native` by default (the setup compiles on the target), with
  `--march haswell` for a portable build. `docs/TESTES-WINE.md` has the exact
  Wine/Proton commands and measured results.
- **PS2_PERF/PS2_VU_STATS removed from the launchers.** They add measurable
  overhead (and only print on a clean exit); enable them only for diagnostics.
- **Windows package ships the 0ccef7d runner** (built from the project's
  PCSX2 revision) with the D3D alias. D3D12 is still the default API, with the
  D3D12 -> D3D11 -> Vulkan fallback.
- **Windows GSdx now defaults to D3D12**, with an automatic fallback
  **D3D12 -> D3D11 -> Vulkan**, and a new **Recomp Settings > GSdx API**
  option (Auto / D3D12 / D3D11 / Vulkan). The integration used to force
  Vulkan; the native D3D12/D3D11 path is the better choice on Windows.
  PCSX2 2.x has D3D11, D3D12, OpenGL and Vulkan (not D3D9/10). The fallback
  only runs when the API is Auto.
- **Use the runner from the project's PCSX2 revision (0ccef7d).** A runner
  built from 8f1e37b59 was slower in our tests; the 0ccef7d build is the
  recommended one.
- **GSdx IPC command batching.** A battle sent many small pipe commands per
  frame (one per GIF segment). On Windows each `WriteFile` costs much more
  than a Linux `write()`, which showed up as EE/dispatch time in the `[perf]`
  line and as battle lag. Command headers are now buffered and written in a
  few calls per presented frame.
- **Windows build/link fixed.** `memory.cpp` no longer includes
  `<execinfo.h>`/`backtrace()` on Windows, and the build scripts embed
  `hw.wgsl` (`kHwShader`), which the 0.2 GPU renderer requires. The installer
  now shows the last lines of `install.err.log` and the full log paths when
  the build fails, instead of a bare "veja install.log".
- **60 fps retime fixes kept for the non-battle screens**: title/menu timers,
  Mode Select, clouds, noren banners, lanterns and the character animation
  step (half-step / content-tick gates, R329-R336).

### In progress
- **Real 60 fps.** The optional 60 fps mode still runs the battle character
  animations at 2x (the jump and the keyframed root motion). It is marked
  "(em andamento)" in the settings menu and remains **Off** by default. The
  native 30 fps path is the supported, correct-speed path for this release.
- Pose interpolation for 30 Hz logic + 60 Hz presentation is experimental and
  currently unstable (`PS2_INTERP_SYNC` can raise SIGFPE).

### Renderer
- **Renderer option in Recomp Settings** (GSdx / WebGPU). **GSdx is the
  default** on Linux and Windows; the internal WebGPU renderer remains as the
  fallback (and as an explicit choice). The choice is saved in
  `game_settings.ini` and applied on the next start.
- **The packages bundle the GSdx backend** in `toolchain/gsdx/`, so the
  installed game runs on the PCSX2 hardware renderer without a separate
  build: Linux ships the ELF `pcsx2-gsrunner` + `resources/`; Windows ships
  `pcsx2-gsrunner.exe` + its runtime DLLs + `D3D12/` + `resources/`.
- **Win32 port of the backend IPC**: the recomp now spawns the runner with
  `CreateProcess`, anonymous pipes and inherited section handles (the POSIX
  path used `posix_spawn`/`memfd`/fds). The PCSX2 patch reads the handles via
  `PS2_GS_*_HANDLE`.
- **Windows runner build script** (`scripts/build_gsdx_backend_win.ps1`):
  applies `patches/pcsx2-gsdx-backend.patch`, builds `pcsx2-gsrunner.exe` with
  Visual Studio/CMake and stages the runtime DLLs (`deps/bin`), `D3D12/`,
  `resources/` and the GPL notices next to it. The release already includes a
  prebuilt runner; the script is for rebuilding/updating it.

### Build
- `PS2_DEV_BUILD=ON` compiles the developer tools: the DEBUG settings section,
  Select+Start / controller Back+Start to open it, and the F12 screenshot.
  Release builds (the default, `PS2_DEV_BUILD=OFF`) do not include them.
- Large development artifacts are ignored by git (savestates, RAM dumps,
  probe output, local `game_settings.ini`).
