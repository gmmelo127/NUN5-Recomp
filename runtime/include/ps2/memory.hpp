#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#define PS2_MEM_INLINE __forceinline
#else
#define PS2_MEM_INLINE inline __attribute__((always_inline))
#endif

namespace ps2 {

inline constexpr std::uint32_t kRamSize = 32u << 20;
inline constexpr std::uint32_t kScratchpadBase = 0x70000000u;
inline constexpr std::uint32_t kScratchpadSize = 16u << 10;

#if defined(__GNUC__) || defined(__clang__)
#define PS2_HIDDEN __attribute__((visibility("hidden")))
#else
#define PS2_HIDDEN
#endif
// Hidden visibility lets the compiler address these globals PC-relative
// (adrp+add) instead of loading their GOT slots on every guest memory access.
extern PS2_HIDDEN std::uint8_t g_ram[];

// Pose interpolation: object identity captured at the packet builder.
std::uint32_t object_for_addr(std::uint32_t addr);
extern bool g_obj_tag_on;
void note_object_tag_pc(std::uint32_t a);
// One-shot dump of the skinned-packet builder state (Path 1 diagnostic).
extern bool g_skin_dump_on;
void skin_dump_pc(std::uint32_t a);
// Pose map: observe the skinning loop and record (dest, source, count, matrix)
// per chunk, for the interpolated extra frame.
extern bool g_pose_map_on;
void pose_map_hit(std::uint32_t a);
struct PoseChunkView { std::uint32_t dest, src, count, mat, m[16], data[96]; };
const void *pose_chunks_raw();
std::size_t pose_chunks_size();
void pose_map_clear();
extern PS2_HIDDEN std::uint8_t g_spr[];

// One-shot bitmask for the debug paths below. The guest memory accessors are
// the hottest helpers in the recompiled code; testing a single word keeps the
// default (no debug hooks) path to one load and one predictable branch.
enum MemDebugFlag : std::uint32_t {
    kMemWatch = 1u << 0,
    kMemStoreLog = 1u << 1,
    kMemReadWatch = 1u << 2,
    kMemObjTag = 1u << 3,
    kMemSkinDump = 1u << 4,
    kMemPoseMap = 1u << 5,
    kMemHold = 1u << 6,
};
extern std::uint32_t g_mem_flags;
// Fast one-byte mirrors of the diagnostic-hook groups in g_mem_flags. The
// memory accessors test these so the common (no hooks) path is a byte load +
// conditional branch; update_mem_hooks() must be called after changing flags.
extern PS2_HIDDEN std::uint8_t g_read_hooks, g_watch_hooks, g_store_hooks;
void update_mem_hooks();

extern bool g_watch_on;
extern bool g_store_log;
extern bool g_read_watch_on;
extern std::uint32_t g_read_watch_base, g_read_watch_end;
void read_watch_hit(std::uint32_t a);
void log_store32(std::uint32_t a, std::uint32_t v);
void log_store128(std::uint32_t a, const Reg128 &v);
extern std::uint32_t g_watch_base, g_watch_end;
// Experimental retime aid: drop writes in [g_hold_lo, g_hold_hi) while the
// second (non-content) logic tick runs. Used to locate tick-driven counters
// (face/lip-sync clocks) by range, then replace the range with a targeted gate.
extern bool g_hold_writes;
extern std::uint32_t g_hold_lo, g_hold_hi;
// Multiple hold ranges (PS2_HOLD_RANGE=lo,hi;lo,hi;...), for freezing several
// tick-driven counters at once on the non-content ticks.
inline constexpr int kHoldRanges = 16;
extern int g_hold_n;
extern std::uint32_t g_hold_ranges[kHoldRanges][2];
void watch_hit(std::uint32_t a, std::uint32_t v, const char *via);
void watch_span(std::uint32_t a, std::uint32_t n, const char *via);
void init_watch();

// Guest virtual addresses may be uncached aliases (0x2/0x3/0x8-0xB...). The
// watch/hold ranges are configured in physical RAM, so normalise before
// comparing; otherwise stores through an alias silently bypass the hold.
inline std::uint32_t normalize_addr(std::uint32_t a) {
    if (a >= 0x80000000u && a < 0xC0000000u) return a & 0x1FFFFFFFu;
    const std::uint32_t top = a >> 28;
    if (top == 2u || top == 3u) return a & 0x0FFFFFFFu;
    return a;
}

bool watched_slow(std::uint32_t a, std::uint32_t v);
bool st32_slow(std::uint32_t a, std::uint32_t v);
bool st128_slow(std::uint32_t a, const Reg128 &v);

template <typename T>
PS2_MEM_INLINE bool watched(std::uint32_t a, std::uint32_t v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_watch_hooks) [[unlikely]]
        return watched_slow(a, v);
#else
    (void)a; (void)v;
#endif
    return false;
}

std::uint8_t slow_ld8(std::uint32_t a);
std::uint16_t slow_ld16(std::uint32_t a);
std::uint32_t slow_ld32(std::uint32_t a);
std::uint64_t slow_ld64(std::uint32_t a);
void slow_ld128(std::uint32_t a, Reg128 &out);
void slow_st8(std::uint32_t a, std::uint8_t v);
void slow_st16(std::uint32_t a, std::uint16_t v);
void slow_st32(std::uint32_t a, std::uint32_t v);
void slow_st64(std::uint32_t a, std::uint64_t v);
void slow_st128(std::uint32_t a, const Reg128 &v);

void read_watched_slow(std::uint32_t a);

template <typename T>
PS2_MEM_INLINE T *fast(std::uint32_t a) {
    if (a < kRamSize) [[likely]] return reinterpret_cast<T *>(g_ram + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return reinterpret_cast<T *>(g_spr + (a & (kScratchpadSize - 1)));
    return nullptr;
}

template <typename T>
PS2_MEM_INLINE T load(const void *p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
PS2_MEM_INLINE void store(void *p, T v) { std::memcpy(p, &v, sizeof v); }

PS2_MEM_INLINE void read_watched(std::uint32_t a) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_read_hooks) [[unlikely]] read_watched_slow(a);
#else
    (void)a;
#endif
}

PS2_MEM_INLINE std::uint8_t ld8(std::uint32_t a) {
    read_watched(a);
    if (a < kRamSize) [[likely]] return g_ram[a];
    if ((a >> 14) == (kScratchpadBase >> 14)) return g_spr[a & (kScratchpadSize - 1)];
    return slow_ld8(a);
}

PS2_MEM_INLINE std::uint16_t ld16(std::uint32_t a) {
    read_watched(a);
    if (a < kRamSize) [[likely]] return load<std::uint16_t>(g_ram + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return load<std::uint16_t>(g_spr + (a & (kScratchpadSize - 1)));
    return slow_ld16(a);
}

PS2_MEM_INLINE std::uint32_t ld32(std::uint32_t a) {
    read_watched(a);
    if (a < kRamSize) [[likely]] return load<std::uint32_t>(g_ram + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return load<std::uint32_t>(g_spr + (a & (kScratchpadSize - 1)));
    return slow_ld32(a);
}

PS2_MEM_INLINE std::uint64_t ld64(std::uint32_t a) {
    read_watched(a);
    if (a < kRamSize) [[likely]] return load<std::uint64_t>(g_ram + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return load<std::uint64_t>(g_spr + (a & (kScratchpadSize - 1)));
    return slow_ld64(a);
}

PS2_MEM_INLINE void ld128(std::uint32_t a, Reg128 &out) {
    read_watched(a);
    if (a < kRamSize) [[likely]] { std::memcpy(&out, g_ram + a, 16); return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { std::memcpy(&out, g_spr + (a & (kScratchpadSize - 1)), 16); return; }
    slow_ld128(a, out);
}

PS2_MEM_INLINE void st8(std::uint32_t a, std::uint8_t v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_watch_hooks) [[unlikely]] {
        if (watched_slow(a, v)) return;
    }
#endif
    if (a < kRamSize) [[likely]] { g_ram[a] = v; return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { g_spr[a & (kScratchpadSize - 1)] = v; return; }
    slow_st8(a, v);
}

PS2_MEM_INLINE void st16(std::uint32_t a, std::uint16_t v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_watch_hooks) [[unlikely]] {
        if (watched_slow(a, v)) return;
    }
#endif
    if (a < kRamSize) [[likely]] { store(g_ram + a, v); return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { store(g_spr + (a & (kScratchpadSize - 1)), v); return; }
    slow_st16(a, v);
}

PS2_MEM_INLINE void st32(std::uint32_t a, std::uint32_t v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_store_hooks) [[unlikely]] {
        if (st32_slow(a, v)) return;
    }
#endif
    if (a < kRamSize) [[likely]] { store(g_ram + a, v); return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { store(g_spr + (a & (kScratchpadSize - 1)), v); return; }
    slow_st32(a, v);
}

PS2_MEM_INLINE void st64(std::uint32_t a, std::uint64_t v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_watch_hooks) [[unlikely]] {
        if (watched_slow(a, static_cast<std::uint32_t>(v))) return;
    }
#endif
    if (a < kRamSize) [[likely]] { store(g_ram + a, v); return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { store(g_spr + (a & (kScratchpadSize - 1)), v); return; }
    slow_st64(a, v);
}

PS2_MEM_INLINE void st128(std::uint32_t a, const Reg128 &v) {
#if !defined(PS2_NO_MEM_HOOKS)
    if (g_store_hooks) [[unlikely]] {
        if (st128_slow(a, v)) return;
    }
#endif
    if (a < kRamSize) [[likely]] { std::memcpy(g_ram + a, &v, 16); return; }
    if ((a >> 14) == (kScratchpadBase >> 14)) { std::memcpy(g_spr + (a & (kScratchpadSize - 1)), &v, 16); return; }
    slow_st128(a, v);
}

inline std::uint64_t mask_below(std::uint32_t bits) { return bits >= 64 ? ~0ull : (1ull << bits) - 1; }

inline void lwl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem << shift) | (rt.w[0] & static_cast<std::uint32_t>(mask_below(shift)));
    rt.sd[0] = static_cast<std::int32_t>(v);
}

inline void lwr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem >> shift) | (rt.w[0] & ~static_cast<std::uint32_t>(mask_below(32 - shift)));
    if (shift == 0) rt.sd[0] = static_cast<std::int32_t>(v);
    else rt.w[0] = v;
}

inline void ldl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem << shift) | (rt.d[0] & mask_below(shift));
}

inline void ldr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem >> shift) | (rt.d[0] & ~mask_below(64 - shift));
}

inline void swl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] >> shift) | (mem & ~static_cast<std::uint32_t>(mask_below(32 - shift))));
}

inline void swr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] << shift) | (mem & static_cast<std::uint32_t>(mask_below(shift))));
}

inline void sdl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] >> shift) | (mem & ~mask_below(64 - shift)));
}

inline void sdr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] << shift) | (mem & mask_below(shift)));
}

}
