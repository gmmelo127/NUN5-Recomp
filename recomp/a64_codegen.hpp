#pragma once

// Bunshin64 — ARM64 AArch64 backend for the recompiler. It consumes the same
// Translation units as the C++ generator (recomp/codegen.cpp) and emits
// AArch64 machine code that runs with the runtime's UnitFn ABI
// (Cpu&, entry, depth). The internal a64 filename/prefix is kept for
// compatibility with existing build scripts and caches.

#include "a64_abi.hpp"
#include "codegen.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace recomp::a64cg {

struct Unit {
    std::uint32_t base{};
    std::uint32_t size{};
    std::uint32_t function_offset{}; // offset into Program::code
    std::unique_ptr<std::uint16_t[]> entries;
    std::uint32_t entry_count{};
    // Byte offsets in Program::code of the fixed 4-instruction MOVZ/MOVK
    // sequences loading the helpers table (X23) and entry-map pointer (X21).
    // They are patched again when a compiled cache is mapped in a new process.
    std::uint32_t helpers_reloc{};
    std::uint32_t entries_reloc{};
};

struct Module {
    std::string name;
    std::uint32_t fixed_base{};
    std::uint32_t size{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> checks;
    std::vector<Unit> units;
};

struct CompiledProgram {
    std::vector<std::uint8_t> code;
    std::vector<Unit> main_units;
    std::vector<Module> modules;
};

// helpers_ptr is the address of the runtime's a64abi::A64Helpers table. The
// generated code keeps it in a callee-saved register; on-device compilation
// happens in the same process that executes the code, so the address is known
// at generation time.
CompiledProgram compile(const std::vector<Translation> &translations, std::uint64_t helpers_ptr);

} // namespace recomp::a64cg
