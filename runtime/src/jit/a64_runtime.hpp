#pragma once

#include <cstdint>
#include <string>

namespace ps2::jit {

// Compile the game (ELF + code-window overlays present in app storage) with
// the ARM64 backend and register the generated units/modules. Called once at
// startup from register_generated_code() in the generic (no game-derived code)
// Android build.
bool a64_boot();

// Run the ARM64 recompiler on the device (launcher/preparation process) and
// persist the compiled image under <internal>/a64cache. The game process loads
// it through a64_boot(). Only generic recompiler + user's own ELF/ISO data.
bool a64_precompile(const std::string &public_dir, const std::string &internal_dir);

// Compile a small code slice from the current guest RAM around `pc` and
// register it as a fixed-base module. Used by dispatch when no translated
// entry exists for a pc: self-modifying code windows, images loaded into
// empty ELF segments and entries the static analysis could not see.
bool a64_lazy_compile(std::uint32_t pc);

} // namespace ps2::jit
