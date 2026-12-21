#include "vu_micro.hpp"
#include "vu_arena.hpp"

#include "gs/gif.hpp"
#include "vif.hpp"
#include "gs/queue.hpp"
#include "vu_jit_web.hpp"
#include "hw.hpp"
#include "ps2/fpu.hpp"
#include "ps2/system.hpp"
#include "ps2/vu.hpp"
#include "ps2/vu_ops.hpp"

#include "ps2/state.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(PS2_A64_RECOMP) && defined(__aarch64__) && !defined(__EMSCRIPTEN__)
#define PS2_VU_NATIVE_ONLY 1
#endif

namespace ps2::vu {

Kick g_vu1_kick;

namespace {

struct Unit {
    Vu0Regs *regs;
    std::uint8_t *code;
    std::uint8_t *data;
    std::uint32_t code_mask;
    std::uint32_t data_qwords;
    std::uint32_t tpc;
    vuops::FlagPipe *pipe = nullptr;
    // What a branch reads of the integer registers: the values from before the
    // previous instruction when that one wrote them (see BranchView).
    const std::uint16_t *branch_vi = nullptr;
};

Vu0Regs &g_vu1 = *static_cast<Vu0Regs *>(vu_arena_regs());
std::uint32_t g_generation[2] = {1, 1};
std::uint32_t g_top = 0, g_itop = 0;

#ifndef PS2_VU_NATIVE_ONLY
struct QDelay {
    std::uint32_t generation = 0, value = 0;
};

QDelay g_q_delay[2][2048], g_q_kind[2][2048];

void read_q(const Unit &u, vuops::FlagPipe &pipe, Vu0Regs &r, std::uint32_t pc, std::uint32_t hi) {
    if (!pipe.q_pending || !reads_q(hi)) return;
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_kind[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n]) {
        d.generation = g_generation[n];
        d.value = q_read_kind(u.code, u.code_mask, pc);
    }
    if (d.value == kQNew) pipe.flush_q(r);
    else if (d.value == kQDynamic) pipe.sync_q(r);
}

std::uint32_t q_delay_of(const Unit &u, std::uint32_t pc, std::uint32_t latency) {
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_delay[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n]) {
        d.generation = g_generation[n];
        d.value = q_delay(u.code, u.code_mask, pc, latency);
    }
    return d.value;
}

#endif
std::uint64_t g_reported = 0;
bool g_reference_dry = false;

Unit unit_of(int n) {
    if (n == 0) return Unit{&g_cpu.vu0, g_vu0_code, g_vu0_mem, 4095u, 256u, g_cpu.vu0.tpc};
    return Unit{&g_vu1, g_vu1_code, g_vu1_mem, 16383u, 1024u, g_vu1.tpc};
}

#ifndef PS2_VU_NATIVE_ONLY
struct UpperOut {
    int target = -1;
    Reg128 value{};
    unsigned dest = 0;
    bool flags = false;
    bool has_clip = false;
    std::uint32_t clip = 0;
};

constexpr int kAcc = 32;

std::uint32_t mac_flags(const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    return mac;
}

void set_flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    const std::uint32_t mac = mac_flags(v, dest);
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

template <typename F>
UpperOut lanes(int target, unsigned dest, bool flags, F f) {
    UpperOut o;
    o.target = target;
    o.dest = dest;
    o.flags = flags;
    for (int i = 0; i < 4; ++i)
        if (dest & (8u >> i)) o.value.w[i] = f(i);
    return o;
}

UpperOut upper(Vu0Regs &r, std::uint32_t w) {
    const unsigned dest = (w >> 21) & 15u, ft = (w >> 16) & 31u, fs = (w >> 11) & 31u, fd = (w >> 6) & 31u, bc = w & 3u;
    // The three register reads used to be copies (48 bytes per upper
    // instruction). upper() never writes the register file, so references are
    // equivalent and much cheaper: VU1 calls this millions of times per frame.
    const Reg128 &s = r.vf[fs], &t = r.vf[ft], &acc = r.acc;
    const std::uint32_t b = t.w[bc];
    const unsigned funct = w & 63u;
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], b); });
        case 0x04: case 0x05: case 0x06: case 0x07: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
        case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x10: case 0x11: case 0x12: case 0x13: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], b); });
        case 0x14: case 0x15: case 0x16: case 0x17: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], b); });
        case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
        case 0x1C: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
        case 0x1D: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], r.i); });
        case 0x1E: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
        case 0x1F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], r.i); });
        case 0x20: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
        case 0x21: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x22: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
        case 0x23: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x24: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
        case 0x25: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x26: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
        case 0x27: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x28: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
        case 0x29: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2A: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
        case 0x2B: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], t.w[i]); });
        case 0x2C: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
        case 0x2D: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2E: {
            UpperOut o;
            o.target = static_cast<int>(fd);
            o.dest = 0xEu;
            o.flags = true;
            o.value.w[0] = fp::sub(acc.w[0], fp::mul(s.w[1], t.w[2]));
            o.value.w[1] = fp::sub(acc.w[1], fp::mul(s.w[2], t.w[0]));
            o.value.w[2] = fp::sub(acc.w[2], fp::mul(s.w[0], t.w[1]));
            return o;
        }
        case 0x2F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], t.w[i]); });
        default: return UpperOut{};
        }
    }
    const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], b); });
    case 0x04: case 0x05: case 0x06: case 0x07: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
    case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x10: case 0x11: case 0x12: case 0x13: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::from_fixed(s.sw[i], kFrac[index & 3u]); });
    }
    case 0x14: case 0x15: case 0x16: case 0x17: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::to_fixed(s.w[i], kFrac[index & 3u]); });
    }
    case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
    case 0x1C: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
    case 0x1D: return lanes(ft, dest, false, [&](int i) { return s.w[i] & fp::kAbs; });
    case 0x1E: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
    case 0x1F: {
        UpperOut o;
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return o;
    }
    case 0x20: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
    case 0x21: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x22: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
    case 0x23: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x24: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
    case 0x25: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x26: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
    case 0x27: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x28: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
    case 0x29: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2A: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
    case 0x2C: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
    case 0x2D: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2E: {
        UpperOut o;
        o.target = kAcc;
        o.dest = 0xEu;
        o.flags = true;
        o.value.w[0] = fp::mul(s.w[1], t.w[2]);
        o.value.w[1] = fp::mul(s.w[2], t.w[0]);
        o.value.w[2] = fp::mul(s.w[0], t.w[1]);
        return o;
    }
    default: return UpperOut{};
    }
}

enum UpperKind : std::uint8_t { kNop, kAdd, kSub, kMadd, kMsub, kMax, kMin, kMul, kAbs, kFtoi, kItof, kClip, kOpmula, kOpmsub };
enum UpperSource : std::uint8_t { kVec, kBc, kQ, kI };

struct Decoded {
    std::uint32_t lo = 0, hi = 0;
    bool valid = false;
    UpperKind kind = kNop;
    UpperSource source = kVec;
    std::uint8_t target = 0, dest = 0, fs = 0, ft = 0, bc = 0, frac = 0;
    bool flags = false;
};

Decoded g_decoded[2][2048];
bool g_flags_used[2] = {true, true};
bool g_scan[2] = {true, true};

Decoded decode_upper(std::uint32_t lo, std::uint32_t hi) {
    Decoded d;
    d.lo = lo;
    d.hi = hi;
    d.valid = true;
    d.dest = static_cast<std::uint8_t>((hi >> 21) & 15u);
    d.ft = static_cast<std::uint8_t>((hi >> 16) & 31u);
    d.fs = static_cast<std::uint8_t>((hi >> 11) & 31u);
    d.bc = static_cast<std::uint8_t>(hi & 3u);
    const std::uint8_t fd = static_cast<std::uint8_t>((hi >> 6) & 31u);
    const unsigned funct = hi & 63u;
    const auto set = [&](UpperKind k, UpperSource src, int target, bool flags) {
        d.kind = k;
        d.source = src;
        d.target = static_cast<std::uint8_t>(target);
        d.flags = flags;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(kMax, kBc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(kMin, kBc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, fd, true); break;
        case 0x1C: set(kMul, kQ, fd, true); break;
        case 0x1D: set(kMax, kI, fd, false); break;
        case 0x1E: set(kMul, kI, fd, true); break;
        case 0x1F: set(kMin, kI, fd, false); break;
        case 0x20: set(kAdd, kQ, fd, true); break;
        case 0x21: set(kMadd, kQ, fd, true); break;
        case 0x22: set(kAdd, kI, fd, true); break;
        case 0x23: set(kMadd, kI, fd, true); break;
        case 0x24: set(kSub, kQ, fd, true); break;
        case 0x25: set(kMsub, kQ, fd, true); break;
        case 0x26: set(kSub, kI, fd, true); break;
        case 0x27: set(kMsub, kI, fd, true); break;
        case 0x28: set(kAdd, kVec, fd, true); break;
        case 0x29: set(kMadd, kVec, fd, true); break;
        case 0x2A: set(kMul, kVec, fd, true); break;
        case 0x2B: set(kMax, kVec, fd, false); break;
        case 0x2C: set(kSub, kVec, fd, true); break;
        case 0x2D: set(kMsub, kVec, fd, true); break;
        case 0x2E: set(kOpmsub, kVec, fd, true); d.dest = 0xE; break;
        case 0x2F: set(kMin, kVec, fd, false); break;
        default: break;
        }
        return d;
    }
    static const std::uint8_t kFrac[4] = {0, 4, 12, 15};
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, kAcc, true); break;
    case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, kAcc, true); break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, kAcc, true); break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, kAcc, true); break;
    case 0x10: case 0x11: case 0x12: case 0x13: set(kItof, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x14: case 0x15: case 0x16: case 0x17: set(kFtoi, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, kAcc, true); break;
    case 0x1C: set(kMul, kQ, kAcc, true); break;
    case 0x1D: set(kAbs, kVec, d.ft, false); break;
    case 0x1E: set(kMul, kI, kAcc, true); break;
    case 0x1F: set(kClip, kVec, 0, false); break;
    case 0x20: set(kAdd, kQ, kAcc, true); break;
    case 0x21: set(kMadd, kQ, kAcc, true); break;
    case 0x22: set(kAdd, kI, kAcc, true); break;
    case 0x23: set(kMadd, kI, kAcc, true); break;
    case 0x24: set(kSub, kQ, kAcc, true); break;
    case 0x25: set(kMsub, kQ, kAcc, true); break;
    case 0x26: set(kSub, kI, kAcc, true); break;
    case 0x27: set(kMsub, kI, kAcc, true); break;
    case 0x28: set(kAdd, kVec, kAcc, true); break;
    case 0x29: set(kMadd, kVec, kAcc, true); break;
    case 0x2A: set(kMul, kVec, kAcc, true); break;
    case 0x2C: set(kSub, kVec, kAcc, true); break;
    case 0x2D: set(kMsub, kVec, kAcc, true); break;
    case 0x2E: set(kOpmula, kVec, kAcc, true); d.dest = 0xE; break;
    default: break;
    }
    return d;
}

float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

float norm(float f) { return fin(fout(f)); }

void fast_upper(Vu0Regs &r, const Decoded &d, UpperOut &o) {
    o.target = -1;
    o.has_clip = false;
    if (d.kind == kNop) return;
    const Reg128 &s = r.vf[d.fs], &t = r.vf[d.ft];
    if (d.kind == kClip) {
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return;
    }
    o.target = d.target;
    o.dest = d.dest;
    o.flags = d.flags;
    switch (d.kind) {
    case kAbs:
        for (int i = 0; i < 4; ++i) o.value.w[i] = s.w[i] & fp::kAbs;
        return;
    case kFtoi:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::to_fixed(s.w[i], d.frac);
        return;
    case kItof:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::from_fixed(s.sw[i], d.frac);
        return;
    case kOpmula:
        o.value.w[0] = fout(norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    case kOpmsub:
        o.value.w[0] = fout(fin(r.acc.w[0]) - norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(fin(r.acc.w[1]) - norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(fin(r.acc.w[2]) - norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    default: break;
    }
    std::uint32_t b[4];
    switch (d.source) {
    case kVec: for (int i = 0; i < 4; ++i) b[i] = t.w[i]; break;
    case kBc: for (int i = 0; i < 4; ++i) b[i] = t.w[d.bc]; break;
    case kQ: for (int i = 0; i < 4; ++i) b[i] = r.q; break;
    case kI: for (int i = 0; i < 4; ++i) b[i] = r.i; break;
    }
    switch (d.kind) {
    case kAdd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) + fin(b[i])); break;
    case kSub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) - fin(b[i])); break;
    case kMul: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) * fin(b[i])); break;
    case kMadd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) + norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMsub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) - norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMax: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::max(s.w[i], b[i]); break;
    case kMin: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::min(s.w[i], b[i]); break;
    default: break;
    }
}

void scan_flags(int unit, const std::uint8_t *code, std::uint32_t size) {
    bool used = false;
    for (std::uint32_t pc = 0; pc < size && !used; pc += 8) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (hi & 0x80000000u) continue;
        switch (lo >> 25) {
        case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: used = true; break;
        default: break;
        }
    }
    g_flags_used[unit] = used;
    g_scan[unit] = false;
}

void commit(Vu0Regs &r, const UpperOut &o) {
    if (o.target < 0) return;
    if (o.target > 0) {
        Reg128 &dst = o.target == kAcc ? r.acc : r.vf[o.target];
        for (int i = 0; i < 4; ++i)
            if (o.dest & (8u >> i)) dst.w[i] = o.value.w[i];
    }
    if (o.flags) set_flags(r, o.value, o.dest);
}

#endif
std::uint8_t *qword(Unit &u, std::uint32_t index) {
    return u.data + (index & (u.data_qwords - 1)) * 16;
}

void store_vi(Vu0Regs &r, unsigned index, std::uint32_t value) {
    if (index) r.vi[index] = static_cast<std::uint16_t>(value);
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

float u2f(std::uint32_t v) {
    if (!(v & 0x7F800000u)) v &= 0x80000000u;
    if ((v & 0x7F800000u) == 0x7F800000u) v = (v & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

// PS2_VU_BATCH_LOG=<frame>: per VU1 entry, how many vertex words the VIF1
// uploaded before it and how many XYZ vertices the XGKICK packets carried
// (plus how many were marked ADC=1). Input > output means the VU did not store
// a vertex; output == input means the hole is after the VU.
std::uint64_t g_vif_pending_words = 0;
std::uint32_t g_last_kick = 0;
std::uint64_t g_last_kick_key = 0;
std::uint32_t g_last_kick_entry = 0;
std::map<std::uint32_t, std::vector<std::uint8_t>> g_pending_w, g_batch_w;
struct VUBatch {
    bool active = false;
    std::uint32_t entry = 0;
    std::uint64_t frame = 0;
    std::uint64_t in_words = 0, out_xyz = 0, out_adc = 0, kicks = 0;
};
VUBatch g_batch;

void flush_batch() {
    if (!g_batch.active) return;
    static const char *const env = std::getenv("PS2_VU_BATCH_LOG");
    if (env) {
        static const std::uint64_t at = [] {
            const char *e = std::getenv("PS2_VU_BATCH_LOG");
            return e ? std::strtoull(e, nullptr, 0) : ~0ull;
        }();
        static std::uint64_t shown = 0;
        if ((at == ~0ull || g_batch.frame == at) && shown < 200 && (g_batch.in_words || g_batch.out_xyz)) {
            ++shown;
            std::fprintf(stderr, "[vubatch] f%llu entry %04X in_words %llu out_xyz %llu (adc %llu) kicks %llu\n",
                         static_cast<unsigned long long>(g_batch.frame), g_batch.entry,
                         static_cast<unsigned long long>(g_batch.in_words),
                         static_cast<unsigned long long>(g_batch.out_xyz),
                         static_cast<unsigned long long>(g_batch.out_adc),
                         static_cast<unsigned long long>(g_batch.kicks));
        }
    }
    g_batch = VUBatch{};
}

// PS2_KICK_W is the only consumer of the per-vertex word list; collecting it
// unconditionally cost a heap allocation plus a push_back per vertex on every
// kick (thousands of them per frame).
const bool g_kick_wanted = std::getenv("PS2_KICK_W") != nullptr;
std::vector<unsigned> g_kick_w_words;

// Send the part of a live XGKICK packet that PATH1 has reached up to `limit`
// qwords from its start. Tags are parsed as the read position advances, and
// bytes are handed to GIF only once read: VU1 stores after the kick can still
// fill quadwords PATH1 has not reached, while the prefix already read is sent
// by store_qword() before a later store overwrites it.
void xgkick(Unit &u, Kick &k, std::uint32_t limit = kVu1Qwords) {
    if (!k.active()) return;
    if (g_reference_dry) { k.clear(); return; }
    if (limit <= k.sent) return;
    const std::uint32_t qwords = u.data_qwords;
    const std::uint32_t first = k.address & (qwords - 1);
    limit = std::min(limit, qwords);
    bool cut = false;
    static const bool batch_log = std::getenv("PS2_VU_BATCH_LOG") != nullptr;
    while (!k.eop && k.end < limit) {
        Reg128 tag;
        std::memcpy(&tag, qword(u, first + k.end), 16);
        const std::uint64_t tag0 = tag.d[0];
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag0) & 0x7FFFu;
        const std::uint32_t flg = static_cast<std::uint32_t>(tag0 >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag0 >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (body >= qwords - k.end) {
            // The tag claims more data than all of VU1 memory: it is not a
            // real tag (runaway packet); drop it and end the packet here.
            cut = true;
            break;
        }
        const bool track = batch_log && g_batch.active;
        const std::uint64_t regs = tag.d[1];
        if (track) {
            for (std::uint32_t r = 0; r < nreg; ++r) {
                const std::uint32_t rg = static_cast<std::uint32_t>(regs >> (r * 4)) & 0xFu;
                if (rg == 0x04u || rg == 0x05u) g_batch.out_xyz += nloop;
            }
            ++g_batch.kicks;
        }
        if (track || g_kick_wanted) {
            for (std::uint32_t i = 0; i < body; ++i) {
                Reg128 data;
                std::memcpy(&data, qword(u, first + k.end + 1 + i), 16);
                if (flg == 0) {
                    const std::uint32_t rg = static_cast<std::uint32_t>(regs >> ((i % nreg) * 4)) & 0xFu;
                    if (rg == 0x04u || rg == 0x05u) {
                        if (track && ((data.d[1] >> 47) & 1u)) ++g_batch.out_adc;
                        if (g_kick_wanted) g_kick_w_words.push_back(data.w[3] & 0xFFFFu);
                    }
                }
            }
        }
        k.end += 1u + body;
        k.eop = (tag0 >> 15) & 1u;
    }
    const std::uint32_t count = std::min(k.end, limit) - k.sent;
    if (count) {
        const std::uint32_t start = (first + k.sent) & (qwords - 1);
        g_last_kick = k.address & 0x3FFFu;
        g_last_kick_entry = k.pc;
        g_last_kick_key = current_key();
        if (start + count <= qwords) {
            gif::transfer(1, u.data + static_cast<std::size_t>(start) * 16u, count);
        } else {
            std::uint8_t buffer[16 * 1024 + 16];
            std::uint32_t moved = 0, at = start;
            while (moved < count) {
                const std::uint32_t run = std::min(count - moved, qwords - at);
                std::memcpy(buffer + static_cast<std::size_t>(moved) * 16u,
                            u.data + static_cast<std::size_t>(at) * 16u,
                            static_cast<std::size_t>(run) * 16u);
                moved += run;
                at = 0;
            }
            gif::transfer(1, buffer, count);
        }
        k.sent += count;
    }
    if (!cut && (k.sent < k.end || (!k.eop && k.sent < qwords))) return;
    if (g_kick_wanted) {
        static const char *const kw = std::getenv("PS2_KICK_W");
        static const unsigned long long kat = kw ? std::strtoull(kw, nullptr, 0) : ~0ull;
        if (kw && ps2::frame_count() == kat) {
            bool unusual = false;
            for (unsigned v : g_kick_w_words) {
                const unsigned d = (v - 0x7FFFu) & 0xFFFFu;
                if (!(d <= 2 || (d >= 0x20 && d <= 0x22) || v == 0xFFFFu)) unusual = true;
            }
            if (unusual || (k.address & 0x3FFFu) == 0x20u || (k.address & 0x3FFFu) == 0x30u) {
                static std::uint64_t shown = 0;
                if (shown++ < 200) {
                    std::fprintf(stderr, "[kickw] f%llu addr %04X entry %04X key %016llX n %zu unusual %d seq:",
                                 static_cast<unsigned long long>(ps2::frame_count()), k.address & 0x3FFFu, k.pc,
                                 static_cast<unsigned long long>(current_key()), g_kick_w_words.size(), unusual ? 1 : 0);
                    for (unsigned v : g_kick_w_words) std::fprintf(stderr, " %04X", v);
                    std::fputc('\n', stderr);
                }
            }
        }
        g_kick_w_words.clear();
    }
    k.clear();
}

#ifndef PS2_VU_NATIVE_ONLY
// VU1 stores must let a live XGKICK read a quadword before it is overwritten.
std::uint8_t *store_qword_unit(Unit &u, std::uint32_t index) {
    if (u.regs == &g_vu1 && g_vu1_kick.active()) {
        const std::uint32_t now = u.pipe ? u.pipe->t : kStartCycle;
        if (const std::uint32_t limit = g_vu1_kick.before_store(index, now)) xgkick(u, g_vu1_kick, limit);
    }
    return qword(u, index);
}

// A VU branch that reads an integer register the instruction right before it
// wrote sees the value from before that write: the integer pipeline commits
// after the branch unit reads, and compiled game code counts on it (a loop
// that decrements its counter just before testing it runs one pass more). A
// flag reading instruction (FMAND, FCAND...) writing the register does not
// delay it. PCSX2 calls this the branch VI delay.
struct BranchView {
    std::uint16_t before[16] = {};
    bool live = false;

    // Before an instruction runs: what its branch, if it is one, reads.
    void arm(Unit &u) const { u.branch_vi = live ? before : nullptr; }
    // Keep the registers as they are before this instruction for the next one.
    void snapshot(const Vu0Regs &r, std::uint16_t (&now)[16]) const { std::memcpy(now, r.vi, sizeof now); }
    void commit(const std::uint16_t (&was)[16], std::uint32_t lo, bool lower_ran) {
        std::memcpy(before, was, sizeof before);
        live = lower_ran && !branch_delay_exempt(lo);
    }
};

void trace_w(std::uint32_t pc, std::uint32_t qw, std::uint32_t value, const Vu0Regs &r) {
    static const char *const e = std::getenv("PS2_VU_STORE_TRACE");
    if (!e) return;
    static const unsigned long long at = std::strtoull(e, nullptr, 0);
    if (at && ps2::frame_count() < at) return;
    if ((qw & 0x3FFu) > 0x100u) return;
    std::fprintf(stderr, "[vustore] pc %04X qw %03X val %08X vi:", pc, qw & 0x3FFu, value);
    for (int k = 1; k <= 11; ++k) std::fprintf(stderr, " %04X", r.vi[k]);
    std::fputc('\n', stderr);
}

void lower(Unit &u, std::uint32_t w, std::uint32_t pc, std::uint32_t &npc, bool &branch) {
    Vu0Regs &r = *u.regs;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const std::uint32_t ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    const auto clip_flags = [&]() { return u.pipe ? u.pipe->clip() : r.clip; };
    const auto status_flags = [&]() { return u.pipe ? u.pipe->status() : r.status; };
    const auto mac_flags_now = [&]() { return u.pipe ? u.pipe->mac() : r.mac; };
    const auto branch_to = [&](std::uint32_t target) {
        npc = target & u.code_mask;
        branch = true;
    };
    const auto bvi = [&](unsigned k) -> std::uint16_t { return u.branch_vi ? u.branch_vi[k] : r.vi[k]; };
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: store_vi(r, id, r.vi[is] + r.vi[it]); break;
            case 0x31: store_vi(r, id, r.vi[is] - r.vi[it]); break;
            case 0x32: store_vi(r, it, r.vi[is] + static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: store_vi(r, id, r.vi[is] & r.vi[it]); break;
            case 0x35: store_vi(r, id, r.vi[is] | r.vi[it]); break;
            default:
                if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower op 0x%08X at 0x%04X\n", w, pc);
                break;
            }
            return;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.vf[fs].w[i]; break;
        case 0x31: if (ft) { const Reg128 s = r.vf[fs]; for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = s.w[(i + 1) & 3]; } break;
        case 0x34: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            store_vi(r, is, r.vi[is] + 1u);
            break;
        }
        case 0x35: {
            std::uint8_t *q = store_qword_unit(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) { std::memcpy(q + i * 4, &r.vf[fs].w[i], 4); if (i == 3) trace_w(pc, r.vi[it], r.vf[fs].w[3], r); }
            store_vi(r, it, r.vi[it] + 1u);
            break;
        }
        case 0x36: {
            store_vi(r, is, r.vi[is] - 1u);
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            break;
        }
        case 0x37: {
            store_vi(r, it, r.vi[it] - 1u);
            std::uint8_t *q = store_qword_unit(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) { std::memcpy(q + i * 4, &r.vf[fs].w[i], 4); if (i == 3) trace_w(pc, r.vi[it], r.vf[fs].w[3], r); }
            break;
        }
        case 0x38: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::div(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 7));
            break;
        }
        case 0x39: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::sqrt(r, r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 7));
            break;
        }
        case 0x3A: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::rsqrt(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, q_delay_of(u, pc, 13));
            break;
        }
        case 0x3B: if (u.pipe) u.pipe->flush_q(r); break;
        case 0x3C: store_vi(r, it, r.vf[fs].w[fsf]); break;
        case 0x3D: if (ft) { const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[is]))); for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = v; } break;
        case 0x3E: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            for (int i = 0; i < 4; ++i)
                if (dest & (8u >> i)) {
                    std::uint16_t v;
                    std::memcpy(&v, q + i * 4, 2);
                    store_vi(r, it, v);
                    break;
                }
            break;
        }
        case 0x3F: {
            std::uint8_t *q = store_qword_unit(u, r.vi[is]);
            const std::uint32_t v = r.vi[it];
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) { std::memcpy(q + i * 4, &v, 4); if (i == 3) trace_w(pc, r.vi[is], v, r); }
            break;
        }
        case 0x40:
            r.r = vu::rand_next(r.r);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.r | fp::kOne;
            break;
        case 0x41: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = (r.r & 0x7FFFFFu) | fp::kOne; break;
        case 0x42: r.r = r.vf[fs].w[fsf] & 0x7FFFFFu; break;
        case 0x43: r.r = (r.r ^ r.vf[fs].w[fsf]) & 0x7FFFFFu; break;
        case 0x64: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.p; break;
        case 0x68: store_vi(r, it, g_top); break;
        case 0x69: store_vi(r, it, g_itop); break;
        case 0x6C:
            if (u.regs == &g_vu1) kick(1, r.vi[is], u.pipe ? u.pipe->t : kStartCycle);
            break;
        case 0x70: case 0x71: case 0x72: case 0x73: {
            const float x = u2f(r.vf[fs].w[0]), y = u2f(r.vf[fs].w[1]), z = u2f(r.vf[fs].w[2]);
            const float sum = x * x + y * y + z * z;
            float p = sum;
            if (index == 0x71) p = sum != 0.0f ? 1.0f / sum : 3.4e38f;
            if (index == 0x72) p = std::sqrt(sum);
            if (index == 0x73) p = sum != 0.0f ? 1.0f / std::sqrt(sum) : 3.4e38f;
            r.p = f2u(p);
            break;
        }
        case 0x74: r.p = f2u(std::atan2(u2f(r.vf[fs].w[1]), u2f(r.vf[fs].w[0]))); break;
        case 0x75: r.p = f2u(std::atan2(u2f(r.vf[fs].w[2]), u2f(r.vf[fs].w[0]))); break;
        case 0x76: r.p = f2u(u2f(r.vf[fs].w[0]) + u2f(r.vf[fs].w[1]) + u2f(r.vf[fs].w[2]) + u2f(r.vf[fs].w[3])); break;
        case 0x78: r.p = f2u(std::sqrt(std::fabs(u2f(r.vf[fs].w[fsf])))); break;
        case 0x79: { const float v = std::sqrt(std::fabs(u2f(r.vf[fs].w[fsf]))); r.p = f2u(v != 0.0f ? 1.0f / v : 3.4e38f); break; }
        case 0x7A: { const float v = u2f(r.vf[fs].w[fsf]); r.p = f2u(v != 0.0f ? 1.0f / v : 3.4e38f); break; }
        case 0x7B: break;
        case 0x7C: r.p = f2u(std::sin(u2f(r.vf[fs].w[fsf]))); break;
        case 0x7D: r.p = f2u(std::atan(u2f(r.vf[fs].w[fsf]))); break;
        case 0x7E: r.p = f2u(std::exp(-u2f(r.vf[fs].w[fsf]))); break;
        default:
            if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower special 0x%X (0x%08X) at 0x%04X\n", index, w, pc);
            break;
        }
        return;
    }
    const std::uint32_t target = pc + 8u + static_cast<std::uint32_t>(imm11) * 8u;
    switch (w >> 25) {
    case 0x00: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
        break;
    }
    case 0x01: {
        std::uint8_t *q = store_qword_unit(u, r.vi[it] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) { std::memcpy(q + i * 4, &r.vf[fs].w[i], 4); if (i == 3) trace_w(pc, r.vi[it] + static_cast<std::uint32_t>(imm11), r.vf[fs].w[3], r); }
        break;
    }
    case 0x04: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i)
            if (dest & (8u >> i)) {
                std::uint16_t v;
                std::memcpy(&v, q + i * 4, 2);
                store_vi(r, it, v);
                break;
            }
        break;
    }
    case 0x05: {
        std::uint8_t *q = store_qword_unit(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        const std::uint32_t v = r.vi[it];
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) { std::memcpy(q + i * 4, &v, 4); if (i == 3) trace_w(pc, r.vi[is] + static_cast<std::uint32_t>(imm11), v, r); }
        break;
    }
    case 0x08: store_vi(r, it, r.vi[is] + (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x09: store_vi(r, it, r.vi[is] - (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x10: store_vi(r, 1, (clip_flags() & 0xFFFFFFu) == (w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x11:
        r.clip = w & 0xFFFFFFu;
        if (u.pipe) u.pipe->set_clip(r.clip, u.pipe->t - 4u);
        break;
    case 0x12: store_vi(r, 1, (clip_flags() & w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x13: store_vi(r, 1, ((clip_flags() | w) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); break;
    case 0x14: store_vi(r, it, (status_flags() & 0xFFFu) == ((((w >> 10) & 0x800u) | (w & 0x7FFu))) ? 1u : 0u); break;
    case 0x15:
        r.status = (status_flags() & 0x3Fu) | ((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
        if (u.pipe) u.pipe->force_mac(r.mac, r.status);
        break;
    case 0x16: store_vi(r, it, status_flags() & (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x17: store_vi(r, it, ((status_flags() | (((w >> 10) & 0x800u) | (w & 0x7FFu))) & 0xFFFu) == 0xFFFu ? 1u : 0u); break;
    case 0x18: store_vi(r, it, (mac_flags_now() & 0xFFFFu) == r.vi[is] ? 1u : 0u); break;
    case 0x1A: store_vi(r, it, mac_flags_now() & r.vi[is]); break;
    case 0x1B: store_vi(r, it, ((mac_flags_now() | r.vi[is]) & 0xFFFFu) == 0xFFFFu ? 1u : 0u); break;
    case 0x1C: store_vi(r, it, clip_flags() & 0xFFFu); break;
    case 0x20: branch_to(target); break;
    case 0x21: store_vi(r, it, (pc + 16u) / 8u); branch_to(target); break;
    case 0x24: branch_to(static_cast<std::uint32_t>(r.vi[is]) * 8u); break;
    case 0x25: { const std::uint32_t t = static_cast<std::uint32_t>(r.vi[is]) * 8u; store_vi(r, it, (pc + 16u) / 8u); branch_to(t); break; }
    case 0x28: if (bvi(is) == bvi(it)) branch_to(target); break;
    case 0x29: if (bvi(is) != bvi(it)) branch_to(target); break;
    case 0x2C: if (static_cast<std::int16_t>(bvi(is)) < 0) branch_to(target); break;
    case 0x2D: if (static_cast<std::int16_t>(bvi(is)) > 0) branch_to(target); break;
    case 0x2E: if (static_cast<std::int16_t>(bvi(is)) <= 0) branch_to(target); break;
    case 0x2F: if (static_cast<std::int16_t>(bvi(is)) >= 0) branch_to(target); break;
    default:
        if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower 0x%08X at 0x%04X\n", w, pc);
        break;
    }
}

#endif
}

void reset() {
    if (gs::queue::vu_active() && gs::queue::role() != gs::queue::Role::Vu) {
        gs::queue::vu().post(gs::queue::kVuReset, 0, 0, nullptr, 0);
        return;
    }
    std::memset(&g_vu1, 0, sizeof g_vu1);
    g_vu1.vf[0].w[3] = fp::kOne;
    g_top = g_itop = 0;
    g_vu1_kick.clear();
}

Vu0Regs &regs(int unit) { return unit ? g_vu1 : g_cpu.vu0; }

std::uint32_t tpc(int unit) { return regs(unit).tpc; }

void set_tops(std::uint32_t top, std::uint32_t itop) {
    g_top = top;
    g_itop = itop;
}

#ifndef PS2_VU_NATIVE_ONLY
void run_fast(int n, std::uint32_t address);
#endif

std::unordered_map<std::uint64_t, ProgramFn> g_programs;
std::uint64_t g_aot_hits = 0, g_aot_misses = 0;
struct VuStats {
    ~VuStats() {
        if (std::getenv("PS2_VU_STATS"))
            std::fprintf(stderr, "[vu] AOT hits %llu misses %llu\n",
                         static_cast<unsigned long long>(g_aot_hits),
                         static_cast<unsigned long long>(g_aot_misses));
    }
};
VuStats g_vu_stats;

struct Candidate {
    std::vector<std::uint32_t> runs;
    std::vector<std::uint8_t> code;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
};

struct EntryCache {
    std::uint32_t generation = 0;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    std::vector<Candidate> candidates;
    std::uint32_t next = 0;
};

bool candidate_matches(const Candidate &c) {
    const std::uint8_t *code = c.code.data();
    for (std::size_t i = 0; i < c.runs.size(); i += 2) {
        if (std::memcmp(g_vu1_code + c.runs[i], code, c.runs[i + 1]) != 0) return false;
        code += c.runs[i + 1];
    }
    return true;
}

Candidate make_candidate(std::vector<std::uint32_t> pcs) {
    std::sort(pcs.begin(), pcs.end());
    Candidate c;
    for (std::uint32_t pc : pcs) {
        if (!c.runs.empty() && c.runs[c.runs.size() - 2] + c.runs.back() == pc) c.runs.back() += 8;
        else {
            c.runs.push_back(pc);
            c.runs.push_back(8);
        }
        c.code.insert(c.code.end(), g_vu1_code + pc, g_vu1_code + pc + 8);
    }
    return c;
}
std::unordered_map<std::uint64_t, ProgramFn> g_jit_programs;
std::vector<std::uint32_t> *g_kick_log = nullptr;
std::int64_t *g_capture = nullptr;

ProgramFn jit_program(std::uint64_t key, std::uint32_t address) {
    const auto it = g_jit_programs.find(key);
    if (it != g_jit_programs.end()) return it->second;
    const ProgramFn fn = jit::compile(g_vu1_code, address & 16383u);
    g_jit_programs[key] = fn;
    return fn;
}
EntryCache g_entries[2048];

void code_changed(int unit) {
#ifndef PS2_VU_NATIVE_ONLY
    g_scan[unit & 1] = true;
#endif
    ++g_generation[unit & 1];
}

void register_aot_key(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *)) {
    if (std::getenv("PS2_NO_VU_AOT")) return;
    if (fn) g_programs[key] = fn;
}

std::atomic<std::uint32_t> g_cur_entry0{0};
void set_current_entry0(std::uint32_t pc) { g_cur_entry0.store(pc, std::memory_order_relaxed); }
std::uint32_t current_entry0() { return g_cur_entry0.load(std::memory_order_relaxed); }

void register_programs(const Program *programs, std::uint32_t count) {
    // Diagnostic: PS2_NO_VU_AOT=1 runs the interpreter even when the build
    // has precompiled VU1 programs, useful to measure or bisect a JIT/compile
    // difference.
    if (std::getenv("PS2_NO_VU_AOT")) return;
    for (std::uint32_t i = 0; i < count; ++i)
        if (programs[i].function) g_programs[programs[i].key] = programs[i].function;
}

void kick(Kick &packet, std::uint32_t limit) {
    if (!packet.active()) return;
    if (limit == 0) { packet.clear(); return; }
    Unit u = unit_of(1);
    xgkick(u, packet, limit);
}

void kick(int unit, std::uint32_t address, std::uint32_t now) {
    if (g_kick_log && unit == 1) g_kick_log->push_back(address);
    if (unit != 1 || g_reference_dry) return;
    Unit u = unit_of(1);
    if (g_vu1_kick.active()) xgkick(u, g_vu1_kick);  // a second XGKICK waits for PATH1 to finish the first
    {
        // PS2_REDIRECT_KICK=entry:from:to[,entry:from:to...]: in a 60 Hz
        // cutscene, make a kick that reads geometry buffer `from` read `to`
        // instead. The character is drawn twice from two geometry buffers that
        // hold the same model at the current and the previous pose; pointing
        // both at the current buffer makes the two passes coincide (single
        // character) instead of ghosting.
        struct Redir { std::uint32_t entry, from, to; };
        static const std::vector<Redir> redir = [] {
            std::vector<Redir> v;
            if (const char *spec = std::getenv("PS2_REDIRECT_KICK")) {
                const char *p = spec;
                while (*p) {
                    unsigned e = 0, a = 0, b = 0; int n = 0;
                    if (std::sscanf(p, "%x:%x:%x%n", &e, &a, &b, &n) == 3) { v.push_back({e, a, b}); p += n; }
                    else break;
                    while (*p == ',' || *p == ' ') ++p;
                }
            }
            return v;
        }();
        if (!redir.empty()) {
            static const bool all = std::getenv("PS2_GATE_ENTRY_ALL") != nullptr;
            if (all || ps2::retime_cutscene()) {
                const std::uint32_t e = current_entry();
                const std::uint32_t a = address & (u.data_qwords - 1);
                for (const Redir &r : redir)
                    if (r.entry == e && r.from == a) { address = r.to; break; }
            }
        }
    }
    {
        // PS2_COPY_KICK=entry:from:to:qwords[,entry:from:to:qwords...]: in a
        // 60 Hz cutscene, just before a kick reads geometry buffer `from`,
        // copy `qwords` qwords of the current-pose buffer `to` into `from`.
        // The character is drawn twice per field from two geometry buffers
        // (one per pose); forcing the stale buffer to the current pose makes
        // both passes draw the same character (single, complete).
        struct CopySpec { std::uint32_t entry, from, to, qwords; };
        static const std::vector<CopySpec> copy_spec = [] {
            std::vector<CopySpec> v;
            if (const char *spec = std::getenv("PS2_COPY_KICK")) {
                const char *p = spec;
                while (*p) {
                    unsigned e = 0, a = 0, b = 0, q = 0; int n = 0;
                    if (std::sscanf(p, "%x:%x:%x:%x%n", &e, &a, &b, &q, &n) == 4) {
                        v.push_back({e, a, b, q});
                        p += n;
                    } else break;
                    while (*p == ',' || *p == ' ') ++p;
                }
            }
            return v;
        }();
        if (!copy_spec.empty()) {
            static const bool all = std::getenv("PS2_GATE_ENTRY_ALL") != nullptr;
            if (all || ps2::retime_cutscene()) {
                const std::uint32_t e = current_entry();
                const std::uint32_t a = address & (u.data_qwords - 1);
                for (const CopySpec &c : copy_spec) {
                    if (c.entry != e || c.from != a) continue;
                    for (std::uint32_t i = 0; i < c.qwords; ++i)
                        std::memcpy(qword(u, c.from + i), qword(u, c.to + i), 16);
                    break;
                }
            }
        }
    }
    {
        static const char *const kd = std::getenv("PS2_KICK_DUMP");
        static const unsigned long long kat = kd ? std::strtoull(kd, nullptr, 0) : ~0ull;
        if (kd && ps2::frame_count() == kat && (address == 0x20u || address == 0x30u)) {
            std::fprintf(stderr, "[kickdump] f%llu addr %04X\n", static_cast<unsigned long long>(ps2::frame_count()), address);
            for (int i = 0; i < 72; ++i) {
                Reg128 q;
                std::memcpy(&q, qword(u, address + static_cast<std::uint32_t>(i)), 16);
                std::fprintf(stderr, "[kickdump]   %04X  %08X %08X %08X %08X\n", address + i,
                             q.w[0], q.w[1], q.w[2], q.w[3]);
            }
        }
    }
    {
        static const char *const kd = std::getenv("PS2_KICK_VU1");
        static bool init = false, done = false;
        static unsigned long long kf = 0; static unsigned ke = 0; static char kpath[200] = {};
        if (kd && !init) {
            init = true;
            if (std::sscanf(kd, "%llu,%x,%199s", &kf, &ke, kpath) != 3) kpath[0] = 0;
        }
        if (kpath[0] && !done && ps2::frame_count() == kf && current_entry() == ke) {
            done = true;
            if (std::FILE *f = std::fopen(kpath, "wb")) {
                std::fwrite(u.data, 16, u.data_qwords, f);
                std::fclose(f);
            }
            std::fprintf(stderr, "[kickvu1] f%llu entry %04X -> %s (%u qwords)\n",
                         (unsigned long long)ps2::frame_count(), ke, kpath, u.data_qwords);
        }
    }
    {
        static const bool gtrace = std::getenv("PS2_GATE_TRACE") != nullptr;
        if (gtrace && current_entry() == 0x02F8u)
            std::fprintf(stderr, "[gate] f%llu entry 02F8 kick addr %04X\n",
                         static_cast<unsigned long long>(ps2::frame_count()), address);
        // PS2_GATE_ENTRY=a,b,...: in a 60 Hz ADV/cutscene, drop the GIF kicked
        // by these VU1 program entries. The character's duplicate (stale) pass
        // is produced by a dedicated entry (0x02F8 in the bug_personagem
        // scene); dropping it at the source removes the ghost for both the
        // GSdx and the software/WebGPU backends. Cutscene-only by default so
        // gameplay is untouched; PS2_GATE_ENTRY_ALL=1 lifts that restriction.
        static const std::vector<std::uint32_t> gate_entries = [] {
            std::vector<std::uint32_t> v;
            if (const char *spec = std::getenv("PS2_GATE_ENTRY")) {
                const char *p = spec;
                while (*p) {
                    unsigned a = 0; int used = 0;
                    if (std::sscanf(p, "%x%n", &a, &used) == 1) { v.push_back(a); p += used; }
                    while (*p == ',' || *p == ' ') ++p;
                    if (!used) break;
                }
            }
            return v;
        }();
        if (!gate_entries.empty()) {
            static const bool all = std::getenv("PS2_GATE_ENTRY_ALL") != nullptr;
            if (all || ps2::retime_cutscene()) {
                const std::uint32_t e = current_entry();
                for (std::uint32_t g : gate_entries)
                    if (g == e) return;
            }
        }
        // PS2_GATE_KICK=entry:addr[,entry:addr...] : drop only the kicks of a
        // given VU1 program that read a specific data buffer. The character is
        // drawn twice per field from two geometry buffers (0x1A5 / 0x337); one
        // of them carries the previous (frozen) pose. Cutscene-only.
        static const std::vector<std::pair<std::uint32_t, std::uint32_t>> gate_kick = [] {
            std::vector<std::pair<std::uint32_t, std::uint32_t>> v;
            if (const char *spec = std::getenv("PS2_GATE_KICK")) {
                const char *p = spec;
                while (*p) {
                    unsigned e = 0, a = 0; int n1 = 0, n2 = 0;
                    if (std::sscanf(p, "%x:%x%n", &e, &a, &n2) == 2) { v.emplace_back(e, a); p += n2; }
                    else break;
                    (void)n1;
                    while (*p == ',' || *p == ' ') ++p;
                }
            }
            return v;
        }();
        if (!gate_kick.empty()) {
            static const bool all = std::getenv("PS2_GATE_ENTRY_ALL") != nullptr;
            if (all || ps2::retime_cutscene()) {
                const std::uint32_t e = current_entry();
                const std::uint32_t a = address & (u.data_qwords - 1);
                for (const auto &g : gate_kick)
                    if (g.first == e && g.second == a) return;
            }
        }
    }
    static const bool snap_needed = [] {
        return std::getenv("PS2_DRAW_VU1") != nullptr || std::getenv("PS2_KICK_SRC") != nullptr;
    }();
    const std::uint32_t kseq = snap_needed
                                   ? note_kick_snapshot(u.data, g_top, address & (u.data_qwords - 1), current_entry())
                                   : 0;
    {
        static const bool ksrc = std::getenv("PS2_KICK_SRC") != nullptr;
        if (ksrc && current_entry() == 0x0028u) {
            int n = 0;
            const vif::VifRec *rec = vif::vif_recent(n);
            std::fprintf(stderr, "[ksrc] seq %u addr %04X tops %04X:", kseq,
                         address & (u.data_qwords - 1), g_top);
            const int start = n > 20 ? n - 20 : 0;
            for (int i = start; i < n; ++i)
                std::fprintf(stderr, " %03X/%u/%08X", rec[i].dest, rec[i].words, rec[i].src);
            std::fputc('\n', stderr);
        }
    }
    g_kick_w_words.clear();
    g_vu1_kick = Kick{};
    g_vu1_kick.address = address;
    g_vu1_kick.cycle = now ? now : kStartCycle;
    g_vu1_kick.pc = current_entry();
}

void kick(int unit, std::uint32_t address) {
    if (unit != 1) return;
    kick(1, address, kStartCycle);
    if (g_vu1_kick.active()) kick(g_vu1_kick);
}

std::uint32_t top() { return g_top; }
std::uint32_t itop() { return g_itop; }

ProgramFn lookup(std::uint32_t address);

std::atomic<std::uint64_t> g_interpreted_calls{0};

std::uint64_t interpreted_calls() { return g_interpreted_calls.load(std::memory_order_relaxed); }
std::uint64_t aot_hits() { return g_aot_hits; }
std::uint64_t aot_misses() { return g_aot_misses; }

#ifndef PS2_VU_NATIVE_ONLY
void check_jit(ProgramFn compiled, ProgramFn jit) {
    static std::uint64_t calls = 0, escapes = 0, mismatches = 0;
    static std::uint8_t before_mem[16384], jit_mem[16384];
    const Vu0Regs before = g_vu1;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<std::uint32_t> jit_kicks, kicks;
    jit::g_dry = true;
    jit::g_escape = -1;
    jit::g_kicks = &jit_kicks;
    jit(g_vu1, g_vu1_mem);
    jit::g_dry = false;
    const std::int64_t jit_escape = jit::g_escape;
    const Vu0Regs after = g_vu1;
    std::memcpy(jit_mem, g_vu1_mem, sizeof jit_mem);
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    std::int64_t escape = -1;
    g_kick_log = &kicks;
    g_capture = &escape;
    compiled(g_vu1, g_vu1_mem);
    g_capture = nullptr;
    g_kick_log = nullptr;
    ++calls;
    if (escape >= 0) ++escapes;
    if (escape != jit_escape || std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0 || kicks != jit_kicks) {
        if (++mismatches <= 10) {
            int vf = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            std::fprintf(stderr, "[jit] mismatch at tpc 0x%X escape %lld/%lld: vf%d acc %d vi %d q/p/i/r %d flags %d mem %d kicks %zu/%zu\n", before.tpc, static_cast<long long>(jit_escape), static_cast<long long>(escape), vf,
                         std::memcmp(&after.acc, &g_vu1.acc, 16) != 0, std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip,
                         std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0, jit_kicks.size(), kicks.size());
        }
    }
    if (calls % 2000 == 0)
        std::fprintf(stderr, "[jit] checked %llu calls, %llu mismatches, %llu through the interpreter\n", static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(escapes));
    if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
}

#endif
void run_entry(int unit, std::uint32_t pc);
void run(int n, std::uint32_t address);

bool g_chaining = false;
std::int64_t g_chained = -1;
std::uint64_t g_last_key = 0;

void interpret(int unit, std::uint32_t pc) {
#ifndef PS2_VU_NATIVE_ONLY
    if (unit == 1 && g_capture) {
        *g_capture = pc;
        return;
    }
    if (unit != 1) {
        run_entry(unit, pc);
        return;
    }
#else
    if (unit != 1) {
        run(0, pc);
        return;
    }
#endif
    if (g_chaining) {
        g_chained = pc;
        return;
    }
    g_chaining = true;
    for (;;) {
        run_entry(1, pc);
        // The generated/interpreter frame uses a fresh FlagPipe per entry, so
        // finish any live XGKICK packet before a handoff starts the next one.
        if (g_vu1_kick.active()) kick(g_vu1_kick);
        if (g_chained < 0) break;
        pc = static_cast<std::uint32_t>(g_chained);
        g_chained = -1;
    }
    g_chaining = false;
}

std::atomic<std::uint32_t> g_cur_entry{0};
std::atomic<void *> g_cur_fn{nullptr};
std::uint32_t current_entry() { return g_cur_entry.load(std::memory_order_relaxed); }
void *current_fn() { return g_cur_fn.load(std::memory_order_relaxed); }

#ifdef PS2_VU_NATIVE_ONLY
void run_entry(int unit, std::uint32_t pc) {
    if (unit != 1) {
        std::fprintf(stderr, "[vu] run_entry: unit %d has no native program\n", unit);
        std::abort();
    }
    g_cur_entry.store(pc, std::memory_order_relaxed);
    const ProgramFn fn = lookup(pc);
    if (!fn) {
        std::fprintf(stderr, "[vu1] native compile failed for entry %04X\n", pc);
        std::abort();
    }
    g_cur_fn.store(reinterpret_cast<void *>(fn), std::memory_order_relaxed);
    fn(g_vu1, g_vu1_mem);
}
#else
void run_entry(int unit, std::uint32_t pc) {
    if (unit == 1) {
        // The batch bookkeeping (and the per-entry std::map copy below) only
        // feeds PS2_VU_BATCH_LOG/PS2_TRI_SEQ. It ran for every VU1 entry
        // (thousands per frame) and cost a map assignment each time.
        static const bool batch_tracking = [] {
            return std::getenv("PS2_VU_BATCH_LOG") != nullptr || std::getenv("PS2_TRI_SEQ") != nullptr;
        }();
        if (batch_tracking) {
            flush_batch();
            g_batch.active = true;
            g_batch.entry = pc;
            g_batch.frame = ps2::frame_count();
            g_batch.in_words = g_vif_pending_words;
            g_vif_pending_words = 0;
            g_batch_w = g_pending_w;
            g_pending_w.clear();
        }
        g_cur_entry.store(pc, std::memory_order_relaxed);
    }
    // Compiled programs are the default; retain an interpreter override for
    // differential checks and diagnosing newly recorded programs.
    static const bool interpret_only = std::getenv("PS2_VU_INTERPRET") != nullptr;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static std::uint64_t compiled = 0, interpreted = 0;
    static std::unordered_map<std::uint32_t, std::uint64_t> misses;
    if (unit == 1 && !interpret_only) {
        const ProgramFn fn = lookup(pc);
        {
            static const char *const rt = std::getenv("PS2_VU_RUN_TRACE");
            static const unsigned long long rat = rt ? std::strtoull(rt, nullptr, 0) : ~0ull;
            if (rt && ps2::frame_count() >= rat) {
                static std::uint64_t shown = 0;
                if (shown < 6000) { ++shown; std::fprintf(stderr, "[vurun] f%llu pc %04X fn %p key %016llX\n",
                    static_cast<unsigned long long>(ps2::frame_count()), pc, reinterpret_cast<void *>(fn),
                    static_cast<unsigned long long>(g_entries[(pc & 16383u) >> 3].key)); }
            }
        }
        if (fn && pc == 0x608u) {
            static bool once = false;
            if (!once) {
                once = true;
                const std::uint64_t key = g_last_key ? g_last_key : g_entries[(pc & 16383u) >> 3].key;
                std::fprintf(stderr, "[vukey] pc 0608 key %016llX\n", static_cast<unsigned long long>(key));
            }
        }
        if (fn) {
            g_cur_fn.store(reinterpret_cast<void *>(fn), std::memory_order_relaxed);
            ++compiled;
            const ProgramFn jit = g_entries[(pc & 16383u) >> 3].jit;
            static std::uint64_t sampled = 0;
            static const bool check_vs_interpreter = std::getenv("PS2_VU_CHECK") != nullptr;
            static const bool check_all = std::getenv("PS2_VU_CHECK_ALL") != nullptr;
            static bool checking = false;
            if (check_vs_interpreter && !checking && (check_all || ++sampled % 64 == 0)) {
                // The interpreter is the reference: run the compiled function
                // and, from the same state, the interpreter, and report the
                // first registers or memory they disagree on.
                static std::uint64_t checked = 0, mismatches = 0;
                static std::uint8_t before_mem[16384], run_mem[16384];
                const Vu0Regs before = g_vu1;
                std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
                std::int64_t escape = -1;
                const std::uint64_t key = program_key(g_vu1_code, reachable(g_vu1_code, 16383u, pc & 16383u), pc & 16383u);
                g_capture = &escape;
                fn(g_vu1, g_vu1_mem);
                g_capture = nullptr;
                const Vu0Regs after = g_vu1;
                std::memcpy(run_mem, g_vu1_mem, sizeof run_mem);
                const Kick compiled_kick = g_vu1_kick;
                g_vu1_kick.clear();
                g_vu1 = before;
                std::memcpy(g_vu1_mem, before_mem, kVu1MemBytes);
                // The reference is the interpreter loop itself: interpret()
                // would only queue the entry while a chain is running.
                checking = true;
                g_reference_dry = true;
                run_fast(1, pc);
                g_reference_dry = false;
                checking = false;
                g_vu1_kick = compiled_kick;
                if (escape < 0 && (std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(run_mem, g_vu1_mem, sizeof run_mem) != 0)) {
                    static bool dumped = false;
                    const char *dump_env = std::getenv("PS2_VU_DUMP");
                    bool reg_diff = false;
                    for (int i = 0; i < 32 && !reg_diff; ++i)
                        for (int l = 0; l < 4; ++l) {
                            const std::uint32_t a = after.vf[i].w[l], b = g_vu1.vf[i].w[l];
                            const std::int64_t d = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
                            if (d > 0x100 || d < -0x100) { reg_diff = true; break; }
                        }
                    if (std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0 || after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip) reg_diff = true;
                    for (int l = 0; l < 4 && !reg_diff; ++l) {
                        const std::uint32_t a = after.acc.w[l], b = g_vu1.acc.w[l];
                        const std::int64_t d = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
                        if (d > 0x100 || d < -0x100) reg_diff = true;
                    }
                    if (dump_env && !dumped && reg_diff) {
                        dumped = true;
                        std::string path = std::string(dump_env);
                        if (std::FILE *df = std::fopen(path.c_str(), "wb")) {
                            std::fwrite(&key, 1, sizeof key, df);
                            std::uint32_t ent = pc & 16383u;
                            std::fwrite(&ent, 1, sizeof ent, df);
                            std::fwrite(&g_top, 1, sizeof g_top, df);
                            std::fwrite(&g_itop, 1, sizeof g_itop, df);
                            std::fwrite(&before, 1, sizeof before, df);
                            std::fwrite(before_mem, 1, 16384, df);
                            std::fwrite(&after, 1, sizeof after, df);
                            std::fwrite(run_mem, 1, 16384, df);
                            std::fwrite(&g_vu1, 1, sizeof g_vu1, df);
                            std::fwrite(g_vu1_mem, 1, 16384, df);
                            std::fclose(df);
                        }
                    }
                    if (++mismatches <= 200) {
                        int vf = -1, lane = -1;
                        std::uint32_t vfa = 0, vfb = 0;
                        for (int i = 0; i < 32 && vf < 0; ++i)
                            for (int l = 0; l < 4; ++l)
                                if (after.vf[i].w[l] != g_vu1.vf[i].w[l]) {
                                    vf = i;
                                    lane = l;
                                    vfa = after.vf[i].w[l];
                                    vfb = g_vu1.vf[i].w[l];
                                    break;
                                }
                        int vi = -1;
                        std::uint32_t via = 0, vib = 0;
                        for (int i = 0; i < 16 && vi < 0; ++i)
                            if (after.vi[i] != g_vu1.vi[i]) {
                                vi = i;
                                via = after.vi[i];
                                vib = g_vu1.vi[i];
                            }
                        std::uint32_t word = ~0u;
                        for (int i = 0; i < 16384 && word == ~0u; ++i) word = run_mem[i] ^ g_vu1_mem[i] ? i : ~0u;
                        const std::uint32_t ma = word == ~0u ? 0 : run_mem[word], mb = word == ~0u ? 0 : g_vu1_mem[word];
                        std::fprintf(stderr, "[vu-check] key %016llX entry %04X call %llu: vf%d.%d %08X/%08X vi%d %04X/%04X qpir%d flags%d mem %d %02X/%02X mac %08X/%08X status %03X/%03X clip %03X/%03X\n",
                                     static_cast<unsigned long long>(key), pc & 16383u, static_cast<unsigned long long>(checked), vf, lane, vfa, vfb, vi, via, vib,
                                     after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                                     after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word == ~0u ? -1 : static_cast<int>(word), ma, mb,
                                     after.mac, g_vu1.mac, after.status & 0xFFFu, g_vu1.status & 0xFFFu, after.clip & 0xFFFu, g_vu1.clip & 0xFFFu);
                    }
                }
                ++checked;
                if (checked == 1 || checked % 100 == 0)
                    std::fprintf(stderr, "[vu-check-summary] sampled %llu calls, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches));
                g_vu1 = after;
                std::memcpy(g_vu1_mem, run_mem, kVu1MemBytes);
                if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
                return;
            }
            if (jit && jit != fn && ++sampled % 32 == 0) check_jit(fn, jit);
            else fn(g_vu1, g_vu1_mem);
            return;
        }
    }
    if (unit == 1) g_interpreted_calls.fetch_add(1, std::memory_order_relaxed);
    if (count && unit == 1) {
        ++misses[pc];
        if (++interpreted % 5000 == 0) {
            std::fprintf(stderr, "[vu1] compiled %llu interpreted %llu:", static_cast<unsigned long long>(compiled), static_cast<unsigned long long>(interpreted));
            for (const auto &[a, n] : misses) std::fprintf(stderr, " %04X:%llu", a, static_cast<unsigned long long>(n));
            std::fprintf(stderr, "\n");
        }
    }
    run_fast(unit, pc);
}

#endif

ProgramFn lookup(std::uint32_t address) {
    EntryCache &e = g_entries[(address & 16383u) >> 3];
    g_last_key = 0;
    if (e.generation == g_generation[1]) return e.function;
    e.generation = g_generation[1];
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c)) {
            e.function = c.function;
            e.jit = c.jit;
            e.key = c.key;
            return e.function;
        }
    const std::vector<std::uint32_t> pcs = reachable(g_vu1_code, 16383u, address);
    const std::uint64_t key = program_key(g_vu1_code, pcs, address & 16383u);
    g_last_key = key;
    e.key = key;
    const auto it = g_programs.find(key);
    e.function = it == g_programs.end() ? nullptr : it->second;
    if (e.function) ++g_aot_hits; else ++g_aot_misses;
    e.jit = nullptr;
#if defined(PS2_VU_NATIVE_ONLY)
    if (!e.function) {
        std::fprintf(stderr, "[vu1] lazy compiled entry %04X key %016llX\n",
                     address & 16383u, static_cast<unsigned long long>(key));
        e.function = jit_program(key, address);
    }
    if (!e.function) {
        std::fprintf(stderr, "[vu1] native compile failed for entry %04X\n", address & 16383u);
        std::abort();
    }
    Candidate c = make_candidate(pcs);
    c.key = key;
    c.function = e.function;
    if (e.candidates.size() < 8) e.candidates.push_back(std::move(c));
    else e.candidates[e.next++ % 8] = std::move(c);
    return e.function;
#else
    const int jit_mode = jit::mode();
    if (jit_mode == 2 || (jit_mode >= 1 && !e.function)) e.function = jit_program(key, address);
    else if (jit_mode == 3) e.jit = jit_program(key, address);
    Candidate c = make_candidate(pcs);
    c.key = key;
    c.function = e.function;
    c.jit = e.jit;
    if (e.candidates.size() < 8) e.candidates.push_back(std::move(c));
    else e.candidates[e.next++ % 8] = std::move(c);
    static const char *record = std::getenv("PS2_VU_RECORD");
    if (!e.function && (record || g_options.on_vu_program)) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(key), address & 16383u);
        if (g_options.on_vu_program) {
            static std::unordered_set<std::string> reported;
            if (reported.insert(name).second) g_options.on_vu_program(name, g_vu1_code, 16384);
            return e.function;
        }
        const std::filesystem::path path = std::filesystem::path(record) / name;
        if (!std::filesystem::exists(path)) {
            std::filesystem::create_directories(record);
            std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(g_vu1_code), 16384);
        }
    }
    return e.function;
#endif
}

#ifndef PS2_VU_NATIVE_ONLY
void run_fast(int n, std::uint32_t address) {
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    const bool flags = g_flags_used[n];
    Decoded *cache = g_decoded[n];
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    UpperOut out;
    static std::uint64_t total = 0, calls = 0;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static const bool record_jumps = std::getenv("PS2_VU_RECORD") != nullptr || static_cast<bool>(g_options.on_vu_program);
    if (count && ++calls % 20000 == 0) std::fprintf(stderr, "[vu1] %llu calls, %llu instructions\n", (unsigned long long)calls, (unsigned long long)total);
    BranchView view;
    for (std::uint32_t steps = 0; steps < 1'000'000; ++steps, ++total) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        Decoded &d = cache[pc >> 3];
        if (!d.valid || d.lo != lo || d.hi != hi) {
            d = decode_upper(lo, hi);
            if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
        }
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        ++pipe.t;
        read_q(u, pipe, r, current, hi);
        fast_upper(r, d, out);
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            bool branch = false;
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && record_jumps && n == 1 && ((lo >> 25) == 0x24u || (lo >> 25) == 0x25u)) lookup(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, !(hi & 0x80000000u));
        if (out.target > 0) {
            Reg128 &dst = out.target == kAcc ? r.acc : r.vf[out.target];
            for (int i = 0; i < 4; ++i)
                if (out.dest & (8u >> i)) dst.w[i] = out.value.w[i];
        }
        if (out.target >= 0 && out.flags && flags) {
            set_flags(r, out.value, out.dest);
            pipe.set_mac(r.mac, r.status);
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
}
#endif

struct Vu0Entry {
    std::uint32_t generation = 0;
    ProgramFn function = nullptr;
};
Vu0Entry g_vu0_entries[512];
std::unordered_map<std::uint64_t, ProgramFn> g_vu0_programs;

void register_aot_vu0_key(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *)) {
    if (fn) g_vu0_programs[key] = fn;
}

void register_vu0_programs(const Program *programs, std::uint32_t count) {
    if (std::getenv("PS2_NO_VU_AOT")) return;
    for (std::uint32_t i = 0; i < count; ++i)
        if (programs[i].function) g_vu0_programs[programs[i].key] = programs[i].function;
}

ProgramFn lookup_vu0(std::uint32_t address) {
#ifndef PS2_VU_NATIVE_ONLY
    static const bool disabled = [] {
        const char *env = std::getenv("PS2_VU_JIT");
        return env && std::strcmp(env, "0") == 0;
    }();
    if (disabled) return nullptr;
#endif
    const std::uint32_t pc = address & 4095u;
    Vu0Entry &e = g_vu0_entries[(pc >> 3) & 511u];
    if (e.generation == g_generation[0]) return e.function;
    e.generation = g_generation[0];
    e.function = nullptr;
    const std::vector<std::uint32_t> pcs = reachable(g_vu0_code, 4095u, pc);
    if (pcs.empty()) return nullptr;
    const std::uint64_t key = program_key(g_vu0_code, pcs, pc);
    const auto it = g_vu0_programs.find(key);
    ProgramFn fn = it == g_vu0_programs.end() ? nullptr : it->second;
    if (!fn) {
        std::fprintf(stderr, "[vu0] lazy compiled entry %04X key %016llX\n",
                     pc, static_cast<unsigned long long>(key));
        fn = jit::compile_vu0(g_vu0_code, pc);
        if (fn) {
            if (g_vu0_programs.size() > 512) g_vu0_programs.clear();
            g_vu0_programs.emplace(key, fn);
        }
    }
#if defined(PS2_VU_NATIVE_ONLY)
    if (!fn) {
        std::fprintf(stderr, "[vu0] native compile failed for entry %04X\n", pc);
        std::abort();
    }
#endif
    e.function = fn;
    return fn;
}

void enable_vu0_fpcr() {
    // The direct VU arithmetic helpers rely on FPCR.FZ (as in the VU1 worker
    // thread); VU0 microcode runs on the calling thread, so enable it here.
    static thread_local bool done = [] {
#if defined(__aarch64__)
        std::uint64_t fpcr;
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        fpcr |= 1ull << 24;
        asm volatile("msr fpcr, %0" :: "r"(fpcr));
        asm volatile("isb" ::: "memory");
#endif
        return true;
    }();
    (void)done;
}

#ifdef PS2_VU_NATIVE_ONLY
void run(int n, std::uint32_t address) {
    if (n == 1) {
        interpret(1, address);
        return;
    }
    const ProgramFn fn = lookup_vu0(address);
    if (!fn) {
        std::fprintf(stderr, "[vu0] no native program for entry %04X\n", address & 4095u);
        std::abort();
    }
    enable_vu0_fpcr();
    set_current_entry0(address & 4095u);
    fn(g_cpu.vu0, g_vu0_mem);
}
#else
void run(int n, std::uint32_t address) {
    static const bool exact = std::getenv("PS2_VU_EXACT") != nullptr;
    if (n == 1 && !exact) {
        interpret(n, address);
        return;
    }
    if (n == 0 && !exact) {
        if (const ProgramFn fn = lookup_vu0(address)) {
            enable_vu0_fpcr();
            set_current_entry0(address & 4095u);
            fn(g_cpu.vu0, g_vu0_mem);
            return;
        }
    }
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    BranchView view;
    for (std::uint32_t steps = 0; steps < 1'000'000; ++steps) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        ++pipe.t;
        read_q(u, pipe, r, current, hi);
        UpperOut out = upper(r, hi);
        bool branch = false;
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, !(hi & 0x80000000u));
        commit(r, out);
        if (out.target >= 0 && out.flags) pipe.set_mac(r.mac, r.status);
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
}
#endif


}

namespace ps2::vu {

void note_vif_w(std::uint32_t addr, bool bit) { g_pending_w[addr & 0x3FFu].push_back(bit ? 1 : 0); }

void print_batch_w() {
    if (!std::getenv("PS2_TRI_SEQ")) return;
    std::fprintf(stderr, "[vuw] entry %04X streams %zu\n", g_batch.entry, g_batch_w.size());
    for (const auto &kv : g_batch_w) {
        std::fprintf(stderr, "[vuw]   addr %03X n %zu w15:", kv.first, kv.second.size());
        for (std::uint8_t b : kv.second) std::fputc(b ? '1' : '0', stderr);
        std::fputc('\n', stderr);
    }
}

std::uint64_t current_key() { return g_entries[(current_entry() & 16383u) >> 3].key; }
std::uint32_t last_kick() { return g_last_kick; }
std::uint64_t last_kick_key() { return g_last_kick_key; }
std::uint32_t last_kick_entry() { return g_last_kick_entry; }

std::uint32_t vu1_top() { return g_top; }

namespace {
constexpr int kKickRing = 1024;
std::uint8_t g_kick_mem[kKickRing][16384];
std::uint32_t g_kick_tops[kKickRing];
std::uint32_t g_kick_addr[kKickRing];
std::uint32_t g_kick_entry[kKickRing];
std::atomic<std::uint32_t> g_kick_packets{0};
std::atomic<std::uint32_t> g_render_packets{0};
std::uint32_t g_render_seq = 0;
}

std::uint32_t note_kick_snapshot(const std::uint8_t *mem, std::uint32_t tops,
                        std::uint32_t addr, std::uint32_t entry) {
    const std::uint32_t seq = g_kick_packets.load(std::memory_order_relaxed);
    const std::uint32_t i = seq & (kKickRing - 1);
    g_kick_tops[i] = tops;
    g_kick_addr[i] = addr;
    g_kick_entry[i] = entry;
    if (entry == 0x0028u) std::memcpy(g_kick_mem[i], mem, 16384);
    g_kick_packets.store(seq + 1, std::memory_order_release);
    return seq;
}

std::uint32_t begin_packet() {
    static const bool needed = std::getenv("PS2_DRAW_VU1") != nullptr;
    if (needed) g_render_seq = g_render_packets.fetch_add(1);
    return g_render_seq;
}
std::uint32_t packet_seq() { return g_render_seq; }

bool kick_meta(std::uint32_t seq, std::uint32_t &tops, std::uint32_t &addr, std::uint32_t &entry) {
    const std::uint32_t i = seq & (kKickRing - 1);
    tops = g_kick_tops[i];
    addr = g_kick_addr[i];
    entry = g_kick_entry[i];
    return entry != 0;
}

bool kick_snapshot(std::uint32_t seq, std::uint8_t *out, std::uint32_t &tops,
                   std::uint32_t &addr, std::uint32_t &entry) {
    const std::uint32_t i = seq & (kKickRing - 1);
    tops = g_kick_tops[i];
    addr = g_kick_addr[i];
    entry = g_kick_entry[i];
    if (entry != 0x0028u) return false;
    std::memcpy(out, g_kick_mem[i], 16384);
    return true;
}

void dump_vu1_regs(const char *path) {
    if (std::FILE *f = std::fopen(path, "wb")) {
        std::fwrite(&g_vu1, 1, sizeof(g_vu1), f);
        std::fclose(f);
    }
}

void note_vif_words(std::uint32_t words, std::uint32_t cmd) {
    g_vif_pending_words += words;
    static const char *const benv = std::getenv("PS2_VU_BATCH_LOG");
    static const std::uint64_t bat = benv ? std::strtoull(benv, nullptr, 0) : ~0ull;
    if (benv && ps2::frame_count() == bat) {
        static std::uint64_t shown = 0;
        if (shown < 300) {
            ++shown;
            std::fprintf(stderr, "[vifin] words %u cmd %08X vn %u vl %u num %u addr %03X\n",
                         words, cmd, (cmd >> 26) & 3u, (cmd >> 24) & 3u, (cmd >> 16) & 0xFFu, cmd & 0x3FFu);
        }
    }
}

}

namespace ps2 {

void vcallms(Cpu &, std::uint32_t address) { vu::run(0, address); }

}

__attribute__((weak)) void register_generated_vu() {}

namespace ps2::vu {

void snapshot(std::vector<std::uint8_t> &out) {
    ps2::state::Writer w;
    state(w);
    out.swap(w.out);
}

bool restore(const std::vector<std::uint8_t> &in) {
    ps2::state::Reader r(in.data(), in.size());
    state(r);
    return true;
}

void state(ps2::state::Stream &s) {
    s.tag("vu");
    s.pod(g_vu1);
    s.pod(g_top);
    s.pod(g_itop);
    s.bytes(g_vu0_code, sizeof g_vu0_code);
    s.bytes(g_vu0_mem, sizeof g_vu0_mem);
    s.bytes(g_vu1_code, sizeof g_vu1_code);
    s.bytes(g_vu1_mem, kVu1MemBytes);
    if (s.loading()) {
        code_changed(0);
        code_changed(1);
    }
}

}
