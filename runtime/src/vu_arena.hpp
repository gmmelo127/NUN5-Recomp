#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2 {

// The VU1 state (Vu0Regs), data memory and the generated-code FlagPipe are
// placed in a low (<4 GiB) mapping so the ARM64 VU1 JIT can address them with
// the 32-bit pointers the WebAssembly translator was written for.
inline constexpr std::size_t kVu1MemSize = 16384;
inline constexpr std::uintptr_t kVuArenaRegsOff = 0x0;
inline constexpr std::uintptr_t kVuArenaMemOff = 0x1000;
inline constexpr std::uintptr_t kVuArenaFlagsOff = 0x6000;
inline constexpr std::size_t kVuArenaSize = 0x8000;

std::uint8_t *vu_arena_base();
void *vu_arena_regs();
std::uint8_t *vu_arena_mem();
void *vu_arena_flags();
bool vu_arena_is_low();

} // namespace ps2
