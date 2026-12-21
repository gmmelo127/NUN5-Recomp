#pragma once

#include "ps2/vu_ops.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace ps2::vu::jit {

// Compile the WebAssembly module produced by vu_jit.cpp into native AArch64
// code. Returns nullptr when the build/target has no native JIT or the module
// cannot be translated.
ProgramFn arm64_compile_wasm(const std::uint8_t *wasm, std::size_t size);

// Direct VU1 microcode -> AArch64 compiler (no wasm/IR). Used on Android
// ARM64 builds instead of the wasm translation path.
ProgramFn arm64_compile_vu(const std::uint8_t *code, std::uint32_t entry);
ProgramFn arm64_compile_vu0(const std::uint8_t *code, std::uint32_t entry);

// Compile one complete VU1 code image ahead of play and register the native
// function for every reachable entry offset inside `ranges` ([start, end) VU
// byte addresses). The entry point is selected at run time from the current
// VU entry (see current_entry()), so dynamic jump targets do not need a
// separate compilation. Returns false when the image cannot be compiled.
bool arm64_register_vu_image(const std::uint8_t *code,
                             const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges);
// Same for the 4 KB VU0 microprogram image/entry space.
bool arm64_register_vu0_image(const std::uint8_t *code,
                              const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges);

} // namespace ps2::vu::jit
