#include "hw.hpp"
#include "vu_arena.hpp"
#include "debug_path.hpp"
#include "vu_micro.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
#include <execinfo.h>
#endif
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <set>
#include <utility>

namespace ps2 {

alignas(64) std::uint8_t g_ram[kRamSize + 64];
alignas(64) std::uint8_t g_spr[kScratchpadSize];
alignas(64) std::uint8_t g_vu0_code[4096];
alignas(64) std::uint8_t g_vu0_mem[4096];
alignas(64) std::uint8_t g_vu1_code[16384];
std::uint8_t *g_vu1_mem = vu_arena_mem();

namespace {

enum class Region { Ram, Scratchpad, Io, Vu, Rom, None };

}

// A watchpoint for porting work: PS2_WATCH=base,len makes every write into
// that range of main memory print itself, guest store or bulk copy, with the
// cpu state at the time.
bool g_watch_on = false;
bool g_store_log = std::getenv("PS2_STORE_LOG") != nullptr;
std::uint32_t g_mem_flags = g_store_log ? kMemStoreLog : 0;
std::uint8_t g_read_hooks = 0, g_watch_hooks = 0, g_store_hooks = g_store_log ? 1 : 0;
void update_mem_hooks() {
    g_read_hooks = (g_mem_flags & (kMemReadWatch | kMemPoseMap)) != 0;
    g_watch_hooks = (g_mem_flags & (kMemWatch | kMemObjTag | kMemSkinDump | kMemHold)) != 0;
    g_store_hooks = (g_mem_flags & (kMemStoreLog | kMemWatch | kMemObjTag | kMemSkinDump | kMemHold)) != 0;
}
static std::FILE *g_store_file = nullptr;
static std::uint64_t g_log_from = 0, g_log_to = ~0ull;
static bool g_log_init = false;
static bool log_frame_ok() {
    if (!g_log_init) {
        g_log_init = true;
        if (const char *s = std::getenv("PS2_STORE_LOG")) std::sscanf(s, "%llu,%llu", (unsigned long long *)&g_log_from, (unsigned long long *)&g_log_to);
    }
    return frame_count() >= g_log_from && frame_count() <= g_log_to;
}
static void store_file_open() {
    if (!g_store_file) g_store_file = std::fopen("/tmp/stores.txt", "w");
}
void log_store32(std::uint32_t a, std::uint32_t v) {
    if (a < 0x400000u || a >= 0x2000000u || !log_frame_ok()) return;
    std::uint32_t old;
    std::memcpy(&old, g_ram + a, 4);
    if (old == v) return;
    store_file_open();
    if (g_store_file) std::fprintf(g_store_file, "%llu %08X %08X %08X %08X\n",
                                   static_cast<unsigned long long>(frame_count()), g_cpu.pc, a, old, v);
}
void log_store128(std::uint32_t a, const Reg128 &v) {
    if (a < 0x400000u || a >= 0x2000000u || !log_frame_ok()) return;
    std::uint32_t old[4];
    std::memcpy(old, g_ram + a, 16);
    if (old[0] == v.w[0] && old[1] == v.w[1] && old[2] == v.w[2] && old[3] == v.w[3]) return;
    store_file_open();
    if (!g_store_file) return;
    for (int i = 0; i < 4; ++i)
        std::fprintf(g_store_file, "%llu %08X %08X %08X %08X\n",
                     static_cast<unsigned long long>(frame_count()), g_cpu.pc, a + i * 4, old[i], v.w[i]);
}
std::uint32_t g_watch_base = 0, g_watch_end = 0;
bool g_host_read_suppress = false;
bool g_read_watch_on = false;
std::uint32_t g_read_watch_base = 0, g_read_watch_end = 0;

void read_watched_slow(std::uint32_t a) {
    if (g_host_read_suppress) return;
    if ((g_mem_flags & kMemReadWatch) && a >= g_read_watch_base && a < g_read_watch_end) [[unlikely]] read_watch_hit(a);
    if ((g_mem_flags & kMemPoseMap) && a >= 0x00C20800u && a < 0x00C26000u) [[unlikely]] pose_map_hit(a);
}

bool watched_slow(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t na = normalize_addr(a);
    if ((g_mem_flags & kMemWatch) && na >= g_watch_base && na < g_watch_end) [[unlikely]] watch_hit(na, v, "store");
    if ((g_mem_flags & kMemObjTag) && na >= 0x00900000u && na < 0x00A00000u) [[unlikely]] note_object_tag_pc(na);
    if ((g_mem_flags & kMemSkinDump)) [[unlikely]] skin_dump_pc(na);
    if ((g_mem_flags & kMemHold) && g_hold_n) [[unlikely]] {
        for (int i = 0; i < g_hold_n; ++i)
            if (na >= g_hold_ranges[i][0] && na < g_hold_ranges[i][1]) return true;
    }
    return false;
}

bool st32_slow(std::uint32_t a, std::uint32_t v) {
    if (g_mem_flags & kMemStoreLog) log_store32(a, v);
    if (g_mem_flags & (kMemWatch | kMemObjTag | kMemSkinDump | kMemHold)) return watched_slow(a, v);
    return false;
}

bool st128_slow(std::uint32_t a, const Reg128 &v) {
    if (g_mem_flags & kMemStoreLog) log_store128(a, v);
    if (g_mem_flags & (kMemWatch | kMemObjTag | kMemSkinDump | kMemHold)) return watched_slow(a, v.w[0]);
    return false;
}

void read_watch_hit(std::uint32_t a) {
    {
        // PS2_MAT_DUMP=1: one matrix dump per frame at the skinning loop's
        // matrix reads, to identify the per-vertex bone matrix.
        static const char *const mdenv = std::getenv("PS2_MAT_DUMP");
        static const bool md = mdenv != nullptr;
        static const std::uint32_t mpctarget = mdenv ? static_cast<std::uint32_t>(std::strtoul(mdenv, nullptr, 16)) : 0u;
        static unsigned long long last_frame = ~0ull;
        static int shown = 0;
        if (md) {
            const std::uint32_t pc = g_cpu.pc;
            const bool hit = mpctarget ? (pc == mpctarget) : (pc >= 0x00190000u && pc < 0x001A0000u);
            if (hit && (last_frame == ~0ull || last_frame == ps2::frame_count()) && shown < 400) {
                ++shown;
                last_frame = ps2::frame_count();
                const std::uint32_t m = a & ~0x3Fu;
                std::fprintf(stderr, "[matdump] f%llu pc %08X addr %08X", (unsigned long long)ps2::frame_count(), pc, a);
                for (int i = 2; i <= 25; ++i) std::fprintf(stderr, " r%d=%08X", i, g_cpu.r[i].w[0]);
                std::fprintf(stderr, " |");
                for (int i = 0; i < 16; ++i) {
                    std::uint32_t v = 0;
                    if (m + i * 4 + 4 <= kRamSize) std::memcpy(&v, g_ram + m + i * 4, 4);
                    std::fprintf(stderr, " %08X", v);
                }
                std::fputc('\n', stderr);
            }
        }
    }
    static const bool bt = std::getenv("PS2_READ_WATCH_BT") != nullptr;
    if (bt && a == g_read_watch_base) {
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
        void *frames[24];
        const int n = backtrace(frames, 24);
        backtrace_symbols_fd(frames, n, 2);
#endif
    }
    static const bool regs = std::getenv("PS2_READ_WATCH_REGS") != nullptr;
    static const bool withval = std::getenv("PS2_READ_WATCH_VAL") != nullptr;
    std::uint32_t val = 0;
    if (withval) {
        if ((a >> 14) == (kScratchpadBase >> 14)) std::memcpy(&val, g_spr + (a & (kScratchpadSize - 1)), 4);
        else std::memcpy(&val, g_ram + (a & (kRamSize - 1)), 4);
    }
    if (regs)
        std::fprintf(stderr, "[readwatch] f%llu read %08X v=%08X pc 0x%08X ra 0x%08X r2=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r16=%08X r17=%08X\n",
                     static_cast<unsigned long long>(frame_count()), a, val, g_cpu.pc, g_cpu.r[31].w[0],
                     g_cpu.r[2].w[0], g_cpu.r[3].w[0], g_cpu.r[4].w[0], g_cpu.r[5].w[0], g_cpu.r[6].w[0],
                     g_cpu.r[7].w[0], g_cpu.r[8].w[0], g_cpu.r[9].w[0],
                     g_cpu.r[16].w[0], g_cpu.r[17].w[0]);
    else
        std::fprintf(stderr, "[readwatch] f%llu read %08X pc 0x%08X ra 0x%08X\n",
                     static_cast<unsigned long long>(frame_count()), a, g_cpu.pc, g_cpu.r[31].w[0]);
}

static std::uint32_t watch_addr(std::uint32_t a) {
    // Scratchpad addresses are not in main RAM; keep them raw so the watch can
    // target them (the CPU pose snapshot lives at 0x70000000).
    if ((a >> 14) == (kScratchpadBase >> 14)) return a;
    if (a >= 0x10000000u && a < 0x20000000u) return a;   // IO / timers / ROM
    return a & (kRamSize - 1);
}

void init_watch() {
    if (const char *spec = std::getenv("PS2_HOLD_RANGE")) {
        const char *p = spec;
        while (*p && g_hold_n < kHoldRanges) {
            unsigned a = 0, b = 0; int used = 0;
            if (std::sscanf(p, "%x,%x%n", &a, &b, &used) == 2 && b > a) {
                g_hold_ranges[g_hold_n][0] = a;
                g_hold_ranges[g_hold_n][1] = b;
                ++g_hold_n;
                std::fprintf(stderr, "[hold] dropping writes to 0x%08X..0x%08X on non-content ticks\n", a, b);
            }
            p += used;
            while (*p == ';' || *p == ',') ++p;
            if (!used) break;
        }
        if (g_hold_n) { g_hold_lo = g_hold_ranges[0][0]; g_hold_hi = g_hold_ranges[0][1]; }
    }
    g_obj_tag_on = std::getenv("PS2_OBJ_TAG") != nullptr;
    g_skin_dump_on = std::getenv("PS2_SKIN_DUMP") != nullptr;
    g_pose_map_on = std::getenv("PS2_POSE_MAP") != nullptr;
    if (g_obj_tag_on) g_mem_flags |= kMemObjTag;
    if (g_skin_dump_on) g_mem_flags |= kMemSkinDump;
    if (g_pose_map_on) g_mem_flags |= kMemPoseMap;
    if (const char *spec = std::getenv("PS2_READ_WATCH")) {
        std::uint32_t base = 0, len = 0;
        if (std::sscanf(spec, "%x,%x", &base, &len) == 2 && len) {
            g_read_watch_base = watch_addr(base);
            g_read_watch_end = g_read_watch_base + len;
            g_read_watch_on = true;
            g_mem_flags |= kMemReadWatch;
            std::fprintf(stderr, "[readwatch] reads of 0x%08X..0x%08X will print\n", g_read_watch_base, g_read_watch_end);
        }
    }
    if (const char *spec = std::getenv("PS2_WATCH")) {
        std::uint32_t base = 0, len = 0;
        if (std::sscanf(spec, "%x,%x", &base, &len) == 2 && len) {
            g_watch_base = watch_addr(base);
            g_watch_end = g_watch_base + len;
            g_watch_on = true;
            g_mem_flags |= kMemWatch;
            std::fprintf(stderr, "[watch] writes to 0x%08X..0x%08X will print\n", g_watch_base, g_watch_end);
        }
    }
    update_mem_hooks();
}

// Object tagging for pose interpolation: the packet builder (unit_0025 and its
// callees) writes the skinned vertices into a scratch ring; remember which
// object (r19) produced each address so the upload can be matched by identity
// instead of by VU1 destination.
namespace {
constexpr std::uint32_t kObjTagBase = 0x00900000u, kObjTagLen = 0x00100000u;
std::uint32_t *g_obj_tag = nullptr;

}
std::uint32_t object_for_addr(std::uint32_t a) {
    if (!g_obj_tag || a < kObjTagBase || a >= kObjTagBase + kObjTagLen) return 0;
    return g_obj_tag[(a - kObjTagBase) >> 4];
}
void note_object_tag(std::uint32_t a, std::uint32_t obj) {
    if (!g_obj_tag || a < kObjTagBase || a >= kObjTagBase + kObjTagLen) return;
    g_obj_tag[(a - kObjTagBase) >> 4] = obj;
}

bool g_obj_tag_on = false;
bool g_skin_dump_on = false;
bool g_pose_map_on = false;

namespace {
struct PoseChunk {
    std::uint32_t dest, src, count, mat;
    std::uint32_t m[16];
    std::uint32_t data[96];
};
std::vector<PoseChunk> g_pose_chunks;
}
const void *pose_chunks_raw() { return g_pose_chunks.data(); }
std::size_t pose_chunks_size() { return g_pose_chunks.size(); }
void pose_map_clear() { g_pose_chunks.clear(); }

void pose_map_hit(std::uint32_t a) {
    static const std::vector<std::uint32_t> targets = [] {
        std::vector<std::uint32_t> v;
        const char *e = std::getenv("PS2_POSE_MAP_PC");
        if (!e) { v.push_back(0x00193AD0u); return v; }
        const std::string s(e);
        std::size_t at = 0;
        while (at <= s.size()) {
            const std::size_t c = s.find(',', at);
            const std::string item = s.substr(at, c == std::string::npos ? std::string::npos : c - at);
            if (!item.empty()) v.push_back(static_cast<std::uint32_t>(std::strtoul(item.c_str(), nullptr, 16)));
            if (c == std::string::npos) break;
            at = c + 1;
        }
        return v;
    }();
    bool hit = false;
    for (std::uint32_t t : targets) if (g_cpu.pc == t) { hit = true; break; }
    if (!hit) return;
    const std::uint32_t mat = a & ~0x3Fu;
    for (const auto &c : g_pose_chunks)
        if (c.dest == g_cpu.r[4].w[0] && c.src == g_cpu.r[22].w[0]) return;
    if (g_pose_chunks.size() >= 512) return;
    PoseChunk c{};
    c.dest = g_cpu.r[4].w[0];
    c.src = g_cpu.r[22].w[0];
    c.count = g_cpu.r[23].w[0];
    c.mat = g_cpu.r[6].w[0];                  // bone record (stride 0x190)
    if (c.mat + 64 <= kRamSize)
        for (int i = 0; i < 16; ++i) std::memcpy(&c.m[i], g_ram + c.mat + i * 4, 4);
    if (c.dest + 96 * 4 <= kRamSize)
        for (int i = 0; i < 96; ++i) std::memcpy(&c.data[i], g_ram + c.dest + i * 4, 4);
    g_pose_chunks.push_back(c);
}
void skin_dump_pc(std::uint32_t a) {
    static const unsigned long long want = [] {
        const char *e = std::getenv("PS2_SKIN_DUMP");
        return e ? std::strtoull(e, nullptr, 0) : ~0ull;
    }();
    static bool done = false;
    if (done || ps2::frame_count() != want) return;
    const std::uint32_t pc = g_cpu.pc;
    if (pc < 0x00194F00u || pc >= 0x00195020u) return;
    done = true;
    const std::string path = ps2::debug::pathf("skin_%llu.bin", (unsigned long long)ps2::frame_count());
    if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "pc %08X a %08X\n", pc, a);
        for (int i = 0; i < 32; ++i) std::fprintf(f, "r%d %08X\n", i, g_cpu.r[i].w[0]);
        for (int i = 0; i < 32; ++i) std::fprintf(f, "f%d %08X\n", i, g_cpu.f[i]);
        const std::uint32_t r19 = g_cpu.r[19].w[0], r16 = g_cpu.r[16].w[0], r21 = g_cpu.r[21].w[0];
        auto rd = [](std::uint32_t a) -> std::uint32_t {
            std::uint32_t v = 0;
            if (a < kRamSize) std::memcpy(&v, g_ram + a, 4);
            else if ((a >> 14) == (kScratchpadBase >> 14))
                std::memcpy(&v, g_spr + (a & (kScratchpadSize - 1)), 4);
            return v;
        };
        auto dump = [&](const char *name, std::uint32_t base, std::uint32_t len) {
            std::fprintf(f, "-- %s %08X len %X\n", name, base, len);
            for (std::uint32_t k = 0; k < len; k += 16) {
                std::fprintf(f, "%08X:", base + k);
                for (std::uint32_t j = 0; j < 16 && k + j < len; j += 4)
                    std::fprintf(f, " %08X", rd(base + k + j));
                std::fputc('\n', f);
            }
        };
        dump("r19", r19, 0x400);
        dump("r16", r16, 0x100);
        dump("r21", r21, 0x100);
        const std::uint32_t vlist = rd(r16 + 12);
        std::fprintf(f, "-- vlist *(r16+12) = %08X\n", vlist);
        if (vlist) dump("vlist", vlist, 0x200);
        dump("spr", 0x70000000u, 0x800);
        std::fclose(f);
        std::fprintf(stderr, "[skindump] frame %llu pc %08X -> %s\n", (unsigned long long)ps2::frame_count(), pc, path.c_str());
    }
}
void note_object_tag_pc(std::uint32_t a) {
    const std::uint32_t pc = g_cpu.pc;
    if (pc < 0x00190000u || pc >= 0x001A0000u) return;
    if (!g_obj_tag) g_obj_tag = new std::uint32_t[kObjTagLen >> 4]();
    note_object_tag(a, g_cpu.r[19].w[0]);
}

void watch_hit(std::uint32_t a, std::uint32_t v, const char *via) {
    static const bool bt = std::getenv("PS2_WATCH_BT") != nullptr;
    if (bt) {
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
        void *frames[20];
        const int n = backtrace(frames, 20);
        backtrace_symbols_fd(frames, n, 2);
#endif
    }
    if (std::getenv("PS2_WATCH_ALL")) {
        std::fprintf(stderr, "[watchall] a=%08X", a);
        for (int i = 0; i < 32; ++i) std::fprintf(stderr, " r%d=%08X", i, g_cpu.r[i].w[0]);
        std::fprintf(stderr, "\n");
    }
    if (std::getenv("PS2_WATCH_REGS"))
        std::fprintf(stderr, "[watchregs] a=%08X r2=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r16=%08X r17=%08X r18=%08X r19=%08X r20=%08X\n",
                     a, g_cpu.r[2].w[0], g_cpu.r[3].w[0], g_cpu.r[4].w[0], g_cpu.r[5].w[0], g_cpu.r[6].w[0],
                     g_cpu.r[7].w[0], g_cpu.r[16].w[0], g_cpu.r[17].w[0], g_cpu.r[18].w[0], g_cpu.r[19].w[0], g_cpu.r[20].w[0]);
    const std::uint8_t *at = (a < kRamSize) ? g_ram + a : ((a >> 14) == (kScratchpadBase >> 14) ? g_spr + (a & (kScratchpadSize - 1)) : nullptr);
    std::uint32_t was = 0;
    if (at) std::memcpy(&was, at, 4);
    std::fprintf(stderr, "[watch] write %08X = %08X (was %08X) via %s, pc 0x%08X ra 0x%08X\n", a, v, was, via, g_cpu.pc, g_cpu.r[31].w[0]);
}

void watch_span(std::uint32_t a, std::uint32_t n, const char *via) {
    if (!g_watch_on) return;
    const std::uint32_t s = a & (kRamSize - 1), e = s + n;
    if (e <= g_watch_base || s >= g_watch_end) return;
    for (std::uint32_t k = s & ~3u; k < e; k += 4) {
        if (k < g_watch_base || k + 4 > g_watch_end) continue;
        std::uint32_t v;
        std::memcpy(&v, g_ram + k, 4);
        std::fprintf(stderr, "[watch] span from %08X: word %08X = %08X via %s, pc 0x%08X\n", a, k, v, via, g_cpu.pc);
    }
}

namespace {

struct Target {
    Region region;
    std::uint8_t *host;
    std::uint32_t address;
};

std::uint8_t *vu_memory(std::uint32_t p) {
    switch ((p >> 12) & 0xFu) {
    case 0x0: return g_vu0_code + (p & 0xFFFu);
    case 0x4: return g_vu0_mem + (p & 0xFFFu);
    case 0x8: case 0x9: case 0xA: case 0xB: return g_vu1_code + (p & 0x3FFFu);
    case 0xC: case 0xD: case 0xE: case 0xF: return g_vu1_mem + (p & 0x3FFFu);
    default: return nullptr;
    }
}

Target resolve(std::uint32_t a) {
    if ((a >> 14) == (kScratchpadBase >> 14)) return {Region::Scratchpad, g_spr + (a & (kScratchpadSize - 1)), a};
    const std::uint32_t p = physical(a);
    if (p < 0x10000000u) return {Region::Ram, g_ram + (p & (kRamSize - 1)), p};
    if (p >= 0x11000000u && p < 0x11010000u) {
        if (std::uint8_t *host = vu_memory(p)) return {Region::Vu, host, p};
    }
    if (p >= 0x10000000u && p < 0x13000000u) return {Region::Io, nullptr, p};
    if (p >= 0x1FC00000u && p < 0x20000000u) return {Region::Rom, nullptr, p};
    return {Region::None, nullptr, p};
}

void unmapped(const char *what, std::uint32_t a) {
    // Full context: the frame, the return address and the registers that the
    // guest usually uses for addressing, so a bad pointer can be traced back.
    static int n = 0;
    if (++n > 40) return;
    std::fprintf(stderr,
                 "[mem] f%llu %s at unmapped %08X pc %08X ra %08X r2 %08X r3 %08X r4 %08X r5 %08X "
                 "r6 %08X r7 %08X r16 %08X r17 %08X r18 %08X r19 %08X r20 %08X\n",
                 static_cast<unsigned long long>(frame_count()), what, a, g_cpu.pc, g_cpu.r[31].w[0],
                 g_cpu.r[2].w[0], g_cpu.r[3].w[0], g_cpu.r[4].w[0], g_cpu.r[5].w[0], g_cpu.r[6].w[0],
                 g_cpu.r[7].w[0], g_cpu.r[16].w[0], g_cpu.r[17].w[0], g_cpu.r[18].w[0],
                 g_cpu.r[19].w[0], g_cpu.r[20].w[0]);
}

template <typename T>
T read_slow(std::uint32_t a) {
    const Target t = resolve(a);
    if (t.host) {
        T v;
        std::memcpy(&v, t.host, sizeof v);
        return v;
    }
    if (t.region == Region::Io) {
        if constexpr (sizeof(T) == 8) return hw::read64(t.address);
        else {
            const std::uint32_t word = hw::read32(t.address & ~3u);
            return static_cast<T>(word >> ((t.address & 3u) * 8u));
        }
    }
    if (t.region != Region::Rom) unmapped("read", a);
    return 0;
}

template <typename T>
void write_slow(std::uint32_t a, T v) {
    const Target t = resolve(a);
    if (t.host) {
        if (g_watch_on && t.region == Region::Ram) {
            const std::uint32_t base = t.address & (kRamSize - 1);
            if (base >= g_watch_base && base < g_watch_end) watch_hit(base, static_cast<std::uint32_t>(v), "store-slow");
        }
        std::memcpy(t.host, &v, sizeof v);
        if (t.region == Region::Vu && (t.address & 0x4000u) == 0) vu::code_changed((t.address >> 15) & 1u);
        return;
    }
    if (t.region == Region::Io) {
        if constexpr (sizeof(T) == 8) hw::write64(t.address, v);
        else hw::write32(t.address, static_cast<std::uint32_t>(v));
        return;
    }
    unmapped("write", a);
}

}

std::uint32_t physical(std::uint32_t a) {
    if (a >= 0x80000000u && a < 0xC0000000u) return a & 0x1FFFFFFFu;
    const std::uint32_t top = a >> 28;
    if (top == 2u || top == 3u) return a & 0x0FFFFFFFu;
    return a;
}

std::uint8_t slow_ld8(std::uint32_t a) { return read_slow<std::uint8_t>(a); }
std::uint16_t slow_ld16(std::uint32_t a) { return read_slow<std::uint16_t>(a); }
std::uint32_t slow_ld32(std::uint32_t a) { return read_slow<std::uint32_t>(a); }
std::uint64_t slow_ld64(std::uint32_t a) { return read_slow<std::uint64_t>(a); }

void slow_ld128(std::uint32_t a, Reg128 &out) {
    const Target t = resolve(a);
    if (t.host) std::memcpy(&out, t.host, 16);
    else if (t.region == Region::Io) hw::read128(t.address, out);
    else std::memset(&out, 0, 16);
}

void slow_st8(std::uint32_t a, std::uint8_t v) { write_slow(a, v); }
void slow_st16(std::uint32_t a, std::uint16_t v) { write_slow(a, v); }
void slow_st32(std::uint32_t a, std::uint32_t v) { write_slow(a, v); }
void slow_st64(std::uint32_t a, std::uint64_t v) { write_slow(a, v); }

void slow_st128(std::uint32_t a, const Reg128 &v) {
    const Target t = resolve(a);
    if (t.host) std::memcpy(t.host, &v, 16);
    else if (t.region == Region::Io) hw::write128(t.address, v);
    else unmapped("write128", a);
}

// Experimental retime aid (PS2_HOLD_RANGE=lo,hi): drop writes to the range on
// the second (non-content) logic tick to locate tick-driven counters.
bool g_hold_writes = false;
std::uint32_t g_hold_lo = 0, g_hold_hi = 0;
int g_hold_n = 0;
std::uint32_t g_hold_ranges[kHoldRanges][2] = {};

}
