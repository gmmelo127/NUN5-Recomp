#include "ps2/vu_ops.hpp"
#include "vu_extract.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <unordered_map>
#include <iterator>

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kMask = 16383u;
constexpr int kAcc = 32;

// Per-function generator configuration: VU1 uses the 16 KB code space and
// 1024-qword data memory; VU0 uses 4 KB code and 256 qwords.
std::uint32_t g_mask = kMask;
int g_unit = 1;

struct Program {
    std::uint64_t key;
    std::uint32_t entry;
    std::vector<std::uint8_t> code;
    std::uint32_t mask = kMask;
    int unit = 1;
};

std::uint32_t word(const std::vector<std::uint8_t> &code, std::uint32_t at) {
    std::uint32_t v;
    std::memcpy(&v, code.data() + (at & g_mask), 4);
    return v;
}

std::string label(std::uint32_t pc) { return std::format("L_{:04X}", pc); }

const char *const kLane = "xyzw";

bool lane(unsigned dest, int i) { return dest & (8u >> i); }

struct Upper {
    std::string pre, post;
    bool sets_flags = false;
    int target = -1;
    unsigned mask = 0;
    bool normalized = false;
    std::vector<int> shadow_reads;
};

std::string vf(unsigned i, int lane_index) {
    if (!i) return lane_index == 3 ? "0x3F800000u" : "0u";
    return std::format("r.vf[{}].w[{}]", i, lane_index);
}

std::string vreg(unsigned i) { return i ? std::format("vload(r.vf[{}])", i) : "v4u{0u, 0u, 0u, 0x3F800000u}"; }

std::string shadow(int reg) { return reg == kAcc ? "nacc" : std::format("n{}", reg); }
std::string raw(int reg) { return reg == kAcc ? "r.acc" : std::format("r.vf[{}]", reg); }

std::string lane_mask(unsigned d) {
    std::string mask = "v4u{";
    for (int i = 0; i < 4; ++i) mask += std::string(i ? ", " : "") + (lane(d, i) ? "0xFFFFFFFFu" : "0u");
    return mask + "}";
}

Upper upper(std::uint32_t hi, bool flags_live) {
    Upper u;
    const unsigned dest = (hi >> 21) & 15u, ft = (hi >> 16) & 31u, fs = (hi >> 11) & 31u, fd = (hi >> 6) & 31u, bc = hi & 3u;
    const unsigned funct = hi & 63u;
    enum Kind { Nop, Add, Sub, Madd, Msub, Max, Min, Mul, Abs, Ftoi, Itof, Clip, Opmula, Opmsub } kind = Nop;
    enum Src { Vec, Bc, Q, I } src = Vec;
    int target = -1;
    bool flags = false;
    int frac = 0;
    static const int kFrac[4] = {0, 4, 12, 15};
    const auto set = [&](Kind k, Src s, int t, bool f) {
        kind = k;
        src = s;
        target = t;
        flags = f;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(Add, Bc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(Sub, Bc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(Madd, Bc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(Msub, Bc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(Max, Bc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(Min, Bc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(Mul, Bc, fd, true); break;
        case 0x1C: set(Mul, Q, fd, true); break;
        case 0x1D: set(Max, I, fd, false); break;
        case 0x1E: set(Mul, I, fd, true); break;
        case 0x1F: set(Min, I, fd, false); break;
        case 0x20: set(Add, Q, fd, true); break;
        case 0x21: set(Madd, Q, fd, true); break;
        case 0x22: set(Add, I, fd, true); break;
        case 0x23: set(Madd, I, fd, true); break;
        case 0x24: set(Sub, Q, fd, true); break;
        case 0x25: set(Msub, Q, fd, true); break;
        case 0x26: set(Sub, I, fd, true); break;
        case 0x27: set(Msub, I, fd, true); break;
        case 0x28: set(Add, Vec, fd, true); break;
        case 0x29: set(Madd, Vec, fd, true); break;
        case 0x2A: set(Mul, Vec, fd, true); break;
        case 0x2B: set(Max, Vec, fd, false); break;
        case 0x2C: set(Sub, Vec, fd, true); break;
        case 0x2D: set(Msub, Vec, fd, true); break;
        case 0x2E: set(Opmsub, Vec, fd, true); break;
        case 0x2F: set(Min, Vec, fd, false); break;
        default: break;
        }
    } else {
        const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
        switch (index) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(Add, Bc, kAcc, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(Sub, Bc, kAcc, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(Madd, Bc, kAcc, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(Msub, Bc, kAcc, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(Itof, Vec, static_cast<int>(ft), false); frac = kFrac[index & 3u]; break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(Ftoi, Vec, static_cast<int>(ft), false); frac = kFrac[index & 3u]; break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(Mul, Bc, kAcc, true); break;
        case 0x1C: set(Mul, Q, kAcc, true); break;
        case 0x1D: set(Abs, Vec, static_cast<int>(ft), false); break;
        case 0x1E: set(Mul, I, kAcc, true); break;
        case 0x1F: set(Clip, Vec, -1, false); break;
        case 0x20: set(Add, Q, kAcc, true); break;
        case 0x21: set(Madd, Q, kAcc, true); break;
        case 0x22: set(Add, I, kAcc, true); break;
        case 0x23: set(Madd, I, kAcc, true); break;
        case 0x24: set(Sub, Q, kAcc, true); break;
        case 0x25: set(Msub, Q, kAcc, true); break;
        case 0x26: set(Sub, I, kAcc, true); break;
        case 0x27: set(Msub, I, kAcc, true); break;
        case 0x28: set(Add, Vec, kAcc, true); break;
        case 0x29: set(Madd, Vec, kAcc, true); break;
        case 0x2A: set(Mul, Vec, kAcc, true); break;
        case 0x2C: set(Sub, Vec, kAcc, true); break;
        case 0x2D: set(Msub, Vec, kAcc, true); break;
        case 0x2E: set(Opmula, Vec, kAcc, true); break;
        default: break;
        }
    }
    if (kind == Nop) return u;
    if (kind == Clip) {
        u.pre = std::format("const std::uint32_t uclip = clip_value(r, r.vf[{}], r.vf[{}].w[3]); ", fs, ft);
        u.post = "r.clip = uclip; fl.set_clip(uclip, fl.t); ";
        return u;
    }
    unsigned d = dest;
    if (kind == Opmula || kind == Opmsub) d = 0xE;
    // An instruction that writes MAC flags still advances the flag pipeline even
    // when its result is discarded or none of its lanes are written: the MAC
    // register is set (to zero for an empty destination mask) and the delayed
    // FCAND/FSAND reads depend on every write, not just the live ones.
    if (!(flags && flags_live) && (d == 0 || target == 0)) return u;
    if (d == 0 && target != 0) {
        u.post = "flags(v4u{}, 0u, lmac, lstatus); fl.set_mac(lmac, lstatus); ";
        u.sets_flags = true;
        return u;
    }
    const auto b = [&](int i) -> std::string {
        switch (src) {
        case Vec: return vf(ft, i);
        case Bc: return vf(ft, static_cast<int>(bc));
        case Q: return "r.q";
        default: return "r.i";
        }
    };
    const std::string dst = target == kAcc ? "r.acc" : std::format("r.vf[{}]", target);
    const bool vector = kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub || kind == Max || kind == Min || kind == Abs || kind == Ftoi || kind == Itof;
    const bool arithmetic = kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub;
    if (target != 0) {
        u.target = target;
        u.mask = d;
        u.normalized = vector && arithmetic;
    }
    if (arithmetic) {
        const auto operand = [&](unsigned reg) -> std::string {
            if (!reg) return vreg(0);
            u.shadow_reads.push_back(static_cast<int>(reg));
            return shadow(static_cast<int>(reg));
        };
        std::string nb;
        switch (src) {
        case Vec: nb = operand(ft); break;
        case Bc:
            if (ft) u.shadow_reads.push_back(static_cast<int>(ft));
            nb = ft ? std::format("vsplat(n{}[{}])", ft, bc) : std::format("vsplat({})", vf(0, static_cast<int>(bc)));
            break;
        case Q: nb = "vfix(vsplat(r.q))"; break;
        default: nb = "vfix(vsplat(r.i))"; break;
        }
        const std::string ns = operand(fs);
        if (kind == Madd || kind == Msub) u.shadow_reads.push_back(kAcc);
        switch (kind) {
        case Add: u.pre += std::format("const v4u uv = vaddn({}, {}); ", ns, nb); break;
        case Sub: u.pre += std::format("const v4u uv = vsubn({}, {}); ", ns, nb); break;
        case Mul: u.pre += std::format("const v4u uv = vmuln({}, {}); ", ns, nb); break;
        case Madd: u.pre += std::format("const v4u uv = vmaddn(nacc, {}, {}); ", ns, nb); break;
        default: u.pre += std::format("const v4u uv = vmsubn(nacc, {}, {}); ", ns, nb); break;
        }
    }
    if (vector) {
        std::string vb;
        switch (src) {
        case Vec: vb = vreg(ft); break;
        case Bc: vb = std::format("vsplat({})", vf(ft, static_cast<int>(bc))); break;
        case Q: vb = "vsplat(r.q)"; break;
        default: vb = "vsplat(r.i)"; break;
        }
        const std::string vs = vreg(fs);
        std::string e;
        switch (kind) {
        case Max: e = std::format("vmax({}, {})", vs, vb); break;
        case Min: e = std::format("vmin({}, {})", vs, vb); break;
        case Abs: e = std::format("vabs({})", vs); break;
        case Ftoi: e = std::format("vftoi({}, {})", vs, frac); break;
        case Itof: e = std::format("vitof({}, {})", vs, frac); break;
        default: break;
        }
        if (!e.empty()) u.pre += std::format("const v4u uv = {}; ", e);
        if (target == 0) {
            u.post = std::format("flags(uv, {}u, lmac, lstatus); fl.set_mac(lmac, lstatus); ", d);
            u.sets_flags = true;
            return u;
        }
        if (d == 0xF) u.post += std::format("vstore({}, uv); ", dst);
        else u.post += std::format("vstore({0}, vsel(vload({0}), uv, {1})); ", dst, lane_mask(d));
        u.sets_flags = flags;
        if (flags && flags_live) u.post += std::format("flags(uv, {}u, lmac, lstatus); fl.set_mac(lmac, lstatus); ", d);
        return u;
    }
    for (int i = 0; i < 4; ++i) {
        if (!lane(d, i)) continue;
        std::string e;
        switch (kind) {
        case Add: e = std::format("add({}, {})", vf(fs, i), b(i)); break;
        case Sub: e = std::format("sub({}, {})", vf(fs, i), b(i)); break;
        case Mul: e = std::format("mul({}, {})", vf(fs, i), b(i)); break;
        case Madd: e = std::format("madd(r.acc.w[{}], {}, {})", i, vf(fs, i), b(i)); break;
        case Msub: e = std::format("msub(r.acc.w[{}], {}, {})", i, vf(fs, i), b(i)); break;
        case Max: e = std::format("max({}, {})", vf(fs, i), b(i)); break;
        case Min: e = std::format("min({}, {})", vf(fs, i), b(i)); break;
        case Abs: e = std::format("({} & 0x7FFFFFFFu)", vf(fs, i)); break;
        case Ftoi: e = std::format("fp::to_fixed({}, {})", vf(fs, i), frac); break;
        case Itof: e = std::format("fp::from_fixed(r.vf[{}].sw[{}], {})", fs, i, frac); break;
        case Opmula: {
            static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
            e = std::format("mul({}, {})", vf(fs, a[i]), vf(ft, c[i]));
            break;
        }
        case Opmsub: {
            static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
            e = std::format("msub(r.acc.w[{}], {}, {})", i, vf(fs, a[i]), vf(ft, c[i]));
            break;
        }
        default: break;
        }
        u.pre += std::format("const std::uint32_t u{} = {}; ", kLane[i], e);
    }
    if (target == 0) {
        u.post = "{ Reg128 uf{}; ";
        for (int i = 0; i < 4; ++i)
            if (lane(d, i)) u.post += std::format("uf.w[{}] = u{}; ", i, kLane[i]);
        u.post += std::format("flags(vload(uf), {}u, lmac, lstatus); fl.set_mac(lmac, lstatus); }} ", d);
        u.sets_flags = true;
        return u;
    }
    for (int i = 0; i < 4; ++i)
        if (lane(d, i)) u.post += std::format("{}.w[{}] = u{}; ", dst, i, kLane[i]);
    u.sets_flags = flags;
    if (flags && flags_live) u.post += std::format("flags(vload({}), {}u, lmac, lstatus); fl.set_mac(lmac, lstatus); ", dst, d);
    return u;
}

std::string lanes_copy(unsigned dest, const std::string &to, const std::string &from_qword) {
    if (dest == 0xF) return std::format("std::memcpy(&{}, {}, 16); ", to, from_qword);
    std::string s;
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) s += std::format("std::memcpy(&{}.w[{}], {} + {}, 4); ", to, i, from_qword, i * 4);
    return s;
}

std::string lanes_store(unsigned dest, const std::string &qword_expr, const std::string &from) {
    if (dest == 0xF) return std::format("std::memcpy({}, &{}, 16); ", qword_expr, from);
    std::string s;
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) s += std::format("std::memcpy({} + {}, &{}.w[{}], 4); ", qword_expr, i * 4, from, i);
    return s;
}

struct Lower {
    std::string code;
    int writes = -1;
    bool reads_flags = false, reads_status = false;
    bool branch = false, jump = false;
    std::uint32_t target = 0;
    bool supported = true;
};

Lower lower(std::uint32_t w, std::uint32_t pc) {
    Lower l;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const unsigned ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    std::string &c = l.code;
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: c = std::format("set_vi(r, {}, r.vi[{}] + r.vi[{}]); ", id, is, it); break;
            case 0x31: c = std::format("set_vi(r, {}, r.vi[{}] - r.vi[{}]); ", id, is, it); break;
            case 0x32: c = std::format("set_vi(r, {}, r.vi[{}] + {}u); ", it, is, static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: c = std::format("set_vi(r, {}, r.vi[{}] & r.vi[{}]); ", id, is, it); break;
            case 0x35: c = std::format("set_vi(r, {}, r.vi[{}] | r.vi[{}]); ", id, is, it); break;
            default: l.supported = false; break;
            }
            return l;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = r.vf[{}].w[{}]; ", ft, i, fs, i);
            break;
        case 0x31:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) {
                c = std::format("{{ const Reg128 m = r.vf[{}]; ", fs);
                for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = m.w[{}]; ", ft, i, (i + 1) & 3);
                c += "} ";
            }
            break;
        case 0x34:
            if (ft) l.writes = static_cast<int>(ft);
            c = std::format("{{ const std::uint8_t *q = qword(mem, r.vi[{}]); ", is);
            if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
            c += std::format("set_vi(r, {}, r.vi[{}] + 1u); }} ", is, is);
            break;
        case 0x35:
            c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}]); ", it) + lanes_store(dest, "q", std::format("r.vf[{}]", fs)) +
                std::format("set_vi(r, {}, r.vi[{}] + 1u); }} ", it, it);
            break;
        case 0x36:
            if (ft) l.writes = static_cast<int>(ft);
            c = std::format("{{ set_vi(r, {}, r.vi[{}] - 1u); const std::uint8_t *q = qword(mem, r.vi[{}]); ", is, is, is);
            if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
            c += "} ";
            break;
        case 0x37:
            c = std::format("{{ set_vi(r, {}, r.vi[{}] - 1u); std::uint8_t *q = store_at(r.vi[{}]); ", it, it, it) +
                lanes_store(dest, "q", std::format("r.vf[{}]", fs)) + "} ";
            break;
        case 0x38: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::div(r, r.vf[{}].w[{}], r.vf[{}].w[{}]); fl.end_q(r, qb, 7u); }} ", fs, fsf, ft, ftf); break;
        case 0x39: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::sqrt(r, r.vf[{}].w[{}]); fl.end_q(r, qb, 7u); }} ", ft, ftf); break;
        case 0x3A: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::rsqrt(r, r.vf[{}].w[{}], r.vf[{}].w[{}]); fl.end_q(r, qb, 13u); }} ", fs, fsf, ft, ftf); break;
        case 0x3B: c = "fl.flush_q(r); "; break;
        case 0x3C: c = std::format("set_vi(r, {}, r.vf[{}].w[{}]); ", it, fs, fsf); break;
        case 0x3D:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) {
                c = std::format("{{ const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[{}]))); ", is);
                for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = v; ", ft, i);
                c += "} ";
            }
            break;
        case 0x3E:
            for (int i = 0; i < 4; ++i)
                if (lane(dest, i)) {
                    c = std::format("{{ std::uint16_t v; std::memcpy(&v, qword(mem, r.vi[{}]) + {}, 2); set_vi(r, {}, v); }} ", is, i * 4, it);
                    break;
                }
            break;
        case 0x3F:
            c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}]); const std::uint32_t v = r.vi[{}]; ", is, it);
            for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("std::memcpy(q + {}, &v, 4); ", i * 4);
            c += "} ";
            break;
        case 0x40:
            if (ft) l.writes = static_cast<int>(ft);
            c = "r.r = vu::rand_next(r.r); ";
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = r.r | fp::kOne; ", ft, i);
            break;
        case 0x41:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = (r.r & 0x7FFFFFu) | fp::kOne; ", ft, i);
            break;
        case 0x42: c = std::format("r.r = r.vf[{}].w[{}] & 0x7FFFFFu; ", fs, fsf); break;
        case 0x43: c = std::format("r.r = (r.r ^ r.vf[{}].w[{}]) & 0x7FFFFFu; ", fs, fsf); break;
        case 0x64:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = r.p; ", ft, i); break;
        case 0x68: c = std::format("set_vi(r, {}, vu::top()); ", it); break;
        case 0x69: c = std::format("set_vi(r, {}, vu::itop()); ", it); break;
        case 0x6C: c = std::format("vu::kick({}, r.vi[{}], fl.t); ", g_unit, is); break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E:
            c = std::format("efu(r, {}u, {}u, {}u); ", index, fs, fsf);
            break;
        case 0x7B: break;
        default: l.supported = false; break;
        }
        return l;
    }
    const std::uint32_t imm15 = ((w >> 10) & 0x7800u) | (w & 0x7FFu);
    const std::uint32_t imm12 = ((w >> 10) & 0x800u) | (w & 0x7FFu);
    const std::uint32_t target = (pc + 8u + static_cast<std::uint32_t>(imm11) * 8u) & g_mask;
    switch (w >> 25) {
    case 0x00:
        if (ft) l.writes = static_cast<int>(ft);
        c = std::format("{{ const std::uint8_t *q = qword(mem, r.vi[{}] + {}u); ", is, static_cast<std::uint32_t>(imm11));
        if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
        c += "} ";
        break;
    case 0x01:
        c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}] + {}u); ", it, static_cast<std::uint32_t>(imm11)) + lanes_store(dest, "q", std::format("r.vf[{}]", fs)) + "} ";
        break;
    case 0x04:
        for (int i = 0; i < 4; ++i)
            if (lane(dest, i)) {
                c = std::format("{{ std::uint16_t v; std::memcpy(&v, qword(mem, r.vi[{}] + {}u) + {}, 2); set_vi(r, {}, v); }} ", is, static_cast<std::uint32_t>(imm11), i * 4, it);
                break;
            }
        break;
    case 0x05:
        c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}] + {}u); const std::uint32_t v = r.vi[{}]; ", is, static_cast<std::uint32_t>(imm11), it);
        for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("std::memcpy(q + {}, &v, 4); ", i * 4);
        c += "} ";
        break;
    case 0x08: c = std::format("set_vi(r, {}, r.vi[{}] + {}u); ", it, is, imm15); break;
    case 0x09: c = std::format("set_vi(r, {}, r.vi[{}] - {}u); ", it, is, imm15); break;
    case 0x10: c = std::format("set_vi(r, 1, (fl.clip() & 0xFFFFFFu) == {}u ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x11: c = std::format("r.clip = {}u; fl.set_clip(r.clip, fl.t - 4u); ", w & 0xFFFFFFu); break;
    case 0x12: c = std::format("set_vi(r, 1, (fl.clip() & {}u) ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x13: c = std::format("set_vi(r, 1, ((fl.clip() | {}u) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x14: c = std::format("set_vi(r, {}, (fl.status() & 0xFFFu) == {}u ? 1u : 0u); ", it, imm12); l.reads_flags = l.reads_status = true; break;
    case 0x15: c = std::format("r.status = (fl.status() & 0x3Fu) | ({}u & 0xFC0u); fl.force_mac(r.mac, r.status); ", imm12); l.reads_flags = l.reads_status = true; break;
    case 0x16: c = std::format("set_vi(r, {}, fl.status() & {}u); ", it, imm12); l.reads_flags = l.reads_status = true; break;
    case 0x17: c = std::format("set_vi(r, {}, ((fl.status() | {}u) & 0xFFFu) == 0xFFFu ? 1u : 0u); ", it, imm12); l.reads_flags = l.reads_status = true; break;
    case 0x18: c = std::format("set_vi(r, {}, (fl.mac() & 0xFFFFu) == r.vi[{}] ? 1u : 0u); ", it, is); l.reads_flags = true; break;
    case 0x1A: c = std::format("set_vi(r, {}, fl.mac() & r.vi[{}]); ", it, is); l.reads_flags = true; break;
    case 0x1B: c = std::format("set_vi(r, {}, ((fl.mac() | r.vi[{}]) & 0xFFFFu) == 0xFFFFu ? 1u : 0u); ", it, is); l.reads_flags = true; break;
    case 0x1C: c = std::format("set_vi(r, {}, fl.clip() & 0xFFFu); ", it); break;
    case 0x20: c = "pend = true; "; l.branch = true; l.target = target; break;
    case 0x21: c = std::format("set_vi(r, {}, {}u); pend = true; ", it, (pc + 16u) / 8u); l.branch = true; l.target = target; break;
    case 0x24: c = std::format("jpc = (static_cast<std::uint32_t>(r.vi[{}]) * 8u) & {}u; pendj = true; ", is, g_mask); l.jump = true; break;
    case 0x25: c = std::format("jpc = (static_cast<std::uint32_t>(r.vi[{}]) * 8u) & {}u; set_vi(r, {}, {}u); pendj = true; ", is, g_mask, it, (pc + 16u) / 8u); l.jump = true; break;
    case 0x28: c = std::format("pend = r.vi[{}] == r.vi[{}]; ", is, it); l.branch = true; l.target = target; break;
    case 0x29: c = std::format("pend = r.vi[{}] != r.vi[{}]; ", is, it); l.branch = true; l.target = target; break;
    case 0x2C: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) < 0; ", is); l.branch = true; l.target = target; break;
    case 0x2D: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) > 0; ", is); l.branch = true; l.target = target; break;
    case 0x2E: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) <= 0; ", is); l.branch = true; l.target = target; break;
    case 0x2F: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) >= 0; ", is); l.branch = true; l.target = target; break;
    default: l.supported = false; break;
    }
    return l;
}

void replace_all(std::string &s, const std::string &from, const std::string &to) {
    for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
}

std::string local_vi(std::string o) {
    std::string declare, sync;
    replace_all(o, "set_vi(r, 0, ", "drop_vi(");
    replace_all(o, "r.vi[0]", "0u");
    for (int n = 1; n < 16; ++n) {
        const std::string set = std::format("set_vi(r, {}, ", n), get = std::format("r.vi[{}]", n);
        const bool written = o.find(set) != std::string::npos;
        if (!written && o.find(get) == std::string::npos) continue;
        replace_all(o, set, std::format("set_vi(i{}, ", n));
        replace_all(o, get, std::format("i{}", n));
        declare += std::format("    std::uint16_t i{} = r.vi[{}];\n", n, n);
        if (written) sync += std::format("r.vi[{}] = i{}; ", n, n);
    }
    std::size_t body = o.find("    goto L_");
    if (body == std::string::npos) body = o.find("    switch (ps2::vu::");
    if (body != std::string::npos) o.insert(body, declare);
    if (!sync.empty()) {
        replace_all(o, "vu::interpret(", sync + "vu::interpret(");
        replace_all(o, "r.tpc = ", sync + "r.tpc = ");
    }
    return o;
}

// The integer register a lower instruction's code writes, or -1.
int vi_written(const std::string &code) {
    const std::size_t at = code.find("set_vi(r, ");
    if (at == std::string::npos) return -1;
    return std::atoi(code.c_str() + at + 10);
}

std::string generate(const Program &p, std::string &name,
                     const std::vector<std::uint32_t> *pcs_override = nullptr,
                     bool universal = false) {
    g_mask = p.mask;
    g_unit = p.unit;
    std::vector<std::uint32_t> pcs;
    if (pcs_override) pcs = *pcs_override;
    else pcs = ps2::vu::reachable(p.code.data(), g_mask, p.entry);
    std::set<std::uint32_t> in(pcs.begin(), pcs.end());
    std::map<std::uint32_t, Lower> lowers;
    bool any_q = false;
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        Lower l;
        if (!(hi & 0x80000000u)) l = lower(lo, pc);
        for (const std::uint32_t latency : {7u, 13u})
            replace_all(l.code, std::format("fl.end_q(r, qb, {}u)", latency), std::format("fl.end_q(r, qb, {}u)", ps2::vu::q_delay(p.code.data(), g_mask, pc, latency)));
        any_q = any_q || l.code.find("fl.end_q(") != std::string::npos;
        lowers[pc] = l;
    }
    const auto successors = [&](std::uint32_t pc) {
        std::vector<std::int64_t> s{static_cast<std::int64_t>((pc + 8u) & g_mask)};
        const std::uint32_t prev = (pc - 8u) & g_mask;
        if (in.count(prev)) {
            const Lower &pl = lowers[prev];
            const std::uint32_t phi = word(p.code, prev + 4);
            if (pl.branch) s.push_back(pl.target);
            if (pl.jump || (phi & 0x40000000u)) s.push_back(-1);
        }
        return s;
    };
    std::map<std::uint32_t, int> def;
    std::map<std::uint32_t, std::vector<std::uint32_t>> preds;
    std::set<std::uint32_t> targets;
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        def[pc] = (hi & 0x80000000u) || ps2::vu::branch_delay_exempt(lo) ? -1 : vi_written(lowers[pc].code);
        if (lowers[pc].branch) targets.insert(lowers[pc].target & g_mask);
        for (std::int64_t s : successors(pc))
            if (s >= 0 && in.count(static_cast<std::uint32_t>(s))) preds[static_cast<std::uint32_t>(s)].push_back(pc);
    }
    std::map<std::uint32_t, int> delay;
    std::set<std::uint32_t> keep_bk, set_bi;
    for (std::uint32_t pc : pcs) {
        if (!lowers[pc].branch) continue;
        const std::uint32_t lo = word(p.code, pc), op = lo >> 25, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
        std::uint32_t reads = 0;
        if (op == 0x28 || op == 0x29) reads = (1u << is) | (1u << it);
        else if (op >= 0x2C && op <= 0x2F) reads = 1u << is;
        reads &= ~1u;
        bool hit = false;
        for (std::uint32_t q : preds[pc]) hit = hit || (def[q] > 0 && ((reads >> def[q]) & 1u));
        if (!hit) continue;
        const bool dynamic = universal || pc == (p.entry & g_mask) || targets.count(pc) || !in.count((pc - 8u) & g_mask);
        delay[pc] = dynamic ? 2 : 1;
        for (std::uint32_t q : preds[pc]) {
            if (def[q] > 0) keep_bk.insert(q);
            if (dynamic) set_bi.insert(q);
        }
    }
    std::set<int> shadowed;
    for (std::uint32_t pc : pcs)
        for (int reg : upper(word(p.code, pc + 4), true).shadow_reads) shadowed.insert(reg);
    name = std::format("vu{}_{:016X}", p.unit, p.key);
    std::string o = std::format("void {}(Vu0Regs &r, std::uint8_t *mem) {{\n    FlagPipe fl;\n    fl.start(r);\n    std::uint32_t lmac = r.mac, lstatus = r.status;\n    bool pend = false, pendj = false, ending = false;\n    std::uint32_t jpc = 0;\n    (void)pend;\n    (void)pendj;\n    (void)ending;\n    (void)jpc;\n",
                                name);
    if (!delay.empty()) o += "    std::uint16_t bk = 0, next_bk = 0;\n    unsigned bi = 0;\n    (void)bk;\n    (void)next_bk;\n    (void)bi;\n";
    for (int reg : shadowed) o += std::format("    v4u {} = vfix(vload({}));\n", shadow(reg), raw(reg));
    if (universal) {
        const char *entry_fn = p.unit ? "current_entry" : "current_entry0";
        o += std::format("    switch (ps2::vu::{}() & {}u) {{\n", entry_fn, g_mask);
        for (std::uint32_t pc : pcs)
            o += std::format("    case {}u: goto {};\n", pc, label(pc));
        o += std::format("    default: vu::interpret({}u, ps2::vu::{}() & {}u); return;\n    }}\n",
                         p.unit, entry_fn, g_mask);
    } else {
        o += std::format("    goto {};\n", label(p.entry & g_mask));
    }
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        // MAC flags are architectural state that survives between
        // microprograms: a program may read the flags left by the one before
        // it (the shadow program's first FCAND does exactly that). Emit the
        // flag write for every flag-setting instruction so the pipeline and
        // the carried MAC/status always match the hardware.
        const Upper u = upper(hi, true);
        const Lower &l = lowers[pc];
        std::string body;
        if (keep_bk.count(pc)) body += std::format("next_bk = r.vi[{}]; ", def[pc]);
        body += u.pre;
        std::string lcode = l.code;
        if (const auto d = delay.find(pc); d != delay.end()) {
            for (int reg = 1; reg < 16; ++reg) {
                if (d->second == 2) replace_all(lcode, std::format("r.vi[{}]", reg), std::format("(bi == {} ? bk : r.vi[{}])", reg, reg));
                else if (reg == def[(pc - 8u) & g_mask]) replace_all(lcode, std::format("r.vi[{}]", reg), "bk");
            }
        }
        if (hi & 0x80000000u) body += std::format("r.i = {}u; ", lo);
        else if (!l.supported) body += std::format("r.mac = lmac; r.status = lstatus; vu::interpret(1, {}u); return; ", pc);
        else {
            replace_all(lcode, "r.status", "lstatus");
            replace_all(lcode, "r.mac", "lmac");
            body += lcode;
        }
        if (keep_bk.count(pc)) body += "bk = next_bk; ";
        if (set_bi.count(pc)) body += std::format("bi = {}u; ", std::max(def[pc], 0));
        body += u.post;
        o += std::format("{}: {{ ++fl.t; ", label(pc));
        if (any_q && ps2::vu::reads_q(hi)) {
            const ps2::vu::QRead kind = ps2::vu::q_read_kind(p.code.data(), g_mask, pc);
            if (kind == ps2::vu::kQNew) o += "fl.flush_q(r); ";
            else if (kind == ps2::vu::kQDynamic) o += "fl.sync_q(r); ";
        }
        o += body;
        const int lower_write = (hi & 0x80000000u) || !l.supported ? -1 : l.writes;
        if (lower_write >= 0 && shadowed.count(lower_write)) o += std::format("{} = vfix(vload({})); ", shadow(lower_write), raw(lower_write));
        if (u.target >= 0 && u.target != lower_write && shadowed.count(u.target)) {
            if (!u.normalized) o += std::format("{} = vfix(vload({})); ", shadow(u.target), raw(u.target));
            else if (u.mask == 0xF) o += std::format("{} = uv; ", shadow(u.target));
            else o += std::format("{0} = vsel({0}, uv, {1}); ", shadow(u.target), lane_mask(u.mask));
        }
        if (hi & 0x40000000u) o += "ending = true; ";
        o += "}\n";
        const std::uint32_t prev = (pc - 8u) & g_mask;
        if (in.count(prev)) {
            const Lower &pl = lowers[prev];
            const std::uint32_t phi = word(p.code, prev + 4);
            if (phi & 0x40000000u) {
                const std::string after = std::format("{}u", (pc + 8u) & g_mask);
                const std::string tpc = pl.branch ? std::format("pend ? {}u : {}", pl.target & g_mask, after) : pl.jump ? "pendj ? jpc : " + after : after;
                o += std::format("    if (ending) {{ r.mac = lmac; r.status = lstatus; r.tpc = {}; return; }}\n", tpc);
            }
            if (pl.branch) o += std::format("    if (pend) {{ pend = false; goto {}; }}\n", label(pl.target));
            if (pl.jump) o += "    if (pendj) { pendj = false; goto dispatch; }\n";
        }
        const std::uint32_t next = (pc + 8u) & g_mask;
        if (!in.count(next)) o += std::format("    r.mac = lmac; r.status = lstatus; vu::interpret(1, {}u);\n    return;\n", next);
    }
    o += "dispatch:\n    r.mac = lmac; r.status = lstatus; vu::interpret(1, jpc);\n    return;\n}\n\n";
    if (p.unit == 0) {
        replace_all(o, "store_at(", "qword(mem, ");
        replace_all(o, "qword(mem,", "qword0(mem,");
        replace_all(o, "vu::interpret(1,", "vu::interpret(0,");
    } else {
        replace_all(o, "store_at(", "store_qword(mem, fl.t, ");
    }
    if (any_q) {
        replace_all(o, "vu::interpret(", "fl.flush_q(r); vu::interpret(");
        replace_all(o, "r.tpc = ", "fl.flush_q(r); r.tpc = ");
    }
    g_mask = kMask;
    g_unit = 1;
    return local_vi(o);
}

}

// ---------------------------------------------------------------------------
// VU1 manifest: static recovery of microprograms from the game ELF.
//
// Each recorded program is split into groups of reachable instructions that sit
// contiguously in the ELF. The manifest stores, per group, the VU address, the
// length, the ELF file offset and two hashes. No game bytes are stored: the
// installer copies each group from the user's own ELF and verifies the program
// key before compiling.
// ---------------------------------------------------------------------------
std::uint64_t fnv64(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

struct Group {
    std::uint32_t addr;
    std::int32_t delta;   // elf_offset = delta + addr
    std::uint32_t len;
    std::uint64_t fp;     // hash of the first word at addr
    std::uint64_t hash;   // hash of the whole group
};

struct ManifestProgram {
    std::uint64_t key;
    std::uint32_t entry;
    std::vector<Group> groups;
};

std::vector<ManifestProgram> load_manifest(const fs::path &path) {
    std::vector<ManifestProgram> programs;
    std::ifstream f(path);
    if (!f) return programs;
    std::string line;
    while (std::getline(f, line)) {
        unsigned long long key = 0;
        unsigned entry = 0, count = 0;
        if (std::sscanf(line.c_str(), "%llx %x %u", &key, &entry, &count) != 3) continue;
        ManifestProgram p{key, entry, {}};
        for (unsigned i = 0; i < count && std::getline(f, line); ++i) {
            unsigned addr = 0, len = 0;
            int delta = 0;
            unsigned long long fp = 0, hash = 0;
            if (std::sscanf(line.c_str(), "%x %d %x %llx %llx", &addr, &delta, &len, &fp, &hash) != 5) break;
            p.groups.push_back(Group{addr, delta, len, fp, hash});
        }
        if (!p.groups.empty()) programs.push_back(std::move(p));
    }
    return programs;
}

int write_manifest(const fs::path &in_dir, const fs::path &elf_path, const fs::path &out_path) {
    std::ifstream ef(elf_path, std::ios::binary);
    std::vector<std::uint8_t> elf((std::istreambuf_iterator<char>(ef)), std::istreambuf_iterator<char>());
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> index;
    for (std::size_t o = 0; o + 8 <= elf.size(); o += 8)
        index[fnv64(elf.data() + o, 8)].push_back(static_cast<std::uint32_t>(o));
    std::ofstream out(out_path);
    int written = 0, incomplete = 0;
    for (const auto &e : fs::directory_iterator(in_dir)) {
        if (e.path().extension() != ".bin") continue;
        unsigned long long key = 0;
        unsigned entry = 0;
        if (std::sscanf(e.path().stem().string().c_str(), "%llx_%x", &key, &entry) != 2) continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::vector<std::uint8_t> code(kMask + 1);
        f.read(reinterpret_cast<char *>(code.data()), static_cast<std::streamsize>(code.size()));
        std::vector<std::uint32_t> pcs = ps2::vu::reachable(code.data(), kMask, entry);
        std::sort(pcs.begin(), pcs.end());
        pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
        std::vector<Group> groups;
        std::size_t i = 0;
        while (i < pcs.size()) {
            const std::uint32_t pc = pcs[i];
            const auto it = index.find(fnv64(code.data() + pc, 8));
            std::size_t best_end = i;
            long best_delta = 0;
            if (it != index.end()) {
                for (std::uint32_t o : it->second) {
                    std::size_t j = i;
                    while (j < pcs.size()) {
                        const long src = static_cast<long>(o) + (static_cast<long>(pcs[j]) - static_cast<long>(pc));
                        if (src < 0 || static_cast<std::size_t>(src) + 8 > elf.size()) break;
                        if (std::memcmp(elf.data() + src, code.data() + pcs[j], 8) != 0) break;
                        ++j;
                    }
                    if (j > best_end) { best_end = j; best_delta = static_cast<long>(o) - static_cast<long>(pc); }
                }
            }
            if (best_end == i) { ++incomplete; break; }
            const std::uint32_t len = pcs[best_end - 1] - pc + 8u;
            groups.push_back(Group{pc, static_cast<std::int32_t>(best_delta), len,
                                   fnv64(code.data() + pc, 8), fnv64(code.data() + pc, len)});
            i = best_end;
        }
        if (groups.empty()) continue;
        out << std::format("{:016X} {:04X} {}\n", key, entry, groups.size());
        for (const Group &g : groups)
            out << std::format("{:04X} {} {:X} {:016x} {:016x}\n", g.addr, g.delta, g.len, g.fp, g.hash);
        ++written;
    }
    std::fprintf(stderr, "[vumanifest] %d programs (%d with unmapped instructions) from %s\n", written, incomplete,
                 in_dir.string().c_str());
    return 0;
}

int scan_elf(const fs::path &elf_path, const fs::path &manifest, const fs::path &bin_dir) {
    std::ifstream ef(elf_path, std::ios::binary);
    std::vector<std::uint8_t> elf((std::istreambuf_iterator<char>(ef)), std::istreambuf_iterator<char>());
    if (elf.size() < 64) {
        std::fprintf(stderr, "[vuscan] cannot read %s\n", elf_path.string().c_str());
        return 1;
    }
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> index;
    for (std::size_t o = 0; o + 8 <= elf.size(); o += 8)
        index[fnv64(elf.data() + o, 8)].push_back(static_cast<std::uint32_t>(o));
    const auto programs = load_manifest(manifest);
    fs::create_directories(bin_dir);
    int found = 0;
    for (const ManifestProgram &p : programs) {
        std::vector<std::uint8_t> image(kMask + 1, 0);
        bool ok = true;
        for (const Group &g : p.groups) {
            long src = static_cast<long>(g.addr) + g.delta;
            bool copied = false;
            if (src >= 0 && static_cast<std::size_t>(src) + g.len <= elf.size() &&
                fnv64(elf.data() + src, g.len) == g.hash) {
                std::memcpy(image.data() + g.addr, elf.data() + src, g.len);
                copied = true;
            } else {
                const auto it = index.find(g.fp);
                if (it != index.end()) {
                    for (std::uint32_t o : it->second) {
                        if (static_cast<std::size_t>(o) + g.len > elf.size()) continue;
                        if (fnv64(elf.data() + o, g.len) != g.hash) continue;
                        std::memcpy(image.data() + g.addr, elf.data() + o, g.len);
                        copied = true;
                        break;
                    }
                }
            }
            if (!copied) { ok = false; break; }
        }
        if (ok) {
            const auto pcs = ps2::vu::reachable(image.data(), kMask, p.entry);
            if (ps2::vu::program_key(image.data(), pcs, p.entry) != p.key) ok = false;
        }
        if (ok) {
            char name[64];
            std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(p.key), p.entry);
            std::ofstream out(bin_dir / name, std::ios::binary);
            out.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
            ++found;
        } else {
            std::fprintf(stderr, "[vuscan] %016llX_%04X not found in the ELF\n",
                         static_cast<unsigned long long>(p.key), p.entry);
        }
    }
    std::fprintf(stderr, "[vuscan] %d/%zu VU1 programs recovered from %s\n", found, programs.size(),
                 elf_path.filename().string().c_str());
    return 0;
}

// Generate whole-image VU1/VU0 microprogram translations from the ELF alone.
// Each extracted image becomes one C++ function that dispatches its entry
// offset at run time (current_entry()/current_entry0()), and the table maps
// every reachable (image, entry) key to that function. This replaces the old
// dependency on recorded snapshots and a per-title manifest for the common
// case, while the snapshot modes below remain available as fallback.
int generate_from_elf(const fs::path &elf_path, const fs::path &out_dir) {
    const auto images = recomp::vu_extract::from_elf_file(elf_path.string());
    if (images.empty()) {
        std::fprintf(stderr, "[vuelf] no VU MPG cluster found in %s\n", elf_path.string().c_str());
        return 1;
    }
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (fs::is_directory(out_dir, ec)) {
        for (const auto &e : fs::directory_iterator(out_dir, ec)) {
            if (!e.is_regular_file()) continue;
            const std::string n = e.path().filename().string();
            if (n == "vu_auto_table.cpp" ||
                ((n.rfind("vu1_", 0) == 0 || n.rfind("vu0_", 0) == 0) && e.path().extension() == ".cpp"))
                fs::remove(e.path(), ec);
        }
    }
    std::map<std::uint64_t, std::string> keys[2];
    std::vector<std::string> all_names;
    std::size_t image_count[2] = {0, 0};
    for (int unit : {1, 0}) {
        const std::uint32_t mask = unit ? kMask : 4095u;
        const std::uint32_t limit = mask + 1u;
        std::vector<std::string> defs;
        for (std::size_t idx = 0; idx < images.size(); ++idx) {
            const auto &img = images[idx];
            bool fits = true;
            for (const auto &[a, b] : img.ranges) if (a >= limit || b > limit) fits = false;
            if (!fits) continue;
            std::vector<std::uint8_t> code(16384u, 0);
            std::vector<bool> valid(2048u, false);
            std::vector<std::uint32_t> pcs;
            for (const auto &b : img.blocks) {
                if (b.addr >= 16384u || b.addr + b.bytes.size() > 16384u) continue;
                std::memcpy(code.data() + b.addr, b.bytes.data(), b.bytes.size());
                const std::uint32_t end = std::min<std::uint32_t>(b.addr + static_cast<std::uint32_t>(b.bytes.size()), limit);
                for (std::uint32_t a = b.addr & ~7u; a + 8u <= end; a += 8u) {
                    if (!valid[a >> 3]) { valid[a >> 3] = true; pcs.push_back(a); }
                }
            }
            if (pcs.empty()) continue;
            std::sort(pcs.begin(), pcs.end());
            pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
            Program prog{static_cast<std::uint64_t>(idx + 1u), 0u, code, mask, unit};
            std::string name;
            defs.push_back(generate(prog, name, &pcs, true));
            all_names.push_back(name);
            for (std::uint32_t pc : pcs) {
                const std::vector<std::uint32_t> rp = ps2::vu::reachable(code.data(), mask, pc);
                bool covered = !rp.empty();
                for (std::uint32_t x : rp) {
                    if ((x & 7u) || x >= limit || !valid[x >> 3]) { covered = false; break; }
                }
                if (!covered) continue;
                const std::uint64_t key = ps2::vu::program_key(code.data(), rp, pc);
                keys[unit].emplace(key, name);
            }
            ++image_count[unit];
        }
        const std::size_t per_file = 4;
        for (std::size_t first = 0; first < defs.size(); first += per_file) {
            std::string text = "#include \"ps2/vu_ops.hpp\"\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\n";
            for (std::size_t i = first; i < std::min(defs.size(), first + per_file); ++i) text += defs[i];
            text += "}\n";
            std::ofstream(out_dir / std::format("vu{}_auto_{:03}.cpp", unit, first / per_file)) << text;
        }
    }
    std::string table = "#include \"ps2/vu_ops.hpp\"\n\nnamespace gen {\n";
    for (const auto &n : all_names) table += std::format("void {}(ps2::Vu0Regs &r, std::uint8_t *mem);\n", n);
    table += "\nconst ps2::vu::Program kVu1Programs[] = {\n";
    for (const auto &[key, fn] : keys[1]) table += std::format("    {{0x{:016X}ull, {}}},\n", key, fn);
    if (keys[1].empty()) table += "    {0, nullptr},\n";
    table += "};\n\nconst ps2::vu::Program kVu0Programs[] = {\n";
    for (const auto &[key, fn] : keys[0]) table += std::format("    {{0x{:016X}ull, {}}},\n", key, fn);
    if (keys[0].empty()) table += "    {0, nullptr},\n";
    table += "};\n\n}\n\nvoid register_generated_vu() {\n";
    table += std::format("    ps2::vu::register_programs(gen::kVu1Programs, {}u);\n", keys[1].size());
    table += std::format("    ps2::vu::register_vu0_programs(gen::kVu0Programs, {}u);\n", keys[0].size());
    table += "}\n";
    std::ofstream(out_dir / "vu_auto_table.cpp") << table;
    std::printf("%zu VU1 images (%zu keys), %zu VU0 images (%zu keys) extracted from %s\n",
                image_count[1], keys[1].size(), image_count[0], keys[0].size(), elf_path.string().c_str());
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 4 && std::strcmp(argv[1], "--elf") == 0) {
        try {
            return generate_from_elf(argv[2], argv[3]);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[vuelf] %s\n", e.what());
            return 1;
        }
    }
    if (argc >= 5 && std::strcmp(argv[1], "--scan") == 0)
        return scan_elf(argv[2], argv[3], argv[4]);
    if (argc >= 5 && std::strcmp(argv[1], "--manifest") == 0)
        return write_manifest(argv[2], argv[3], argv[4]);
    if (argc < 3) {
        std::fprintf(stderr, "usage: vurecomp --elf <elf> <out dir>\n");
        std::fprintf(stderr, "       vurecomp <recorded programs dir> <out dir>\n");
        std::fprintf(stderr, "       vurecomp --scan <elf> <manifest> <recorded programs dir>\n");
        std::fprintf(stderr, "       vurecomp --manifest <recorded programs dir> <elf> <manifest>\n");
        return 1;
    }
    const fs::path in_dir = argv[1], out_dir = argv[2];
    std::vector<Program> programs;
    for (const auto &e : fs::directory_iterator(in_dir)) {
        if (e.path().extension() != ".bin") continue;
        unsigned long long key = 0;
        unsigned entry = 0;
        if (std::sscanf(e.path().stem().string().c_str(), "%llx_%x", &key, &entry) != 2) continue;
        std::ifstream f(e.path(), std::ios::binary);
        Program p{key, entry, std::vector<std::uint8_t>(kMask + 1)};
        f.read(reinterpret_cast<char *>(p.code.data()), static_cast<std::streamsize>(p.code.size()));
        const auto pcs = ps2::vu::reachable(p.code.data(), kMask, entry);
        if (ps2::vu::program_key(p.code.data(), pcs, entry) != key) {
            std::fprintf(stderr, "%s: key mismatch, skipped\n", e.path().filename().string().c_str());
            continue;
        }
        programs.push_back(std::move(p));
    }
    std::set<std::uint64_t> keys;
    for (const Program &p : programs) keys.insert(p.key);
    const std::size_t recorded = programs.size();
    for (std::size_t i = 0; i < recorded; ++i) {
        std::set<std::uint32_t> targets;
        for (std::uint32_t pc : ps2::vu::reachable(programs[i].code.data(), kMask, programs[i].entry)) {
            const std::uint32_t lo = word(programs[i].code, pc), hi = word(programs[i].code, pc + 4);
            if (hi & 0x80000000u) continue;
            const std::uint32_t op = lo >> 25;
            if (op == 0x21 || op == 0x25) targets.insert((pc + 16u) & kMask);
            if (op == 0x08 && ((lo >> 11) & 15u) == 0) targets.insert(((((lo >> 10) & 0x7800u) | (lo & 0x7FFu)) * 8u) & kMask);
        }
        for (std::uint32_t target : targets) {
            const std::uint64_t key = ps2::vu::program_key(programs[i].code.data(), ps2::vu::reachable(programs[i].code.data(), kMask, target), target);
            if (keys.insert(key).second) programs.push_back(Program{key, target, programs[i].code});
        }
    }
    std::sort(programs.begin(), programs.end(), [](const Program &a, const Program &b) { return a.key < b.key; });
    fs::create_directories(out_dir);
    for (const auto &e : fs::directory_iterator(out_dir))
        if (e.path().filename().string().rfind("vu1_", 0) == 0) fs::remove(e.path());
    const std::size_t per_file = 16;
    std::vector<std::string> names;
    for (std::size_t first = 0; first < programs.size(); first += per_file) {
        std::string text = "#include \"ps2/vu_ops.hpp\"\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\n";
        for (std::size_t i = first; i < std::min(programs.size(), first + per_file); ++i) {
            std::string name;
            text += generate(programs[i], name);
            names.push_back(name);
        }
        text += "}\n";
        std::ofstream(out_dir / std::format("vu1_{:03}.cpp", first / per_file)) << text;
    }
    std::string table = "#include \"ps2/vu_ops.hpp\"\n\nnamespace gen {\n";
    for (const auto &n : names) table += std::format("void {}(ps2::Vu0Regs &r, std::uint8_t *mem);\n", n);
    table += "\nconst ps2::vu::Program kVuPrograms[] = {\n";
    for (std::size_t i = 0; i < programs.size(); ++i) table += std::format("    {{0x{:016X}ull, {}}},\n", programs[i].key, names[i]);
    if (programs.empty()) table += "    {0, nullptr},\n";
    table += std::format("}};\n\n}}\n\nvoid register_generated_vu() {{ ps2::vu::register_programs(gen::kVuPrograms, {}u); }}\n", programs.size());
    std::ofstream(out_dir / "vu1_table.cpp") << table;
    std::printf("%zu VU1 programs, %zu of them jump targets\n", programs.size(), programs.size() - recorded);
    return 0;
}
