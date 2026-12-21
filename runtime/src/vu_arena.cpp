#include "vu_arena.hpp"

#include "ps2/cpu.hpp"
#include "ps2/vu_ops.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ps2 {

namespace {

static_assert(sizeof(Vu0Regs) <= kVuArenaMemOff - kVuArenaRegsOff, "Vu0Regs does not fit in the low arena");
static_assert(kVuArenaMemOff + kVu1MemSize <= kVuArenaFlagsOff, "VU1 memory does not fit in the low arena");
static_assert(sizeof(vuops::FlagPipe) <= kVuArenaSize - kVuArenaFlagsOff, "FlagPipe does not fit in the low arena");

std::uint8_t *alloc_arena() {
#if defined(__linux__)
    const std::uintptr_t candidates[] = {
        0x20000000ull, 0x28000000ull, 0x30000000ull, 0x38000000ull, 0x40000000ull,
        0x48000000ull, 0x50000000ull, 0x58000000ull, 0x60000000ull, 0x68000000ull,
        0x70000000ull, 0x78000000ull, 0x10000000ull, 0x18000000ull,
    };
    for (int fixed = 0; fixed < 2; ++fixed) {
        for (std::uintptr_t cand : candidates) {
            int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
            if (fixed == 0) flags |= MAP_FIXED_NOREPLACE;
#endif
            void *p = ::mmap(reinterpret_cast<void *>(cand), kVuArenaSize, PROT_READ | PROT_WRITE, flags, -1, 0);
            if (p == MAP_FAILED) continue;
            const std::uintptr_t got = reinterpret_cast<std::uintptr_t>(p);
            if (got != cand || got >= 0x100000000ull) {
                ::munmap(p, kVuArenaSize);
                continue;
            }
            std::memset(p, 0, kVuArenaSize);
            return static_cast<std::uint8_t *>(p);
        }
#ifndef MAP_FIXED_NOREPLACE
        break;
#endif
    }
#endif
    void *p = nullptr;
    if (::posix_memalign(&p, 64, kVuArenaSize) != 0 || !p) return nullptr;
    std::memset(p, 0, kVuArenaSize);
    return static_cast<std::uint8_t *>(p);
}

} // namespace

std::uint8_t *vu_arena_base() {
    static std::uint8_t *base = [] {
        std::uint8_t *b = alloc_arena();
        std::fprintf(stderr, "[vu-arena] base %p low=%d\n", static_cast<void *>(b),
                     b && reinterpret_cast<std::uintptr_t>(b) + kVuArenaSize <= 0x100000000ull ? 1 : 0);
        return b;
    }();
    return base;
}

bool vu_arena_is_low() {
    const std::uintptr_t b = reinterpret_cast<std::uintptr_t>(vu_arena_base());
    return b != 0 && b + kVuArenaSize <= 0x100000000ull;
}

void *vu_arena_regs() {
    static void *ptr = [] {
        std::uint8_t *b = vu_arena_base();
        if (!b) return static_cast<void *>(nullptr);
        return static_cast<void *>(::new (b + kVuArenaRegsOff) Vu0Regs());
    }();
    return ptr;
}

std::uint8_t *vu_arena_mem() {
    std::uint8_t *b = vu_arena_base();
    return b ? b + kVuArenaMemOff : nullptr;
}

void *vu_arena_flags() {
    static void *ptr = [] {
        std::uint8_t *b = vu_arena_base();
        if (!b) return static_cast<void *>(nullptr);
        return static_cast<void *>(::new (b + kVuArenaFlagsOff) vuops::FlagPipe());
    }();
    return ptr;
}

} // namespace ps2
