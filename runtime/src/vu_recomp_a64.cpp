// Bunshin64 — direct VU1/VU0 microcode -> AArch64 recompiler.
//
// The generated function has the same ABI as the precompiled VU functions:
//   void fn(Vu0Regs &r, std::uint8_t *mem);
// Control flow (branches, delay slots, E-bit endings, dynamic exits) is
// emitted directly as AArch64 branches. Each VU operation is lowered at
// compile time to a call to an operation-specific native helper (vector ops,
// flag pipeline, VI/memory ops, div/sqrt/EFU). No microcode is decoded or
// interpreted at runtime.

#include "vu_jit_a64.hpp"
#include "vu_jit_web.hpp"

#if defined(PS2_A64_RECOMP) && defined(__aarch64__) && !defined(__EMSCRIPTEN__)

#include "vu_arena.hpp"
#include "vu_micro.hpp"
#include "ps2/cpu.hpp"
#include "ps2/fpu.hpp"
#include "ps2/vu.hpp"
#include "ps2/vu_ops.hpp"
#include "a64.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ps2::vu::jit {

namespace {

using namespace ps2;
using namespace recomp::a64;
using vuops::v4u;

constexpr std::uint32_t kMask = 16383u;
constexpr int kAcc = 32;
constexpr std::uint32_t kOne = 0x3F800000u;

// ---------------------------------------------------------------------------
// Runtime helpers called by generated code. One helper per VU operation;
// fields are decoded from the compile-time instruction word with fixed shifts
// (no opcode dispatch at runtime).
// ---------------------------------------------------------------------------

PS2_VU_INLINE std::uint8_t *qword_ptr(std::uint8_t *mem, std::uint32_t index, std::uint32_t qmask) {
    return mem + (index & qmask) * 16u;
}
// Before a VU1 store reuses a quadword PATH1 has already read from a live
// XGKICK packet, send that prefix from memory. Store helpers call this with the
// current FlagPipe cycle. VU0 (qmask 255) must never touch the live VU1 kick:
// with MTVU on, VU0 runs on the EE thread while the VU1 thread is in the middle
// of a packet, and mutating g_vu1_kick there races with it and reorders/splits
// the path-1 GIF stream.
PS2_VU_INLINE std::uint8_t *store_ptr(std::uint8_t *mem, const vuops::FlagPipe *fl,
                                      std::uint32_t index, std::uint32_t qmask) {
    if (qmask > 255u && vu::g_vu1_kick.active()) {
        const std::uint32_t now = fl ? fl->t : vu::kStartCycle;
        if (const std::uint32_t limit = vu::g_vu1_kick.before_store(index, now)) vu::kick(vu::g_vu1_kick, limit);
    }
    return qword_ptr(mem, index, qmask);
}
PS2_VU_INLINE const std::uint8_t *qword_cptr(const std::uint8_t *mem, std::uint32_t index, std::uint32_t qmask) {
    return mem + (index & qmask) * 16u;
}
PS2_VU_INLINE std::uint32_t rd_vi(const Vu0Regs *r, unsigned i) {
    return i ? static_cast<std::uint32_t>(r->vi[i]) : 0u;
}
PS2_VU_INLINE void wr_vi(Vu0Regs *r, unsigned i, std::uint32_t v) {
    if (i) r->vi[i] = static_cast<std::uint16_t>(v);
}
PS2_VU_INLINE bool lane_bit(unsigned dest, int i) { return (dest & (8u >> i)) != 0; }

PS2_VU_INLINE v4u const_vf0() { return v4u{0u, 0u, 0u, kOne}; }
PS2_VU_INLINE v4u raw_vf(const Vu0Regs *r, unsigned idx) {
    return idx ? vuops::vload(r->vf[idx]) : const_vf0();
}
// The VU worker runs with FPCR.FZ, so denormal inputs are flushed to signed
// zero by the FPU itself. vfix_out (overflow/NaN clamp) is sufficient for
// normalizing arithmetic operands and avoids the extra denormal-mask steps.
PS2_VU_INLINE v4u fixed_vf(const Vu0Regs *r, unsigned idx) {
    return idx ? vuops::vfix_out(vuops::vload(r->vf[idx])) : const_vf0();
}
PS2_VU_INLINE v4u fixed_acc(const Vu0Regs *r) {
    return vuops::vfix_out(vuops::vload(r->acc));
}
PS2_VU_INLINE std::uint32_t vf_lane(const Vu0Regs *r, unsigned reg, unsigned lane) {
    if (!reg) return lane == 3 ? kOne : 0u;
    return r->vf[reg].w[lane];
}

// ---- FlagPipe glue --------------------------------------------------------
void a64_fl_start(void *p, const Vu0Regs *r) {
    auto *fl = new (p) vuops::FlagPipe();
    fl->start(*r);
}
void a64_fl_flush_q(Vu0Regs *r, vuops::FlagPipe *fl) { fl->flush_q(*r); }
void a64_fl_sync_q(Vu0Regs *r, vuops::FlagPipe *fl) { fl->sync_q(*r); }
void a64_exit_interpret(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t pc) {
    fl->flush_q(*r);
    if (g_dry) {
        g_escape = pc;
        return;
    }
    vu::interpret(1, pc);
}
void a64_exit_interpret0(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t pc) {
    fl->flush_q(*r);
    vu::interpret(0, pc);
}
std::uint32_t a64_current_entry() { return vu::current_entry(); }
std::uint32_t a64_current_entry0() { return vu::current_entry0(); }

// ---- Upper pipeline -------------------------------------------------------
enum class AOp { Add, Sub, Mul, Madd, Msub };
enum class ASrc { Vec, Bc, Q, I };

template <AOp OP, ASrc SRC>
PS2_VU_INLINE v4u up_arith_val(Vu0Regs *r, std::uint32_t hi) {
    const unsigned fs = (hi >> 11) & 31u, ft = (hi >> 16) & 31u, bc = hi & 3u;
    // The VU worker runs with FPCR.FZ set, so NEON arithmetic itself flushes
    // denormal inputs/results to signed zero; vout() below clamps overflow and
    // NaN/Inf to +/-0x7F7FFFFF. The input vfix() normalization is therefore
    // redundant here and was the hot cost of every arithmetic instruction.
    const v4u ns = fixed_vf(r, fs);
    v4u nb;
    if constexpr (SRC == ASrc::Vec) {
        nb = fixed_vf(r, ft);
    } else if constexpr (SRC == ASrc::Bc) {
        if (!ft) nb = vuops::vsplat(bc == 3 ? kOne : 0u);
        else nb = vuops::vfix_out(vuops::vsplat(raw_vf(r, ft)[bc]));
    } else if constexpr (SRC == ASrc::Q) {
        nb = vuops::vfix_out(vuops::vsplat(r->q));
    } else {
        nb = vuops::vfix_out(vuops::vsplat(r->i));
    }
    v4u acc;
    if constexpr (OP == AOp::Madd || OP == AOp::Msub) acc = fixed_acc(r);
    v4u uv;
    if constexpr (OP == AOp::Add) uv = vuops::vaddn(ns, nb);
    else if constexpr (OP == AOp::Sub) uv = vuops::vsubn(ns, nb);
    else if constexpr (OP == AOp::Mul) uv = vuops::vmuln(ns, nb);
    else if constexpr (OP == AOp::Madd) uv = vuops::vmaddn(acc, ns, nb);
    else uv = vuops::vmsubn(acc, ns, nb);
    return uv;
}
template <AOp OP, ASrc SRC>
PS2_VU_INLINE void up_arith(Vu0Regs *r, Reg128 *out, std::uint32_t hi) {
    vuops::vstore(*out, up_arith_val<OP, SRC>(r, hi));
}
template <AOp OP, ASrc SRC>
PS2_VU_INLINE v4u up_arith_v(Vu0Regs *r, std::uint32_t hi) {
    return up_arith_val<OP, SRC>(r, hi);
}

enum class VOp { Max, Min, Abs, Ftoi, Itof };

template <VOp OP, ASrc SRC>
PS2_VU_INLINE v4u up_vec_val(Vu0Regs *r, std::uint32_t hi) {
    const unsigned fs = (hi >> 11) & 31u, ft = (hi >> 16) & 31u, bc = hi & 3u;
    const v4u vs = raw_vf(r, fs);
    v4u uv;
    if constexpr (OP == VOp::Abs) {
        uv = vuops::vabs(vs);
    } else if constexpr (OP == VOp::Ftoi) {
        static const int kFrac[4] = {0, 4, 12, 15};
        uv = vuops::vftoi(vs, kFrac[hi & 3u]);
    } else if constexpr (OP == VOp::Itof) {
        static const int kFrac[4] = {0, 4, 12, 15};
        uv = vuops::vitof(vs, kFrac[hi & 3u]);
    } else {
        v4u vb;
        if constexpr (SRC == ASrc::Vec) {
            vb = raw_vf(r, ft);
        } else if constexpr (SRC == ASrc::Bc) {
            const std::uint32_t lane = ft ? r->vf[ft].w[bc] : (bc == 3 ? kOne : 0u);
            vb = vuops::vsplat(lane);
        } else if constexpr (SRC == ASrc::Q) {
            vb = vuops::vsplat(r->q);
        } else {
            vb = vuops::vsplat(r->i);
        }
        uv = (OP == VOp::Max) ? vuops::vmax(vs, vb) : vuops::vmin(vs, vb);
    }
    return uv;
}
template <VOp OP, ASrc SRC>
PS2_VU_INLINE void up_vec(Vu0Regs *r, Reg128 *out, std::uint32_t hi) {
    vuops::vstore(*out, up_vec_val<OP, SRC>(r, hi));
}
template <VOp OP, ASrc SRC>
PS2_VU_INLINE v4u up_vec_v(Vu0Regs *r, std::uint32_t hi) {
    return up_vec_val<OP, SRC>(r, hi);
}

void up_opmula(Vu0Regs *r, Reg128 *out, std::uint32_t hi) {
    const unsigned fs = (hi >> 11) & 31u, ft = (hi >> 16) & 31u;
    static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
    for (int i = 0; i < 3; ++i)
        out->w[i] = vuops::mul(vf_lane(r, fs, a[i]), vf_lane(r, ft, c[i]));
    out->w[3] = 0;
}
void up_opmsub(Vu0Regs *r, Reg128 *out, std::uint32_t hi) {
    const unsigned fs = (hi >> 11) & 31u, ft = (hi >> 16) & 31u;
    static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
    for (int i = 0; i < 3; ++i)
        out->w[i] = vuops::msub(r->acc.w[i], vf_lane(r, fs, a[i]), vf_lane(r, ft, c[i]));
    out->w[3] = 0;
}
v4u up_opmula_v(Vu0Regs *r, std::uint32_t hi) {
    Reg128 tmp;
    up_opmula(r, &tmp, hi);
    v4u v;
    std::memcpy(&v, &tmp, 16);
    return v;
}
v4u up_opmsub_v(Vu0Regs *r, std::uint32_t hi) {
    Reg128 tmp;
    up_opmsub(r, &tmp, hi);
    v4u v;
    std::memcpy(&v, &tmp, 16);
    return v;
}
void up_clip_compute(Vu0Regs *r, std::uint32_t *out, std::uint32_t hi) {
    const unsigned fs = (hi >> 11) & 31u, ft = (hi >> 16) & 31u;
    *out = vuops::clip_value(*r, r->vf[fs], r->vf[ft].w[3]);
}
void up_clip_commit(Vu0Regs *r, vuops::FlagPipe *fl, const std::uint32_t *in) {
    r->clip = *in;
    fl->set_clip(r->clip, fl->t);
}
void up_flags_zero(Vu0Regs *r, vuops::FlagPipe *fl) {
    const Reg128 zero{};
    vuops::flags(*r, zero, 0u);
    fl->set_mac(r->mac, r->status);
}
void up_commit_f(Vu0Regs *r, vuops::FlagPipe *fl, const Reg128 *in, std::uint32_t target, std::uint32_t mask) {
    if (target) {
        Reg128 dst = target == static_cast<std::uint32_t>(kAcc) ? r->acc : r->vf[target];
        if (mask == 0xFu) {
            dst = *in;
        } else {
            for (int i = 0; i < 4; ++i)
                if (lane_bit(mask, i)) dst.w[i] = in->w[i];
        }
        if (target == static_cast<std::uint32_t>(kAcc)) r->acc = dst;
        else r->vf[target] = dst;
    }
    vuops::flags(*r, *in, mask);
    fl->set_mac(r->mac, r->status);
}
void up_commit_nf(Vu0Regs *r, vuops::FlagPipe *fl, const Reg128 *in, std::uint32_t target, std::uint32_t mask) {
    (void)fl;
    if (!target) return;
    Reg128 dst = target == static_cast<std::uint32_t>(kAcc) ? r->acc : r->vf[target];
    if (mask == 0xFu) {
        dst = *in;
    } else {
        for (int i = 0; i < 4; ++i)
            if (lane_bit(mask, i)) dst.w[i] = in->w[i];
    }
    if (target == static_cast<std::uint32_t>(kAcc)) r->acc = dst;
    else r->vf[target] = dst;
}

template <AOp OP, ASrc SRC>
void up_arith_all(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t hi, std::uint32_t target, std::uint32_t mask) {
    Reg128 tmp;
    up_arith<OP, SRC>(r, &tmp, hi);
    up_commit_f(r, fl, &tmp, target, mask);
}
template <VOp OP, ASrc SRC>
void up_vec_all(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t hi, std::uint32_t target, std::uint32_t mask) {
    Reg128 tmp;
    up_vec<OP, SRC>(r, &tmp, hi);
    up_commit_nf(r, fl, &tmp, target, mask);
}
void up_opmula_all(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t hi, std::uint32_t target, std::uint32_t mask) {
    Reg128 tmp;
    up_opmula(r, &tmp, hi);
    up_commit_f(r, fl, &tmp, target, mask);
}
void up_opmsub_all(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t hi, std::uint32_t target, std::uint32_t mask) {
    Reg128 tmp;
    up_opmsub(r, &tmp, hi);
    up_commit_f(r, fl, &tmp, target, mask);
}
void up_clip_all(Vu0Regs *r, vuops::FlagPipe *fl, std::uint32_t hi, std::uint32_t, std::uint32_t) {
    std::uint32_t v = 0;
    up_clip_compute(r, &v, hi);
    up_clip_commit(r, fl, &v);
}

// ---- Lower pipeline -------------------------------------------------------
// All helpers use one uniform native signature:
//   (Vu0Regs *r, uint8_t *mem, FlagPipe *fl, uint32_t lo, uint32_t extra)
using LowerHelper = void (*)(Vu0Regs *, std::uint8_t *, vuops::FlagPipe *, std::uint32_t, std::uint32_t);

void lo_vld(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, is = (lo >> 11) & 15u;
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    const std::uint8_t *q = qword_cptr(mem, rd_vi(r, is) + static_cast<std::uint32_t>(imm11), extra);
    if (ft) {
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) std::memcpy(&r->vf[ft].w[i], q + i * 4, 4);
    }
}
void lo_vst(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, fs = (lo >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    std::uint8_t *q = store_ptr(mem, fl, rd_vi(r, it) + static_cast<std::uint32_t>(imm11), extra);
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) std::memcpy(q + i * 4, &r->vf[fs].w[i], 4);
}
void lo_vld16(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    const std::uint8_t *q = qword_cptr(mem, rd_vi(r, is) + static_cast<std::uint32_t>(imm11), extra);
    for (int i = 0; i < 4; ++i) {
        if (!lane_bit(dest, i)) continue;
        std::uint16_t v;
        std::memcpy(&v, q + i * 4, 2);
        wr_vi(r, it, v);
        break;
    }
}
void lo_vst16(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    std::uint8_t *q = store_ptr(mem, fl, rd_vi(r, is) + static_cast<std::uint32_t>(imm11), extra);
    const std::uint32_t v = rd_vi(r, it);
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) std::memcpy(q + i * 4, &v, 4);
}
void lo_move(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, fs = (lo >> 11) & 31u;
    if (ft)
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) r->vf[ft].w[i] = r->vf[fs].w[i];
}
void lo_mr32(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, fs = (lo >> 11) & 31u;
    if (ft) {
        const Reg128 m = r->vf[fs];
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) r->vf[ft].w[i] = m.w[(i + 1) & 3];
    }
}
void lo_vld_q(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, is = (lo >> 11) & 15u;
    const std::uint8_t *q = qword_cptr(mem, rd_vi(r, is), extra);
    if (ft) {
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) std::memcpy(&r->vf[ft].w[i], q + i * 4, 4);
    }
    wr_vi(r, is, rd_vi(r, is) + 1u);
}
void lo_vst_q(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, fs = (lo >> 11) & 31u;
    std::uint8_t *q = store_ptr(mem, fl, rd_vi(r, it), extra);
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) std::memcpy(q + i * 4, &r->vf[fs].w[i], 4);
    wr_vi(r, it, rd_vi(r, it) + 1u);
}
void lo_vld_q_m1(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, is = (lo >> 11) & 15u;
    const std::uint32_t next = rd_vi(r, is) - 1u;
    wr_vi(r, is, next);
    const std::uint8_t *q = qword_cptr(mem, rd_vi(r, is), extra);
    if (ft) {
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) std::memcpy(&r->vf[ft].w[i], q + i * 4, 4);
    }
}
void lo_vst_q_m1(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, fs = (lo >> 11) & 31u;
    wr_vi(r, it, rd_vi(r, it) - 1u);
    std::uint8_t *q = store_ptr(mem, fl, rd_vi(r, it), extra);
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) std::memcpy(q + i * 4, &r->vf[fs].w[i], 4);
}
void lo_div(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned fs = (lo >> 11) & 31u, ft = (lo >> 16) & 31u;
    const unsigned fsf = (lo >> 21) & 3u, ftf = (lo >> 23) & 3u;
    const std::uint32_t before = fl->begin_q(*r);
    vu::div(*r, r->vf[fs].w[fsf], r->vf[ft].w[ftf]);
    fl->end_q(*r, before, extra);
}
void lo_sqrt(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned ft = (lo >> 16) & 31u, ftf = (lo >> 23) & 3u;
    const std::uint32_t before = fl->begin_q(*r);
    vu::sqrt(*r, r->vf[ft].w[ftf]);
    fl->end_q(*r, before, extra);
}
void lo_rsqrt(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned fs = (lo >> 11) & 31u, ft = (lo >> 16) & 31u;
    const unsigned fsf = (lo >> 21) & 3u, ftf = (lo >> 23) & 3u;
    const std::uint32_t before = fl->begin_q(*r);
    vu::rsqrt(*r, r->vf[fs].w[fsf], r->vf[ft].w[ftf]);
    fl->end_q(*r, before, extra);
}
void lo_qflush(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t, std::uint32_t) {
    fl->flush_q(*r);
}
void lo_vi_from_vf(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u, fs = (lo >> 11) & 31u, fsf = (lo >> 21) & 3u;
    wr_vi(r, it, r->vf[fs].w[fsf]);
}
void lo_vf_from_vi_s16(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, is = (lo >> 11) & 15u;
    if (!ft) return;
    const std::uint32_t v = static_cast<std::uint32_t>(
        static_cast<std::int32_t>(static_cast<std::int16_t>(rd_vi(r, is))));
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) r->vf[ft].w[i] = v;
}
void lo_vi_from_mem16(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    const std::uint8_t *q = qword_cptr(mem, rd_vi(r, is), extra);
    for (int i = 0; i < 4; ++i) {
        if (!lane_bit(dest, i)) continue;
        std::uint16_t v;
        std::memcpy(&v, q + i * 4, 2);
        wr_vi(r, it, v);
        break;
    }
}
void lo_mem_from_vi(Vu0Regs *r, std::uint8_t *mem, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t extra) {
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    std::uint8_t *q = store_ptr(mem, fl, rd_vi(r, is), extra);
    const std::uint32_t v = rd_vi(r, it);
    for (int i = 0; i < 4; ++i)
        if (lane_bit(dest, i)) std::memcpy(q + i * 4, &v, 4);
}
void lo_rand(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u;
    r->r = vu::rand_next(r->r);
    if (ft)
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) r->vf[ft].w[i] = r->r | fp::kOne;
}
void lo_r_use(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u;
    if (ft)
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) r->vf[ft].w[i] = (r->r & 0x7FFFFFu) | fp::kOne;
}
void lo_r_from_vf(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned fs = (lo >> 11) & 31u, fsf = (lo >> 21) & 3u;
    r->r = r->vf[fs].w[fsf] & 0x7FFFFFu;
}
void lo_r_xor_vf(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned fs = (lo >> 11) & 31u, fsf = (lo >> 21) & 3u;
    r->r = (r->r ^ r->vf[fs].w[fsf]) & 0x7FFFFFu;
}
void lo_vf_from_p(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u;
    if (ft)
        for (int i = 0; i < 4; ++i)
            if (lane_bit(dest, i)) r->vf[ft].w[i] = r->p;
}
void lo_vi_from_top(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    wr_vi(r, (lo >> 16) & 15u, vu::top());
}
void lo_vi_from_itop(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    wr_vi(r, (lo >> 16) & 15u, vu::itop());
}
void lo_kick(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const std::uint32_t address = rd_vi(r, (lo >> 11) & 15u);
    if (g_dry) {
        if (g_kicks) g_kicks->push_back(address);
        return;
    }
    vu::kick(1, address, fl ? fl->t : vu::kStartCycle);
}
void lo_efu(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *, std::uint32_t lo, std::uint32_t) {
    const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
    const unsigned fs = (lo >> 11) & 31u, fsf = (lo >> 21) & 3u;
    vuops::efu(*r, index, fs, fsf);
}

// Flag-reading lower ops.
void lo_fcand_eq(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const std::uint32_t imm24 = lo & 0xFFFFFFu;
    wr_vi(r, 1, (fl->clip() & 0xFFFFFFu) == imm24 ? 1u : 0u);
}
void lo_clip_set(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    r->clip = lo & 0xFFFFFFu;
    fl->set_clip(r->clip, fl->t - 4u);
}
void lo_fcand_test(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const std::uint32_t imm24 = lo & 0xFFFFFFu;
    wr_vi(r, 1, (fl->clip() & imm24) ? 1u : 0u);
}
void lo_fceq(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const std::uint32_t imm24 = lo & 0xFFFFFFu;
    wr_vi(r, 1, ((fl->clip() | imm24) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u);
}
void lo_fseq(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u;
    const std::uint32_t imm12 = ((lo >> 10) & 0x800u) | (lo & 0x7FFu);
    wr_vi(r, it, (fl->status() & 0xFFFu) == imm12 ? 1u : 0u);
}
void lo_fs_force(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const std::uint32_t imm12 = ((lo >> 10) & 0x800u) | (lo & 0x7FFu);
    r->status = (fl->status() & 0x3Fu) | (imm12 & 0xFC0u);
    fl->force_mac(r->mac, r->status);
}
void lo_fsand(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u;
    const std::uint32_t imm12 = ((lo >> 10) & 0x800u) | (lo & 0x7FFu);
    wr_vi(r, it, fl->status() & imm12);
}
void lo_fseq_or(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u;
    const std::uint32_t imm12 = ((lo >> 10) & 0x800u) | (lo & 0x7FFu);
    wr_vi(r, it, ((fl->status() | imm12) & 0xFFFu) == 0xFFFu ? 1u : 0u);
}
void lo_fmand(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    wr_vi(r, it, (fl->mac() & 0xFFFFu) == rd_vi(r, is) ? 1u : 0u);
}
void lo_fsand_mac(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    wr_vi(r, it, fl->mac() & rd_vi(r, is));
}
void lo_fmeq(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
    wr_vi(r, it, ((fl->mac() | rd_vi(r, is)) & 0xFFFFu) == 0xFFFFu ? 1u : 0u);
}
void lo_fcget(Vu0Regs *r, std::uint8_t *, vuops::FlagPipe *fl, std::uint32_t lo, std::uint32_t) {
    const unsigned it = (lo >> 16) & 15u;
    wr_vi(r, it, fl->clip() & 0xFFFu);
}

// ---------------------------------------------------------------------------
// Recompiler
// ---------------------------------------------------------------------------

struct UpInfo {
    enum Kind { Nop, Add, Sub, Mul, Madd, Msub, Max, Min, Abs, Ftoi, Itof, Clip, Opmula, Opmsub } kind = Nop;
    ASrc src = ASrc::Vec;
    unsigned target = 0;
    unsigned mask = 0;
    bool sets_flags = false;
};

UpInfo decode_up(std::uint32_t hi) {
    UpInfo u;
    const unsigned dest = (hi >> 21) & 15u, ft = (hi >> 16) & 31u, funct = hi & 63u;
    const unsigned fd = (hi >> 6) & 31u;
    static const int kFrac[4] = {0, 4, 12, 15};
    (void)kFrac;
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: u.kind = UpInfo::Add; u.src = ASrc::Bc; u.target = fd; u.sets_flags = true; break;
        case 0x04: case 0x05: case 0x06: case 0x07: u.kind = UpInfo::Sub; u.src = ASrc::Bc; u.target = fd; u.sets_flags = true; break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: u.kind = UpInfo::Madd; u.src = ASrc::Bc; u.target = fd; u.sets_flags = true; break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: u.kind = UpInfo::Msub; u.src = ASrc::Bc; u.target = fd; u.sets_flags = true; break;
        case 0x10: case 0x11: case 0x12: case 0x13: u.kind = UpInfo::Max; u.src = ASrc::Bc; u.target = fd; break;
        case 0x14: case 0x15: case 0x16: case 0x17: u.kind = UpInfo::Min; u.src = ASrc::Bc; u.target = fd; break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: u.kind = UpInfo::Mul; u.src = ASrc::Bc; u.target = fd; u.sets_flags = true; break;
        case 0x1C: u.kind = UpInfo::Mul; u.src = ASrc::Q; u.target = fd; u.sets_flags = true; break;
        case 0x1D: u.kind = UpInfo::Max; u.src = ASrc::I; u.target = fd; break;
        case 0x1E: u.kind = UpInfo::Mul; u.src = ASrc::I; u.target = fd; u.sets_flags = true; break;
        case 0x1F: u.kind = UpInfo::Min; u.src = ASrc::I; u.target = fd; break;
        case 0x20: u.kind = UpInfo::Add; u.src = ASrc::Q; u.target = fd; u.sets_flags = true; break;
        case 0x21: u.kind = UpInfo::Madd; u.src = ASrc::Q; u.target = fd; u.sets_flags = true; break;
        case 0x22: u.kind = UpInfo::Add; u.src = ASrc::I; u.target = fd; u.sets_flags = true; break;
        case 0x23: u.kind = UpInfo::Madd; u.src = ASrc::I; u.target = fd; u.sets_flags = true; break;
        case 0x24: u.kind = UpInfo::Sub; u.src = ASrc::Q; u.target = fd; u.sets_flags = true; break;
        case 0x25: u.kind = UpInfo::Msub; u.src = ASrc::Q; u.target = fd; u.sets_flags = true; break;
        case 0x26: u.kind = UpInfo::Sub; u.src = ASrc::I; u.target = fd; u.sets_flags = true; break;
        case 0x27: u.kind = UpInfo::Msub; u.src = ASrc::I; u.target = fd; u.sets_flags = true; break;
        case 0x28: u.kind = UpInfo::Add; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; break;
        case 0x29: u.kind = UpInfo::Madd; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; break;
        case 0x2A: u.kind = UpInfo::Mul; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; break;
        case 0x2B: u.kind = UpInfo::Max; u.src = ASrc::Vec; u.target = fd; break;
        case 0x2C: u.kind = UpInfo::Sub; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; break;
        case 0x2D: u.kind = UpInfo::Msub; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; break;
        case 0x2E: u.kind = UpInfo::Opmsub; u.src = ASrc::Vec; u.target = fd; u.sets_flags = true; u.mask = 0xE; return u;
        case 0x2F: u.kind = UpInfo::Min; u.src = ASrc::Vec; u.target = fd; break;
        default: break;
        }
        u.mask = dest;
        return u;
    }
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: u.kind = UpInfo::Add; u.src = ASrc::Bc; u.target = kAcc; u.sets_flags = true; break;
    case 0x04: case 0x05: case 0x06: case 0x07: u.kind = UpInfo::Sub; u.src = ASrc::Bc; u.target = kAcc; u.sets_flags = true; break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: u.kind = UpInfo::Madd; u.src = ASrc::Bc; u.target = kAcc; u.sets_flags = true; break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: u.kind = UpInfo::Msub; u.src = ASrc::Bc; u.target = kAcc; u.sets_flags = true; break;
    case 0x10: case 0x11: case 0x12: case 0x13: u.kind = UpInfo::Itof; u.src = ASrc::Vec; u.target = ft; break;
    case 0x14: case 0x15: case 0x16: case 0x17: u.kind = UpInfo::Ftoi; u.src = ASrc::Vec; u.target = ft; break;
    case 0x18: case 0x19: case 0x1A: case 0x1B: u.kind = UpInfo::Mul; u.src = ASrc::Bc; u.target = kAcc; u.sets_flags = true; break;
    case 0x1C: u.kind = UpInfo::Mul; u.src = ASrc::Q; u.target = kAcc; u.sets_flags = true; break;
    case 0x1D: u.kind = UpInfo::Abs; u.src = ASrc::Vec; u.target = ft; break;
    case 0x1E: u.kind = UpInfo::Mul; u.src = ASrc::I; u.target = kAcc; u.sets_flags = true; break;
    case 0x1F: u.kind = UpInfo::Clip; u.src = ASrc::Vec; u.target = 0; u.mask = 0; break;
    case 0x20: u.kind = UpInfo::Add; u.src = ASrc::Q; u.target = kAcc; u.sets_flags = true; break;
    case 0x21: u.kind = UpInfo::Madd; u.src = ASrc::Q; u.target = kAcc; u.sets_flags = true; break;
    case 0x22: u.kind = UpInfo::Add; u.src = ASrc::I; u.target = kAcc; u.sets_flags = true; break;
    case 0x23: u.kind = UpInfo::Madd; u.src = ASrc::I; u.target = kAcc; u.sets_flags = true; break;
    case 0x24: u.kind = UpInfo::Sub; u.src = ASrc::Q; u.target = kAcc; u.sets_flags = true; break;
    case 0x25: u.kind = UpInfo::Msub; u.src = ASrc::Q; u.target = kAcc; u.sets_flags = true; break;
    case 0x26: u.kind = UpInfo::Sub; u.src = ASrc::I; u.target = kAcc; u.sets_flags = true; break;
    case 0x27: u.kind = UpInfo::Msub; u.src = ASrc::I; u.target = kAcc; u.sets_flags = true; break;
    case 0x28: u.kind = UpInfo::Add; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; break;
    case 0x29: u.kind = UpInfo::Madd; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; break;
    case 0x2A: u.kind = UpInfo::Mul; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; break;
    case 0x2C: u.kind = UpInfo::Sub; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; break;
    case 0x2D: u.kind = UpInfo::Msub; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; break;
    case 0x2E: u.kind = UpInfo::Opmula; u.src = ASrc::Vec; u.target = kAcc; u.sets_flags = true; u.mask = 0xE; return u;
    default: u.kind = UpInfo::Nop; break;
    }
    u.mask = (u.kind == UpInfo::Opmula || u.kind == UpInfo::Opmsub) ? 0xE : dest;
    return u;
}

struct Ins {
    std::uint32_t pc = 0, lo = 0, hi = 0;
    bool hi_imm = false, ebit = false, lower_ran = false, exempt = false;
    UpInfo up;
    enum LoClass : std::uint8_t {
        None, Helper, ViAdd, ViSub, ViAddImm5, ViAnd, ViOr, ViAddImm15, ViSubImm15,
        BranchCond, BranchUncond, Jump, Noop
    } lc = None;
    LowerHelper helper = nullptr;
    std::uint32_t extra = 0;
    std::uint32_t branch_target = 0;
    unsigned branch_op = 0;
    bool qread_needed = false;
    QRead qread = kQOld;
    bool branch_hazard = false;
    bool need_snap = false;
};

const void *pick_arith(AOp op, ASrc src);
const void *pick_vec(VOp op, ASrc src);

const void *pick_up_compute(const UpInfo &u) {
    switch (u.kind) {
    case UpInfo::Add: return pick_arith(AOp::Add, u.src);
    case UpInfo::Sub: return pick_arith(AOp::Sub, u.src);
    case UpInfo::Mul: return pick_arith(AOp::Mul, u.src);
    case UpInfo::Madd: return pick_arith(AOp::Madd, u.src);
    case UpInfo::Msub: return pick_arith(AOp::Msub, u.src);
    case UpInfo::Max: return pick_vec(VOp::Max, u.src);
    case UpInfo::Min: return pick_vec(VOp::Min, u.src);
    case UpInfo::Abs: return pick_vec(VOp::Abs, u.src);
    case UpInfo::Ftoi: return pick_vec(VOp::Ftoi, u.src);
    case UpInfo::Itof: return pick_vec(VOp::Itof, u.src);
    case UpInfo::Opmsub: return reinterpret_cast<const void *>(&up_opmsub);
    case UpInfo::Opmula: return reinterpret_cast<const void *>(&up_opmula);
    default: return nullptr;
    }
}

const void *pick_arith(AOp op, ASrc src) {
    switch (src) {
    case ASrc::Vec:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith<AOp::Add, ASrc::Vec>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith<AOp::Sub, ASrc::Vec>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith<AOp::Mul, ASrc::Vec>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith<AOp::Madd, ASrc::Vec>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith<AOp::Msub, ASrc::Vec>);
        }
        break;
    case ASrc::Bc:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith<AOp::Add, ASrc::Bc>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith<AOp::Sub, ASrc::Bc>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith<AOp::Mul, ASrc::Bc>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith<AOp::Madd, ASrc::Bc>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith<AOp::Msub, ASrc::Bc>);
        }
        break;
    case ASrc::Q:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith<AOp::Add, ASrc::Q>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith<AOp::Sub, ASrc::Q>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith<AOp::Mul, ASrc::Q>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith<AOp::Madd, ASrc::Q>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith<AOp::Msub, ASrc::Q>);
        }
        break;
    case ASrc::I:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith<AOp::Add, ASrc::I>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith<AOp::Sub, ASrc::I>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith<AOp::Mul, ASrc::I>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith<AOp::Madd, ASrc::I>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith<AOp::Msub, ASrc::I>);
        }
        break;
    }
    return nullptr;
}

const void *pick_vec(VOp op, ASrc src) {
#define PICK_VEC(OP)                                                                                   \
    switch (src) {                                                                                     \
    case ASrc::Vec: return reinterpret_cast<const void *>(&up_vec<VOp::OP, ASrc::Vec>);                \
    case ASrc::Bc: return reinterpret_cast<const void *>(&up_vec<VOp::OP, ASrc::Bc>);                  \
    case ASrc::Q: return reinterpret_cast<const void *>(&up_vec<VOp::OP, ASrc::Q>);                    \
    case ASrc::I: return reinterpret_cast<const void *>(&up_vec<VOp::OP, ASrc::I>);                    \
    }                                                                                                  \
    return nullptr;
    switch (op) {
    case VOp::Max: PICK_VEC(Max)
    case VOp::Min: PICK_VEC(Min)
    case VOp::Abs: PICK_VEC(Abs)
    case VOp::Ftoi: PICK_VEC(Ftoi)
    case VOp::Itof: PICK_VEC(Itof)
    }
#undef PICK_VEC
    return nullptr;
}

const void *pick_arith_all(AOp op, ASrc src) {
    switch (src) {
    case ASrc::Vec:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_all<AOp::Add, ASrc::Vec>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Sub, ASrc::Vec>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_all<AOp::Mul, ASrc::Vec>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_all<AOp::Madd, ASrc::Vec>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Msub, ASrc::Vec>);
        }
        break;
    case ASrc::Bc:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_all<AOp::Add, ASrc::Bc>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Sub, ASrc::Bc>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_all<AOp::Mul, ASrc::Bc>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_all<AOp::Madd, ASrc::Bc>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Msub, ASrc::Bc>);
        }
        break;
    case ASrc::Q:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_all<AOp::Add, ASrc::Q>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Sub, ASrc::Q>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_all<AOp::Mul, ASrc::Q>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_all<AOp::Madd, ASrc::Q>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Msub, ASrc::Q>);
        }
        break;
    case ASrc::I:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_all<AOp::Add, ASrc::I>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Sub, ASrc::I>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_all<AOp::Mul, ASrc::I>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_all<AOp::Madd, ASrc::I>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_all<AOp::Msub, ASrc::I>);
        }
        break;
    }
    return nullptr;
}
const void *pick_vec_all(VOp op, ASrc src) {
#define PICK_VEC_ALL(OP)                                                                               \
    switch (src) {                                                                                     \
    case ASrc::Vec: return reinterpret_cast<const void *>(&up_vec_all<VOp::OP, ASrc::Vec>);            \
    case ASrc::Bc: return reinterpret_cast<const void *>(&up_vec_all<VOp::OP, ASrc::Bc>);              \
    case ASrc::Q: return reinterpret_cast<const void *>(&up_vec_all<VOp::OP, ASrc::Q>);                \
    case ASrc::I: return reinterpret_cast<const void *>(&up_vec_all<VOp::OP, ASrc::I>);                \
    }                                                                                                  \
    return nullptr;
    switch (op) {
    case VOp::Max: PICK_VEC_ALL(Max)
    case VOp::Min: PICK_VEC_ALL(Min)
    case VOp::Abs: PICK_VEC_ALL(Abs)
    case VOp::Ftoi: PICK_VEC_ALL(Ftoi)
    case VOp::Itof: PICK_VEC_ALL(Itof)
    }
#undef PICK_VEC_ALL
    return nullptr;
}
const void *pick_arith_v(AOp op, ASrc src) {
    switch (src) {
    case ASrc::Vec:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_v<AOp::Add, ASrc::Vec>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Sub, ASrc::Vec>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_v<AOp::Mul, ASrc::Vec>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_v<AOp::Madd, ASrc::Vec>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Msub, ASrc::Vec>);
        }
        break;
    case ASrc::Bc:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_v<AOp::Add, ASrc::Bc>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Sub, ASrc::Bc>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_v<AOp::Mul, ASrc::Bc>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_v<AOp::Madd, ASrc::Bc>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Msub, ASrc::Bc>);
        }
        break;
    case ASrc::Q:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_v<AOp::Add, ASrc::Q>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Sub, ASrc::Q>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_v<AOp::Mul, ASrc::Q>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_v<AOp::Madd, ASrc::Q>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Msub, ASrc::Q>);
        }
        break;
    case ASrc::I:
        switch (op) {
        case AOp::Add: return reinterpret_cast<const void *>(&up_arith_v<AOp::Add, ASrc::I>);
        case AOp::Sub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Sub, ASrc::I>);
        case AOp::Mul: return reinterpret_cast<const void *>(&up_arith_v<AOp::Mul, ASrc::I>);
        case AOp::Madd: return reinterpret_cast<const void *>(&up_arith_v<AOp::Madd, ASrc::I>);
        case AOp::Msub: return reinterpret_cast<const void *>(&up_arith_v<AOp::Msub, ASrc::I>);
        }
        break;
    }
    return nullptr;
}
const void *pick_vec_v(VOp op, ASrc src) {
#define PICK_VEC_V(OP)                                                                                 \
    switch (src) {                                                                                     \
    case ASrc::Vec: return reinterpret_cast<const void *>(&up_vec_v<VOp::OP, ASrc::Vec>);              \
    case ASrc::Bc: return reinterpret_cast<const void *>(&up_vec_v<VOp::OP, ASrc::Bc>);                \
    case ASrc::Q: return reinterpret_cast<const void *>(&up_vec_v<VOp::OP, ASrc::Q>);                  \
    case ASrc::I: return reinterpret_cast<const void *>(&up_vec_v<VOp::OP, ASrc::I>);                  \
    }                                                                                                  \
    return nullptr;
    switch (op) {
    case VOp::Max: PICK_VEC_V(Max)
    case VOp::Min: PICK_VEC_V(Min)
    case VOp::Abs: PICK_VEC_V(Abs)
    case VOp::Ftoi: PICK_VEC_V(Ftoi)
    case VOp::Itof: PICK_VEC_V(Itof)
    }
#undef PICK_VEC_V
    return nullptr;
}
const void *pick_up_compute_v(const UpInfo &u) {
    switch (u.kind) {
    case UpInfo::Add: return pick_arith_v(AOp::Add, u.src);
    case UpInfo::Sub: return pick_arith_v(AOp::Sub, u.src);
    case UpInfo::Mul: return pick_arith_v(AOp::Mul, u.src);
    case UpInfo::Madd: return pick_arith_v(AOp::Madd, u.src);
    case UpInfo::Msub: return pick_arith_v(AOp::Msub, u.src);
    case UpInfo::Max: return pick_vec_v(VOp::Max, u.src);
    case UpInfo::Min: return pick_vec_v(VOp::Min, u.src);
    case UpInfo::Abs: return pick_vec_v(VOp::Abs, u.src);
    case UpInfo::Ftoi: return pick_vec_v(VOp::Ftoi, u.src);
    case UpInfo::Itof: return pick_vec_v(VOp::Itof, u.src);
    case UpInfo::Opmsub: return reinterpret_cast<const void *>(&up_opmsub_v);
    case UpInfo::Opmula: return reinterpret_cast<const void *>(&up_opmula_v);
    default: return nullptr;
    }
}

const void *pick_up_all(const UpInfo &u) {
    switch (u.kind) {
    case UpInfo::Add: return pick_arith_all(AOp::Add, u.src);
    case UpInfo::Sub: return pick_arith_all(AOp::Sub, u.src);
    case UpInfo::Mul: return pick_arith_all(AOp::Mul, u.src);
    case UpInfo::Madd: return pick_arith_all(AOp::Madd, u.src);
    case UpInfo::Msub: return pick_arith_all(AOp::Msub, u.src);
    case UpInfo::Max: return pick_vec_all(VOp::Max, u.src);
    case UpInfo::Min: return pick_vec_all(VOp::Min, u.src);
    case UpInfo::Abs: return pick_vec_all(VOp::Abs, u.src);
    case UpInfo::Ftoi: return pick_vec_all(VOp::Ftoi, u.src);
    case UpInfo::Itof: return pick_vec_all(VOp::Itof, u.src);
    case UpInfo::Opmsub: return reinterpret_cast<const void *>(&up_opmsub_all);
    case UpInfo::Opmula: return reinterpret_cast<const void *>(&up_opmula_all);
    case UpInfo::Clip: return reinterpret_cast<const void *>(&up_clip_all);
    default: return nullptr;
    }
}

struct FrameLayout {
    int flOff = 0, flSize = 0;
    int tmpOff = 0;
    int viSnapOff = 0;
    int pendOff = 0, pendjOff = 0, endingOff = 0, liveOff = 0, jpcOff = 0;
    int size = 0;
};

class VuA64Compiler {
public:
    VuA64Compiler(const std::uint8_t *code, std::uint32_t entry, std::uint32_t code_mask, std::uint32_t qmask, int unit,
                  std::vector<std::uint32_t> whole_pcs = {})
        : code_(code), entry_(entry & code_mask), mask_(code_mask), qmask_(qmask), unit_(unit),
          whole_( !whole_pcs.empty() ), whole_pcs_(std::move(whole_pcs)) {}

    ProgramFn compile() {
        if (whole_) {
            pcs_ = std::move(whole_pcs_);
            std::sort(pcs_.begin(), pcs_.end());
            pcs_.erase(std::unique(pcs_.begin(), pcs_.end()), pcs_.end());
        } else {
            pcs_ = vu::reachable(code_, mask_, entry_);
        }
        if (pcs_.empty()) return nullptr;
        idx_by_pc_.assign(2048, -1);
        for (std::size_t i = 0; i < pcs_.size(); ++i) {
            const std::uint32_t pc = pcs_[i];
            if (pc & 7u) return nullptr;
            const std::size_t at = pc >> 3;
            if (at >= 2048) return nullptr;
            idx_by_pc_[at] = static_cast<int>(i);
        }
        ins_.resize(pcs_.size());
        bool any_q = false;
        for (std::size_t i = 0; i < pcs_.size(); ++i) {
            if (!decode_ins(i)) return nullptr;
            if (ins_[i].lc == Ins::Helper && ins_[i].qread_needed) any_q = true;
            // Div/sqrt/rsqrt set end_q (qread_needed currently only for reads);
            // detect q producers from the low-level function pointers.
            if (ins_[i].lower_ran && ins_[i].lc == Ins::Helper) {
                const void *h = reinterpret_cast<const void *>(ins_[i].helper);
                if (h == reinterpret_cast<const void *>(&lo_div) || h == reinterpret_cast<const void *>(&lo_sqrt) ||
                    h == reinterpret_cast<const void *>(&lo_rsqrt))
                    any_q = true;
            }
        }
        if (any_q) {
            for (Ins &in : ins_) {
                if (!vu::reads_q(in.hi)) continue;
                in.qread_needed = true;
                in.qread = vu::q_read_kind(code_, mask_, in.pc);
            }
        }
        compute_vi_hazards();
        compute_layout();
        // If no instruction in this program observes status (or forces flags),
        // defer the sticky status update to the function epilogue; per-write
        // Mac bits are still computed and pushed for MAC-flag readers.
        bool defer = true;
        for (const Ins &in : ins_) {
            if (in.lower_ran && in.lc == Ins::Helper && in.helper) {
                if (in.helper == &lo_fseq || in.helper == &lo_fs_force ||
                    in.helper == &lo_fsand || in.helper == &lo_fseq_or)
                    defer = false;
            }
            if (in.up.sets_flags) {
                if (in.up.mask == 0 || !upper_can_combine(in)) defer = false;
            }
        }
        defer_status_ = defer;
        if (whole_) {
            table_label_ = a_.label();
            invalid_label_ = a_.label();
        }
        emit_all();
        return finish();
    }

private:
    const std::uint8_t *code_;
    std::uint32_t entry_;
    std::uint32_t mask_ = mask_;
    std::uint32_t qmask_ = 1023u;
    int unit_ = 1;
    std::vector<std::uint32_t> pcs_;
    std::vector<Ins> ins_;
    std::vector<int> idx_by_pc_;
    FrameLayout lay_;
    Assembler a_;
    std::vector<Label> labels_;
    Label dispatch_{-1}, epilogue_{-1}, epilogue_done_{-1};
    bool defer_status_ = false;
    bool whole_ = false;
    std::vector<std::uint32_t> whole_pcs_;
    Label table_label_{-1}, invalid_label_{-1};
    std::map<const void *, Label> lit_labels_;
    std::vector<std::pair<Label, std::uint64_t>> lit_pool_;
    std::map<std::array<std::uint8_t, 16>, Label> qlit_labels_;
    std::vector<std::pair<Label, std::array<std::uint8_t, 16>>> qlit_pool_;

    int index_of(std::uint32_t pc) const {
        return idx_by_pc_[(pc & mask_) >> 3];
    }
    bool has_pc(std::uint32_t pc) const { return index_of(pc) >= 0; }
    Label label_of(std::uint32_t pc) const { return labels_[static_cast<std::size_t>(index_of(pc))]; }

    bool lower_supported(std::uint32_t lo, std::uint32_t &extra, LowerHelper &helper, Ins::LoClass &lc,
                         unsigned &branch_op, std::uint32_t &target) {
        lc = Ins::None;
        helper = nullptr;
        extra = 0;
        branch_op = lo >> 25;
        const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
        target = (0u + 8u) & mask_; // filled by caller
        (void)target;
        if (branch_op == 0x40u) {
            const unsigned funct = lo & 63u;
            if (funct < 0x3Cu) {
                switch (funct) {
                case 0x30: lc = Ins::ViAdd; return true;
                case 0x31: lc = Ins::ViSub; return true;
                case 0x32: lc = Ins::ViAddImm5; return true;
                case 0x34: lc = Ins::ViAnd; return true;
                case 0x35: lc = Ins::ViOr; return true;
                default: return false;
                }
            }
            const unsigned index = ((lo >> 6) & 31u) * 4u + (funct & 3u);
            switch (index) {
            case 0x30: helper = &lo_move; lc = Ins::Helper; return true;
            case 0x31: helper = &lo_mr32; lc = Ins::Helper; return true;
            case 0x34: helper = &lo_vld_q; lc = Ins::Helper; return true;
            case 0x35: helper = &lo_vst_q; lc = Ins::Helper; return true;
            case 0x36: helper = &lo_vld_q_m1; lc = Ins::Helper; return true;
            case 0x37: helper = &lo_vst_q_m1; lc = Ins::Helper; return true;
            case 0x38: helper = &lo_div; lc = Ins::Helper; return true;
            case 0x39: helper = &lo_sqrt; lc = Ins::Helper; return true;
            case 0x3A: helper = &lo_rsqrt; lc = Ins::Helper; return true;
            case 0x3B: helper = &lo_qflush; lc = Ins::Helper; return true;
            case 0x3C: helper = &lo_vi_from_vf; lc = Ins::Helper; return true;
            case 0x3D: helper = &lo_vf_from_vi_s16; lc = Ins::Helper; return true;
            case 0x3E: helper = &lo_vi_from_mem16; lc = Ins::Helper; return true;
            case 0x3F: helper = &lo_mem_from_vi; lc = Ins::Helper; return true;
            case 0x40: helper = &lo_rand; lc = Ins::Helper; return true;
            case 0x41: helper = &lo_r_use; lc = Ins::Helper; return true;
            case 0x42: helper = &lo_r_from_vf; lc = Ins::Helper; return true;
            case 0x43: helper = &lo_r_xor_vf; lc = Ins::Helper; return true;
            case 0x64: helper = &lo_vf_from_p; lc = Ins::Helper; return true;
            case 0x68: helper = &lo_vi_from_top; lc = Ins::Helper; return true;
            case 0x69: helper = &lo_vi_from_itop; lc = Ins::Helper; return true;
            case 0x6C:
                if (unit_ == 0) { lc = Ins::Noop; return true; } // VU0 has no PATH1 XGKICK
                helper = &lo_kick; lc = Ins::Helper; return true;
            case 0x7B: lc = Ins::Noop; return true;
            default:
                if (index >= 0x70u && index <= 0x7Fu) { helper = &lo_efu; lc = Ins::Helper; return true; }
                return false;
            }
        }
        switch (branch_op) {
        case 0x00: helper = &lo_vld; lc = Ins::Helper; return true;
        case 0x01: helper = &lo_vst; lc = Ins::Helper; return true;
        case 0x04: helper = &lo_vld16; lc = Ins::Helper; return true;
        case 0x05: helper = &lo_vst16; lc = Ins::Helper; return true;
        case 0x08: lc = Ins::ViAddImm15; return true;
        case 0x09: lc = Ins::ViSubImm15; return true;
        case 0x10: helper = &lo_fcand_eq; lc = Ins::Helper; return true;
        case 0x11: helper = &lo_clip_set; lc = Ins::Helper; return true;
        case 0x12: helper = &lo_fcand_test; lc = Ins::Helper; return true;
        case 0x13: helper = &lo_fceq; lc = Ins::Helper; return true;
        case 0x14: helper = &lo_fseq; lc = Ins::Helper; return true;
        case 0x15: helper = &lo_fs_force; lc = Ins::Helper; return true;
        case 0x16: helper = &lo_fsand; lc = Ins::Helper; return true;
        case 0x17: helper = &lo_fseq_or; lc = Ins::Helper; return true;
        case 0x18: helper = &lo_fmand; lc = Ins::Helper; return true;
        case 0x1A: helper = &lo_fsand_mac; lc = Ins::Helper; return true;
        case 0x1B: helper = &lo_fmeq; lc = Ins::Helper; return true;
        case 0x1C: helper = &lo_fcget; lc = Ins::Helper; return true;
        case 0x20: case 0x21: lc = Ins::BranchUncond; return true;
        case 0x24: case 0x25: lc = Ins::Jump; return true;
        case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F: lc = Ins::BranchCond; return true;
        default: return false;
        }
    }

    bool decode_ins(std::size_t i) {
        const std::uint32_t pc = pcs_[i];
        std::uint32_t lo, hi;
        std::memcpy(&lo, code_ + pc, 4);
        std::memcpy(&hi, code_ + pc + 4, 4);
        Ins &in = ins_[i];
        in.pc = pc;
        in.lo = lo;
        in.hi = hi;
        in.hi_imm = (hi & 0x80000000u) != 0;
        in.ebit = (hi & 0x40000000u) != 0;
        in.lower_ran = !in.hi_imm;
        in.exempt = vu::branch_delay_exempt(lo);
        // The I bit (bit 31 of the upper word) replaces the lower operation
        // with the immediate r.i=lo; the upper vector instruction still runs.
        in.up = decode_up(hi);
        if (!in.lower_ran) return true;
        std::uint32_t extra = 0, target = 0;
        unsigned bop = 0;
        if (!lower_supported(lo, extra, in.helper, in.lc, bop, target)) {
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr, "[vu-a64] unsupported lower 0x%08X at 0x%04X\n", lo, pc);
            }
            return false;
        }
        in.extra = extra;
        if (in.lc == Ins::Helper && in.helper) {
            if (in.helper == &lo_vld || in.helper == &lo_vst || in.helper == &lo_vld16 || in.helper == &lo_vst16 ||
                in.helper == &lo_vld_q || in.helper == &lo_vst_q || in.helper == &lo_vld_q_m1 || in.helper == &lo_vst_q_m1 ||
                in.helper == &lo_vi_from_mem16 || in.helper == &lo_mem_from_vi)
                in.extra = qmask_;
            // VU microcode pads dual-issue slots with VMOVE VF0,VF0 (dest mask 0)
            // and similar no-effect forms. Skip the helper call entirely.
            const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, fs = (lo >> 11) & 31u;
            bool noop = false;
            if (in.helper == &lo_move)
                noop = (dest == 0 || ft == 0 || ft == fs);
            else if (in.helper == &lo_mr32)
                noop = (dest == 0 || ft == 0);
            else if (in.helper == &lo_vld || in.helper == &lo_vld16)
                noop = (dest == 0 || ft == 0);
            else if (in.helper == &lo_vst || in.helper == &lo_vst16)
                noop = (dest == 0);
            else if (in.helper == &lo_vi_from_mem16 || in.helper == &lo_mem_from_vi)
                noop = (dest == 0);
            else if (in.helper == &lo_vf_from_vi_s16 || in.helper == &lo_rand || in.helper == &lo_r_use ||
                     in.helper == &lo_vf_from_p)
                noop = (dest == 0 || ft == 0);
            if (noop) {
                in.lc = Ins::Noop;
                in.helper = nullptr;
                in.extra = 0;
            }
        }
        in.branch_op = bop;
        if (in.lc == Ins::BranchCond || in.lc == Ins::BranchUncond) {
            const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
            in.branch_target = (pc + 8u + static_cast<std::uint32_t>(imm11) * 8u) & mask_;
        } else if (in.lc == Ins::Jump) {
            // jpc computed at runtime from VI[is]; no static target.
        }
        if (in.lc == Ins::Helper) {
            if (in.helper == &lo_div) in.extra = vu::q_delay(code_, mask_, pc, 7u);
            else if (in.helper == &lo_sqrt) in.extra = vu::q_delay(code_, mask_, pc, 7u);
            else if (in.helper == &lo_rsqrt) in.extra = vu::q_delay(code_, mask_, pc, 13u);
        }
        return true;
    }

    int vi_def_of(const Ins &in) const {
        if (!in.lower_ran || in.exempt) return 0;
        const std::uint32_t w = in.lo;
        switch (in.lc) {
        case Ins::ViAdd: case Ins::ViSub: case Ins::ViAnd: case Ins::ViOr:
            return static_cast<int>((w >> 6) & 15u);
        case Ins::ViAddImm5: case Ins::ViAddImm15: case Ins::ViSubImm15:
            return static_cast<int>((w >> 16) & 15u);
        case Ins::Helper: break;
        default: return 0;
        }
        if (!in.helper) return 0;
        const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u;
        if (in.helper == &lo_vld_q || in.helper == &lo_vld_q_m1) return static_cast<int>(is);
        if (in.helper == &lo_vst_q || in.helper == &lo_vst_q_m1 || in.helper == &lo_vi_from_vf ||
            in.helper == &lo_vi_from_top || in.helper == &lo_vi_from_itop)
            return static_cast<int>(it);
        if (in.helper == &lo_vi_from_mem16 || in.helper == &lo_vld16)
            return dest ? static_cast<int>(it) : 0;
        return 0;
    }
    unsigned branch_reads_of(const Ins &in) const {
        if (in.lc != Ins::BranchCond) return 0;
        const unsigned it = (in.lo >> 16) & 15u, is = (in.lo >> 11) & 15u;
        if (in.branch_op == 0x28 || in.branch_op == 0x29)
            return ((1u << is) | (1u << it)) & ~1u;
        return (1u << is) & ~1u;
    }
    void compute_vi_hazards() {
        // Branch-VI delay (BranchView): a conditional branch reads integer
        // registers as they were before the immediately preceding instruction
        // when that instruction's lower op ran and is not delay-exempt. We
        // only need to snapshot VI at predecessors whose lower op actually
        // writes a register that such a branch reads.
        const std::size_t n = ins_.size();
        std::vector<std::vector<int>> preds(n);
        for (std::size_t i = 0; i < n; ++i) {
            const Ins &q = ins_[i];
            const std::uint32_t next = (q.pc + 8u) & mask_;
            const int ni = index_of(next);
            if (ni >= 0) preds[static_cast<std::size_t>(ni)].push_back(static_cast<int>(i));
            const std::uint32_t prev = (q.pc - 8u) & mask_;
            const int pi = index_of(prev);
            if (pi >= 0) {
                const Ins &p = ins_[static_cast<std::size_t>(pi)];
                if (p.lower_ran && (p.lc == Ins::BranchCond || p.lc == Ins::BranchUncond)) {
                    const int ti = index_of(p.branch_target);
                    if (ti >= 0) preds[static_cast<std::size_t>(ti)].push_back(static_cast<int>(i));
                }
            }
        }
        for (std::size_t b = 0; b < n; ++b) {
            const unsigned reads = branch_reads_of(ins_[b]);
            if (!reads) continue;
            for (int qi : preds[b]) {
                const Ins &q = ins_[static_cast<std::size_t>(qi)];
                const int d = vi_def_of(q);
                if (d > 0 && ((reads >> d) & 1u) && q.lower_ran && !q.exempt) {
                    ins_[b].branch_hazard = true;
                    ins_[static_cast<std::size_t>(qi)].need_snap = true;
                }
            }
        }
    }

    static int align16(int v) { return (v + 15) / 16 * 16; }
    void compute_layout() {
        lay_.flOff = 0;
        lay_.flSize = align16(static_cast<int>(sizeof(vuops::FlagPipe)));
        lay_.tmpOff = lay_.flOff + lay_.flSize;
        lay_.viSnapOff = lay_.tmpOff + 16;
        int o = lay_.viSnapOff + 32;
        lay_.pendOff = o; o += 4;
        lay_.pendjOff = o; o += 4;
        lay_.endingOff = o; o += 4;
        lay_.liveOff = o; o += 4;
        lay_.jpcOff = o; o += 4;
        lay_.size = align16(o);
        if (lay_.size > 4000) throw std::runtime_error("vu-a64 frame too large");
    }

    static constexpr std::uint32_t kOffVf = static_cast<std::uint32_t>(offsetof(Vu0Regs, vf));
    static constexpr std::uint32_t kOffVi = static_cast<std::uint32_t>(offsetof(Vu0Regs, vi));
    static constexpr std::uint32_t kOffQ = static_cast<std::uint32_t>(offsetof(Vu0Regs, q));
    static constexpr std::uint32_t kOffI = static_cast<std::uint32_t>(offsetof(Vu0Regs, i));
    static constexpr std::uint32_t kOffTpc = static_cast<std::uint32_t>(offsetof(Vu0Regs, tpc));
    static constexpr std::uint32_t kOffFlT = static_cast<std::uint32_t>(offsetof(vuops::FlagPipe, t));
    static constexpr std::uint32_t kOffFlMh = static_cast<std::uint32_t>(offsetof(vuops::FlagPipe, mh));
    static constexpr std::uint32_t kOffFlMacTs = static_cast<std::uint32_t>(offsetof(vuops::FlagPipe, mac_ts));
    static constexpr std::uint32_t kOffFlMacV = static_cast<std::uint32_t>(offsetof(vuops::FlagPipe, mac_v));
    static constexpr std::uint32_t kOffFlStatusV = static_cast<std::uint32_t>(offsetof(vuops::FlagPipe, status_v));
    static constexpr std::uint32_t kOffMac = static_cast<std::uint32_t>(offsetof(Vu0Regs, mac));
    static constexpr std::uint32_t kOffStatus = static_cast<std::uint32_t>(offsetof(Vu0Regs, status));
    static constexpr std::uint32_t kOffAcc = static_cast<std::uint32_t>(offsetof(Vu0Regs, acc));

    void call_ptr(const void *fn) {
        auto it = lit_labels_.find(fn);
        Label l;
        if (it == lit_labels_.end()) {
            l = a_.label();
            lit_labels_.emplace(fn, l);
            lit_pool_.push_back({l, reinterpret_cast<std::uint64_t>(fn)});
        } else {
            l = it->second;
        }
        a_.ldr_literal_x(X16, l);
        a_.blr(X16);
    }
    Label qliteral(const std::array<std::uint8_t, 16> &bytes) {
        auto it = qlit_labels_.find(bytes);
        if (it != qlit_labels_.end()) return it->second;
        Label l = a_.label();
        qlit_labels_.emplace(bytes, l);
        qlit_pool_.push_back({l, bytes});
        return l;
    }
    void load_q_const(unsigned vd, const std::array<std::uint8_t, 16> &bytes) {
        a_.ldr_literal_q(vd, qliteral(bytes));
    }
    static std::array<std::uint8_t, 16> vec_const(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        std::array<std::uint8_t, 16> out{};
        std::uint32_t v[4] = {a, b, c, d};
        std::memcpy(out.data(), v, 16);
        return out;
    }
    void set_slot(int off, unsigned wreg) { a_.str_uoff(false, wreg, SP, static_cast<std::uint32_t>(off)); }
    void load_slot(int off, unsigned wreg) { a_.ldr_uoff(false, wreg, SP, static_cast<std::uint32_t>(off)); }
    void set_slot_imm(int off, std::uint32_t v) {
        a_.mov_imm32(W16, v);
        set_slot(off, W16);
    }

    void emit_ld_vi(unsigned idx, unsigned wdst) {
        if (!idx) a_.mov_reg(false, wdst, WZR);
        else a_.ldrh_uoff(wdst, X19, kOffVi + idx * 2u);
    }
    void emit_st_vi(unsigned idx, unsigned wsrc) {
        if (idx) a_.strh_uoff(wsrc, X19, kOffVi + idx * 2u);
    }
    void emit_link(unsigned it, std::uint32_t pc) {
        if (!it) return;
        a_.mov_imm32(W16, (pc + 16u) >> 3);
        emit_st_vi(it, W16);
    }

    void emit_prologue() {
        a_.stp_pre(true, X29, X30, SP, -16);
        a_.stp_pre(true, X19, X20, SP, -16);
        a_.stp_pre(true, X21, X22, SP, -16);
        a_.stp_pre(true, X23, X24, SP, -16);
        a_.sub_imm(true, SP, SP, static_cast<std::uint32_t>(lay_.size));
        a_.mov_reg(true, X19, X0);
        a_.mov_reg(true, X20, X1);
        a_.add_imm(true, X21, SP, static_cast<std::uint32_t>(lay_.flOff));
        a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.pendOff));
        a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.pendjOff));
        a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.endingOff));
        a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.liveOff));
        a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.jpcOff));
        a_.mov_reg(true, X0, X21);
        a_.mov_reg(true, X1, X19);
        call_ptr(reinterpret_cast<const void *>(&a64_fl_start));
        // Keep FlagPipe::t in W22 across instructions; sync to memory only
        // before helpers that inspect it. This removes a load/add/store from
        // every VU instruction (most VU1 code is NOP-padded / dual-issue).
        a_.ldr_uoff(false, W22, X21, kOffFlT);
        // W23 = last MAC (bit31 sentinel while no flag write happened),
        // W24 = running OR of MAC bits for deferred sticky status.
        a_.mov_imm32(W23, 0x80000000u);
        a_.mov_reg(false, W24, WZR);
        if (!whole_) {
            a_.b(label_of(entry_));
        } else {
            // Whole-image function: the caller selected the entry address
            // (current_entry()); dispatch through a flat pc/8 table so any
            // registered VU entry in this image starts natively.
            call_ptr(reinterpret_cast<const void *>(unit_ == 0 ? &a64_current_entry0 : &a64_current_entry));
            a_.mov_reg(false, W8, W0);
            a_.lsr_imm(false, W1, W8, 3);
            a_.mov_imm32(W10, mask_ >> 3);
            a_.and_reg(false, W1, W1, W10);
            a_.adr_label(X9, table_label_);
            a_.add_reg_ext(true, X10, X9, W1, 2, 2);
            a_.ldr_uoff(false, W11, X10, 0);
            a_.cbz(false, W11, invalid_label_);
            a_.add_reg_ext(true, X11, X9, W11, 6, 0);
            a_.br(X11);
            a_.bind(invalid_label_);
            a_.mov_reg(false, W2, W8);
            a_.mov_reg(true, X0, X19);
            a_.mov_reg(true, X1, X21);
            call_ptr(reinterpret_cast<const void *>(unit_ == 0 ? &a64_exit_interpret0 : &a64_exit_interpret));
            a_.b(epilogue_done_);
        }
    }

    void emit_cbits_from_mac(unsigned wsrc, unsigned wdst, unsigned wtmp) {
        a_.tst_imm32_enc(wsrc, 0x003u); a_.cset(false, wdst, NE);
        a_.tst_imm32_enc(wsrc, 0x703u); a_.cset(false, wtmp, NE);
        a_.orr_reg(false, wdst, wdst, wtmp, 1, 0);
        a_.tst_imm32_enc(wsrc, 0x503u); a_.cset(false, wtmp, NE);
        a_.orr_reg(false, wdst, wdst, wtmp, 3, 0);
    }
    void emit_defer_materialize() {
        if (!defer_status_) return;
        Label skip = a_.label();
        a_.cmp_imm(false, W23, 0);
        a_.b_cond(MI, skip); // sentinel: no flag-setting instruction ran
        a_.str_uoff(false, W23, X19, kOffMac);
        a_.ldr_uoff(false, W9, X19, kOffStatus);
        a_.mov_imm32(W10, 0xFF0u);
        a_.and_reg(false, W9, W9, W10);
        emit_cbits_from_mac(23, 10, 11); // current mac bits -> status 0,1,3
        emit_cbits_from_mac(24, 12, 11); // accumulated sticky mac bits
        a_.orr_reg(false, W9, W9, W10);
        a_.orr_reg(false, W9, W9, W12, 6, 0);
        a_.str_uoff(false, W9, X19, kOffStatus);
        a_.bind(skip);
    }
    void emit_epilogue() {
        a_.bind(epilogue_);
        emit_defer_materialize();
        a_.bind(epilogue_done_);
        a_.add_imm(true, SP, SP, static_cast<std::uint32_t>(lay_.size));
        a_.ldp_post(true, X23, X24, SP, 16);
        a_.ldp_post(true, X21, X22, SP, 16);
        a_.ldp_post(true, X19, X20, SP, 16);
        a_.ldp_post(true, X29, X30, SP, 16);
        a_.ret();
    }

    void sync_fl_t() { a_.str_uoff(false, W22, X21, kOffFlT); }

    void emit_lower_call(const Ins &in) {
        sync_fl_t();
        a_.mov_reg(true, X0, X19);
        a_.mov_reg(true, X1, X20);
        a_.mov_reg(true, X2, X21);
        a_.mov_imm32(W3, in.lo);
        a_.mov_imm32(W4, in.extra);
        call_ptr(reinterpret_cast<const void *>(in.helper));
    }

    void lower_vf_masks(const Ins &in, std::uint32_t &reads, std::uint32_t &writes) const {
        reads = writes = 0;
        if (!in.lower_ran || in.lc != Ins::Helper || !in.helper) return;
        const std::uint32_t lo = in.lo;
        const unsigned dest = (lo >> 21) & 15u, ft = (lo >> 16) & 31u, fs = (lo >> 11) & 31u;
        const auto addw = [&](unsigned r) { if (r) writes |= 1u << r; };
        const auto addr = [&](unsigned r) { if (r) reads |= 1u << r; };
        if (in.helper == &lo_vld || in.helper == &lo_vld_q || in.helper == &lo_vld_q_m1) {
            if (dest) addw(ft);
        } else if (in.helper == &lo_vst || in.helper == &lo_vst_q || in.helper == &lo_vst_q_m1) {
            if (dest) addr(fs);
        } else if (in.helper == &lo_move || in.helper == &lo_mr32) {
            if (dest) { addr(fs); addw(ft); }
        } else if (in.helper == &lo_vf_from_vi_s16 || in.helper == &lo_rand || in.helper == &lo_r_use ||
                   in.helper == &lo_vf_from_p) {
            if (dest) addw(ft);
        } else if (in.helper == &lo_efu) {
            addr(fs);
        } else if (in.helper == &lo_vi_from_vf || in.helper == &lo_r_from_vf || in.helper == &lo_r_xor_vf) {
            addr(fs);
        } else if (in.helper == &lo_sqrt) {
            addr(ft);
        } else if (in.helper == &lo_div || in.helper == &lo_rsqrt) {
            addr(fs);
            addr(ft);
        }
    }
    bool upper_can_combine(const Ins &in) const {
        if (!in.lower_ran) return true;
        if (in.up.kind == UpInfo::Clip)
            return !(in.lc == Ins::Helper && in.helper == &lo_clip_set);
        if (in.up.sets_flags && in.lc == Ins::Helper && in.helper == &lo_fs_force) return false;
        if (in.up.target >= 1 && in.up.target <= 31) {
            std::uint32_t lr = 0, lw = 0;
            lower_vf_masks(in, lr, lw);
            const std::uint32_t bit = 1u << in.up.target;
            if ((lr | lw) & bit) return false;
        }
        return true;
    }
    void emit_up_all_call(const Ins &in) {
        const void *fn = pick_up_all(in.up);
        if (!fn) return;
        sync_fl_t();
        a_.mov_reg(true, X0, X19);
        a_.mov_reg(true, X1, X21);
        a_.mov_imm32(W2, in.hi);
        a_.mov_imm32(W3, in.up.target);
        a_.mov_imm32(W4, in.up.mask);
        call_ptr(fn);
    }

    // Inline vfix_out(Vn) -> Vd (overflow/NaN clamp preserving sign).
    // V5 holds the abs mask and V6 the max finite magnitude.
    void emit_vfix_out_reg(unsigned vd, unsigned vn) {
        a_.bic_v(7, vn, 5);
        a_.and_v(vd, vn, 5);
        a_.umin_v4s(vd, vd, 6);
        a_.orr_v(vd, vd, 7);
    }
    void emit_up_consts() {
        load_q_const(5, vec_const(0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu));
        load_q_const(6, vec_const(0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu));
    }
    void emit_up_operand_fixed(unsigned vd, unsigned reg) {
        if (!reg) {
            load_q_const(vd, vec_const(0u, 0u, 0u, kOne));
            return;
        }
        a_.ldr_q_uoff(vd, X19, kOffVf + reg * 16u);
        emit_vfix_out_reg(vd, vd);
    }
    void emit_up_operand_src(unsigned vd, ASrc src, unsigned ft, unsigned bc) {
        switch (src) {
        case ASrc::Vec:
            emit_up_operand_fixed(vd, ft);
            break;
        case ASrc::Bc:
            if (!ft) {
                a_.mov_imm32(W16, bc == 3 ? kOne : 0u);
                a_.dup_v4s(vd, W16);
            } else {
                a_.ldr_uoff(false, W16, X19, kOffVf + ft * 16u + bc * 4u);
                a_.dup_v4s(vd, W16);
                emit_vfix_out_reg(vd, vd);
            }
            break;
        case ASrc::Q:
            a_.ldr_uoff(false, W16, X19, kOffQ);
            a_.dup_v4s(vd, W16);
            emit_vfix_out_reg(vd, vd);
            break;
        case ASrc::I:
            a_.ldr_uoff(false, W16, X19, kOffI);
            a_.dup_v4s(vd, W16);
            emit_vfix_out_reg(vd, vd);
            break;
        }
    }
    // Inline the hot upper arithmetic operations directly in the generated
    // code: avoids a call + argument setup per instruction and returns the
    // result in V0 exactly like the helper ABI.
    bool emit_up_arith_inline(const Ins &in) {
        const UpInfo &u = in.up;
        if (u.kind != UpInfo::Add && u.kind != UpInfo::Sub && u.kind != UpInfo::Mul &&
            u.kind != UpInfo::Madd && u.kind != UpInfo::Msub)
            return false;
        const unsigned fs = (in.hi >> 11) & 31u, ft = (in.hi >> 16) & 31u, bc = in.hi & 3u;
        emit_up_consts();
        emit_up_operand_fixed(1, fs);
        emit_up_operand_src(2, u.src, ft, bc);
        const bool madd = (u.kind == UpInfo::Madd || u.kind == UpInfo::Msub);
        if (madd) {
            // ACC is only ever written by clamped arithmetic results, so the
            // input vfix on it is redundant.
            a_.ldr_q_uoff(3, X19, kOffAcc);
            a_.fmul_v4s(0, 1, 2);
            emit_vfix_out_reg(0, 0);
            if (u.kind == UpInfo::Madd) a_.fadd_v4s(0, 3, 0);
            else a_.fsub_v4s(0, 3, 0);
        } else if (u.kind == UpInfo::Add) {
            a_.fadd_v4s(0, 1, 2);
        } else if (u.kind == UpInfo::Sub) {
            a_.fsub_v4s(0, 1, 2);
        } else {
            a_.fmul_v4s(0, 1, 2);
        }
        emit_vfix_out_reg(0, 0);
        return true;
    }
    void emit_up_compute_v(const Ins &in) {
        if (emit_up_arith_inline(in)) return;
        const void *fn = pick_up_compute_v(in.up);
        if (!fn) return;
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, in.hi);
        call_ptr(fn);
    }
    void emit_up_inline_commit(const Ins &in) {
        const unsigned target = in.up.target, mask = in.up.mask;
        if (target) {
            const std::uint32_t off = (target == static_cast<unsigned>(kAcc))
                                          ? kOffAcc
                                          : static_cast<std::uint32_t>(offsetof(Vu0Regs, vf) + target * 16u);
            if (mask == 0xFu) {
                a_.str_q_uoff(0, X19, off);
            } else {
                for (int i = 0; i < 4; ++i) {
                    if (!lane_bit(mask, i)) continue;
                    a_.umov_ws(W8, 0, static_cast<unsigned>(i));
                    a_.str_uoff(false, W8, X19, off + static_cast<std::uint32_t>(i * 4));
                }
            }
        }
        if (!in.up.sets_flags) return;
        // Inline vuops::flags(result, mask) + FlagPipe::set_mac.
        // Lane weights are masked at compile time so excluded lanes never set
        // a MAC bit; no runtime lane mask is needed.
        static const auto c_exp = vec_const(0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u);
        static const auto c_abs = vec_const(0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu);
        load_q_const(1, c_exp);
        a_.and_v(2, 0, 1);             // exp bits
        a_.dup_v4s(3, 31);             // zero
        a_.cmeq_v4s(2, 2, 3);          // exp == 0 (invalid lanes)
        const std::uint32_t w0 = (mask & 8u) ? 8u : 0u;
        const std::uint32_t w1 = (mask & 4u) ? 4u : 0u;
        const std::uint32_t w2 = (mask & 2u) ? 2u : 0u;
        const std::uint32_t w3 = (mask & 1u) ? 1u : 0u;
        load_q_const(4, vec_const(w0, w1, w2, w3));
        a_.and_v(2, 2, 4);             // invalid weights
        a_.cmgt_v4s(5, 3, 0);          // 0 > signed(x) -> negative lanes
        a_.and_v(5, 5, 4);
        a_.shl_v4s_imm(5, 5, 4);
        a_.orr_v(2, 2, 5);
        load_q_const(1, c_abs);
        a_.and_v(5, 0, 1);             // abs
        a_.cmeq_v4s(5, 5, 1);          // abs == 0x7FFFFFFF
        a_.and_v(5, 5, 4);
        a_.shl_v4s_imm(5, 5, 12);
        a_.orr_v(2, 2, 5);
        a_.addv_s4(6, 2);
        a_.umov_ws(W8, 6, 0);          // raw weighted mac bits
        if (defer_status_) {
            // Keep only MAC bits and the running OR of MAC bits; final r.mac
            // and sticky r.status are materialized in the epilogue.
            a_.mov_reg(false, W23, W8);
            a_.orr_reg(false, W24, W24, W8);
            a_.ldr_uoff(false, W10, X21, kOffFlMh);
            a_.mov_imm32(W11, 7u);
            a_.and_reg(false, W12, W10, W11);
            a_.add_imm(false, W10, W10, 1);
            a_.str_uoff(false, W10, X21, kOffFlMh);
            a_.add_reg(true, X14, X21, X12, 2, 0);
            a_.str_uoff(false, W22, X14, kOffFlMacTs);
            a_.str_uoff(false, W8, X14, kOffFlMacV);
            return;
        }
        a_.str_uoff(false, W8, X19, kOffMac);
        // status update: keep old bits 4..11 (including sticky bits 6,7,9),
        // set current cbits in bits 0,1,3, and accumulate cbits into bits 6,7,9.
        a_.ldr_uoff(false, W9, X19, kOffStatus);
        a_.mov_imm32(W10, 0xFF0u);
        a_.and_reg(false, W9, W9, W10);
        emit_cbits_from_mac(8, 10, 11);
        a_.orr_reg(false, W9, W9, W10);
        a_.orr_reg(false, W9, W9, W10, 6, 0);
        a_.str_uoff(false, W9, X19, kOffStatus);
        // FlagPipe::set_mac(mac, status)
        a_.ldr_uoff(false, W10, X21, kOffFlMh);
        a_.mov_imm32(W11, 7u);
        a_.and_reg(false, W12, W10, W11);
        a_.add_imm(false, W10, W10, 1);
        a_.str_uoff(false, W10, X21, kOffFlMh);
        a_.add_reg(true, X14, X21, X12, 2, 0);
        a_.str_uoff(false, W22, X14, kOffFlMacTs);
        a_.str_uoff(false, W8, X14, kOffFlMacV);
        a_.str_uoff(false, W9, X14, kOffFlStatusV);
    }

    void emit_up_compute(const Ins &in) {
        if (in.up.kind == UpInfo::Clip) {
            a_.mov_reg(true, X0, X19);
            a_.add_imm(true, X1, SP, static_cast<std::uint32_t>(lay_.tmpOff));
            a_.mov_imm32(W2, in.hi);
            call_ptr(reinterpret_cast<const void *>(&up_clip_compute));
            return;
        }
        const void *fn = pick_up_compute(in.up);
        if (!fn) return;
        a_.mov_reg(true, X0, X19);
        a_.add_imm(true, X1, SP, static_cast<std::uint32_t>(lay_.tmpOff));
        a_.mov_imm32(W2, in.hi);
        call_ptr(fn);
    }

    void emit_up_commit(const Ins &in, bool skip_compute, bool zero_flags) {
        if (in.up.kind == UpInfo::Nop) return;
        if (in.up.kind == UpInfo::Clip) {
            sync_fl_t();
            a_.mov_reg(true, X0, X19);
            a_.mov_reg(true, X1, X21);
            a_.add_imm(true, X2, SP, static_cast<std::uint32_t>(lay_.tmpOff));
            call_ptr(reinterpret_cast<const void *>(&up_clip_commit));
            return;
        }
        if (skip_compute) {
            if (zero_flags) {
                sync_fl_t();
                a_.mov_reg(true, X0, X19);
                a_.mov_reg(true, X1, X21);
                call_ptr(reinterpret_cast<const void *>(&up_flags_zero));
            }
            return;
        }
        sync_fl_t();
        a_.mov_reg(true, X0, X19);
        a_.mov_reg(true, X1, X21);
        a_.add_imm(true, X2, SP, static_cast<std::uint32_t>(lay_.tmpOff));
        a_.mov_imm32(W3, in.up.target);
        a_.mov_imm32(W4, in.up.mask);
        call_ptr(in.up.sets_flags ? reinterpret_cast<const void *>(&up_commit_f) : reinterpret_cast<const void *>(&up_commit_nf));
    }

    void emit_load_eff_vi(unsigned idx, unsigned wdst) {
        if (!idx) {
            a_.mov_reg(false, wdst, WZR);
            return;
        }
        a_.ldrh_uoff(W16, X19, kOffVi + idx * 2u);
        a_.ldrh_uoff(W17, SP, static_cast<std::uint32_t>(lay_.viSnapOff) + idx * 2u);
        a_.ldr_uoff(false, W18, SP, static_cast<std::uint32_t>(lay_.liveOff));
        a_.cmp_imm(false, W18, 0);
        a_.csel(false, wdst, W17, W16, NE, 0);
    }

    void emit_branch_cond(const Ins &in) {
        const unsigned it = (in.lo >> 16) & 15u, is = (in.lo >> 11) & 15u;
        const auto load_operand = [&](unsigned idx, unsigned wdst) {
            if (in.branch_hazard) emit_load_eff_vi(idx, wdst);
            else emit_ld_vi(idx, wdst);
        };
        switch (in.branch_op) {
        case 0x28: case 0x29:
            load_operand(is, W14);
            load_operand(it, W15);
            a_.cmp_reg(false, W14, W15);
            a_.cset(false, W16, in.branch_op == 0x28 ? EQ : NE);
            set_slot(lay_.pendOff, W16);
            break;
        default: {
            load_operand(is, W14);
            a_.sxth32(W14, W14);
            a_.cmp_imm(false, W14, 0);
            Cond c = LT;
            if (in.branch_op == 0x2D) c = GT;
            else if (in.branch_op == 0x2E) c = LE;
            else if (in.branch_op == 0x2F) c = GE;
            a_.cset(false, W16, c);
            set_slot(lay_.pendOff, W16);
            break;
        }
        }
    }

    void emit_snapshot_live(const Ins &in) {
        if (in.need_snap) {
            a_.ldr_q_uoff(0, X19, kOffVi);
            a_.ldr_q_uoff(1, X19, kOffVi + 16u);
            a_.str_q_uoff(0, SP, static_cast<std::uint32_t>(lay_.viSnapOff));
            a_.str_q_uoff(1, SP, static_cast<std::uint32_t>(lay_.viSnapOff) + 16u);
            set_slot_imm(lay_.liveOff, 1);
        } else {
            a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.liveOff));
        }
    }

    void emit_lower(const Ins &in) {
        switch (in.lc) {
        case Ins::None:
        case Ins::Noop:
            return;
        case Ins::Helper:
            emit_lower_call(in);
            return;
        case Ins::BranchCond:
            return; // pend already set before snapshot update
        case Ins::BranchUncond:
            set_slot_imm(lay_.pendOff, 1);
            if (in.branch_op == 0x21) emit_link((in.lo >> 16) & 15u, in.pc);
            return;
        case Ins::Jump: {
            const unsigned is = (in.lo >> 11) & 15u;
            emit_ld_vi(is, W16);
            a_.lsl_imm(false, W16, W16, 3);
            a_.mov_imm32(W17, mask_);
            a_.and_reg(false, W16, W16, W17);
            set_slot(lay_.jpcOff, W16);
            set_slot_imm(lay_.pendjOff, 1);
            if (in.branch_op == 0x25) emit_link((in.lo >> 16) & 15u, in.pc);
            return;
        }
        case Ins::ViAdd: case Ins::ViSub: case Ins::ViAnd: case Ins::ViOr: {
            const unsigned id = (in.lo >> 6) & 15u, is = (in.lo >> 11) & 15u, it = (in.lo >> 16) & 15u;
            emit_ld_vi(is, W14);
            emit_ld_vi(it, W15);
            if (in.lc == Ins::ViAdd) a_.add_reg(false, W14, W14, W15);
            else if (in.lc == Ins::ViSub) a_.sub_reg(false, W14, W14, W15);
            else if (in.lc == Ins::ViAnd) a_.and_reg(false, W14, W14, W15);
            else a_.orr_reg(false, W14, W14, W15);
            emit_st_vi(id, W14);
            return;
        }
        case Ins::ViAddImm5: {
            const unsigned it = (in.lo >> 16) & 15u, is = (in.lo >> 11) & 15u;
            const std::int32_t imm = static_cast<std::int32_t>(((in.lo >> 6) & 31u) << 27) >> 27;
            emit_ld_vi(is, W14);
            a_.mov_imm32(W15, static_cast<std::uint32_t>(imm));
            a_.add_reg(false, W14, W14, W15);
            emit_st_vi(it, W14);
            return;
        }
        case Ins::ViAddImm15: case Ins::ViSubImm15: {
            const unsigned it = (in.lo >> 16) & 15u, is = (in.lo >> 11) & 15u;
            const std::uint32_t imm15 = ((in.lo >> 10) & 0x7800u) | (in.lo & 0x7FFu);
            emit_ld_vi(is, W14);
            a_.mov_imm32(W15, imm15);
            if (in.lc == Ins::ViAddImm15) a_.add_reg(false, W14, W14, W15);
            else a_.sub_reg(false, W14, W14, W15);
            emit_st_vi(it, W14);
            return;
        }
        }
    }

    void emit_ins(const Ins &in, std::size_t idx) {
        // 1. pipeline timestamp (kept in W22, synced before helpers)
        a_.add_imm(false, W22, W22, 1);

        // 2. Q read flush/sync before upper execution
        if (in.qread_needed && in.qread != vu::kQOld) {
            sync_fl_t();
            a_.mov_reg(true, X0, X19);
            a_.mov_reg(true, X1, X21);
            call_ptr(in.qread == vu::kQNew ? reinterpret_cast<const void *>(&a64_fl_flush_q)
                                           : reinterpret_cast<const void *>(&a64_fl_sync_q));
        }

        // 3. Upper compute. Arithmetic/vector ops call a compute helper that
        // returns the vector in V0; the destination write and MAC/status/flag
        // pipeline update are emitted inline with compile-time target/mask.
        // If the lower op can observe the upper write, V0 is saved and the
        // inline commit runs after the lower op.
        bool up_skip_compute = false, up_zero_flags = false, up_combined = false, up_saved = false;
        const bool up_active = in.up.kind != UpInfo::Nop;
        if (up_active) {
            if (in.up.kind == UpInfo::Clip) {
                if (upper_can_combine(in)) {
                    emit_up_all_call(in);
                    up_combined = true;
                } else {
                    emit_up_compute(in);
                }
            } else if (in.up.sets_flags && in.up.mask == 0) {
                up_skip_compute = true;
                up_zero_flags = true;
            } else if (!in.up.sets_flags && (in.up.target == 0 || in.up.mask == 0)) {
                up_skip_compute = true;
            } else {
                emit_up_compute_v(in);
                if (upper_can_combine(in)) {
                    emit_up_inline_commit(in);
                    up_combined = true;
                } else {
                    a_.str_q_uoff(0, SP, static_cast<std::uint32_t>(lay_.tmpOff));
                    up_saved = true;
                }
            }
        }

        // 4. Branch condition (uses branch-VI delay snapshot from previous ins)
        if (in.lower_ran && in.lc == Ins::BranchCond) emit_branch_cond(in);

        // 5. Snapshot VI before lower writes (for next instruction's branch delay)
        emit_snapshot_live(in);

        // 6. Lower side effects
        if (in.hi_imm) {
            a_.mov_imm32(W16, in.lo & 0xFFFFFFFFu);
            a_.str_uoff(false, W16, X19, kOffI);
        } else {
            emit_lower(in);
        }

        // 7. Upper commit after the lower op when it could observe the upper
        // write (or the rare mask==0 flag update for a flag-setting op).
        if (up_active && !up_combined) {
            if (up_saved) {
                a_.ldr_q_uoff(0, SP, static_cast<std::uint32_t>(lay_.tmpOff));
                emit_up_inline_commit(in);
            } else if (in.up.kind == UpInfo::Clip) {
                emit_up_commit(in, up_skip_compute, up_zero_flags);
            } else if (up_zero_flags) {
                emit_up_commit(in, true, true);
            } else if (up_skip_compute) {
                // no-op (flags=false with vf0 destination or empty mask)
            }
        }

        // 8/9. Previous instruction ending/branch resolution. The previous
        // instruction's E bit ends the program after this instruction (its
        // delay slot); only after that check does the current instruction's E
        // bit arm ending for the next instruction.
        const std::uint32_t prev = (in.pc - 8u) & mask_;
        const int pidx = index_of(prev);
        const std::uint32_t after = (in.pc + 8u) & mask_;
        if (pidx >= 0) {
            const Ins &p = ins_[static_cast<std::size_t>(pidx)];
            if (p.ebit) {
                Label skip = a_.label();
                a_.ldr_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.endingOff));
                a_.cmp_imm(false, W16, 0);
                a_.b_cond(EQ, skip);
                // tpc expression of the E-bit instruction
                if (p.lower_ran && (p.lc == Ins::BranchCond || p.lc == Ins::BranchUncond)) {
                    Label use_target = a_.label(), done = a_.label();
                    a_.ldr_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.pendOff));
                    a_.mov_imm32(W17, after);
                    a_.cmp_imm(false, W16, 0);
                    a_.b_cond(NE, use_target);
                    a_.str_uoff(false, W17, X19, kOffTpc);
                    a_.b(done);
                    a_.bind(use_target);
                    a_.mov_imm32(W16, p.branch_target);
                    a_.str_uoff(false, W16, X19, kOffTpc);
                    a_.bind(done);
                } else if (p.lower_ran && p.lc == Ins::Jump) {
                    Label done = a_.label();
                    a_.ldr_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.pendjOff));
                    a_.cmp_imm(false, W16, 0);
                    a_.ldr_uoff(false, W17, SP, static_cast<std::uint32_t>(lay_.jpcOff));
                    a_.mov_imm32(W18, after);
                    a_.csel(false, W17, W17, W18, NE, 0);
                    a_.str_uoff(false, W17, X19, kOffTpc);
                    a_.bind(done);
                } else {
                    a_.mov_imm32(W16, after);
                    a_.str_uoff(false, W16, X19, kOffTpc);
                }
                a_.mov_reg(true, X0, X19);
                a_.mov_reg(true, X1, X21);
                call_ptr(reinterpret_cast<const void *>(&a64_fl_flush_q));
                a_.b(epilogue_);
                a_.bind(skip);
            }
        }
        if (in.ebit) set_slot_imm(lay_.endingOff, 1);
        if (pidx >= 0) {
            const Ins &p = ins_[static_cast<std::size_t>(pidx)];
            if (p.lower_ran && (p.lc == Ins::BranchCond || p.lc == Ins::BranchUncond)) {
                Label skip = a_.label();
                a_.ldr_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.pendOff));
                a_.cmp_imm(false, W16, 0);
                a_.b_cond(EQ, skip);
                a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.pendOff));
                if (has_pc(p.branch_target)) a_.b(label_of(p.branch_target));
                else {
                    // Branch target outside reachable set: chain through the dispatcher.
                    a_.mov_imm32(W16, p.branch_target);
                    a_.str_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.jpcOff));
                    a_.b(dispatch_);
                }
                a_.bind(skip);
            }
            if (p.lower_ran && p.lc == Ins::Jump) {
                Label skip = a_.label();
                a_.ldr_uoff(false, W16, SP, static_cast<std::uint32_t>(lay_.pendjOff));
                a_.cmp_imm(false, W16, 0);
                a_.b_cond(EQ, skip);
                a_.str_uoff(false, WZR, SP, static_cast<std::uint32_t>(lay_.pendjOff));
                a_.b(dispatch_);
                a_.bind(skip);
            }
        }

        // 10. Continue to next sequential instruction or chain out.
        const std::uint32_t next = (in.pc + 8u) & mask_;
        if (has_pc(next)) {
            const bool fallthrough = (idx + 1 < ins_.size() && ins_[idx + 1].pc == next);
            if (!fallthrough) a_.b(label_of(next));
        } else {
            emit_defer_materialize();
            a_.mov_reg(true, X0, X19);
            a_.mov_reg(true, X1, X21);
            a_.mov_imm32(W2, next);
            call_ptr(unit_ == 0 ? reinterpret_cast<const void *>(&a64_exit_interpret0)
                                : reinterpret_cast<const void *>(&a64_exit_interpret));
            a_.b(epilogue_done_);
        }
    }

    void emit_all() {
        labels_.resize(ins_.size());
        for (Label &l : labels_) l = a_.label();
        dispatch_ = a_.label();
        epilogue_ = a_.label();
        epilogue_done_ = a_.label();
        emit_prologue();
        for (std::size_t i = 0; i < ins_.size(); ++i) {
            a_.bind(labels_[i]);
            emit_ins(ins_[i], i);
        }
        a_.bind(dispatch_);
        emit_defer_materialize();
        a_.mov_reg(true, X0, X19);
        a_.mov_reg(true, X1, X21);
        a_.ldr_uoff(false, W2, SP, static_cast<std::uint32_t>(lay_.jpcOff));
        call_ptr(unit_ == 0 ? reinterpret_cast<const void *>(&a64_exit_interpret0)
                            : reinterpret_cast<const void *>(&a64_exit_interpret));
        a_.b(epilogue_done_);
        emit_epilogue();
        if (whole_) {
            while (a_.size() % 4u) a_.nop();
            a_.bind(table_label_);
            const std::uint32_t slots = (mask_ + 1u) >> 3;
            for (std::uint32_t slot = 0; slot < slots; ++slot) {
                const int idx = index_of(slot * 8u);
                if (idx >= 0) a_.emit_rel32(labels_[static_cast<std::size_t>(idx)], table_label_);
                else a_.emit32(0);
            }
        }
        while (a_.size() % 8u) a_.nop();
        for (const auto &[lab, val] : lit_pool_) {
            a_.bind(lab);
            a_.emit64(val);
        }
        while (a_.size() % 16u) a_.nop();
        for (const auto &[lab, bytes] : qlit_pool_) {
            a_.bind(lab);
            for (std::uint8_t b : bytes) a_.bytes.push_back(b);
        }
    }

    ProgramFn finish() {
        a_.finalize();
#if defined(__linux__)
        const long ps_raw = ::sysconf(_SC_PAGESIZE);
        const std::size_t page = ps_raw > 0 ? static_cast<std::size_t>(ps_raw) : 4096u;
        const std::size_t n = (a_.bytes.size() + page - 1u) & ~(page - 1u);
        void *mem = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return nullptr;
        std::memcpy(mem, a_.bytes.data(), a_.bytes.size());
        if (::mprotect(mem, n, PROT_READ | PROT_EXEC) != 0) {
            ::munmap(mem, n);
            return nullptr;
        }
        __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + n);
        return reinterpret_cast<ProgramFn>(mem);
#else
        return nullptr;
#endif
    }
};

} // namespace

static ProgramFn compile_unit(const std::uint8_t *code, std::uint32_t entry, std::uint32_t mask, std::uint32_t qmask, int unit) {
    if (!vu_arena_is_low()) return nullptr;
    try {
        VuA64Compiler c(code, entry, mask, qmask, unit);
        return c.compile();
    } catch (const std::exception &e) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "[vu-a64] compile failed: %s\n", e.what());
        }
        return nullptr;
    }
}
ProgramFn arm64_compile_vu(const std::uint8_t *code, std::uint32_t entry) {
    return compile_unit(code, entry, kMask, 1023u, 1);
}
ProgramFn arm64_compile_vu0(const std::uint8_t *code, std::uint32_t entry) {
    return compile_unit(code, entry, 4095u, 255u, 0);
}

static bool register_image_unit(const std::uint8_t *code,
                                const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges,
                                int unit) {
    if (!vu_arena_is_low() || !code) return false;
    try {
        const std::uint32_t mask = unit ? kMask : 4095u;
        const std::uint32_t qmask = unit ? 1023u : 255u;
        const std::uint32_t limit = mask + 1u;
        std::vector<std::uint32_t> pcs;
        std::vector<bool> valid(2048, false);
        for (const auto &[start, end_in] : ranges) {
            std::uint32_t a = start & ~7u;
            const std::uint32_t b = std::min<std::uint32_t>(end_in, limit);
            for (; a + 8u <= b; a += 8u) {
                const std::size_t at = a >> 3;
                if (!valid[at]) { valid[at] = true; pcs.push_back(a); }
            }
        }
        if (pcs.empty()) return false;
        std::sort(pcs.begin(), pcs.end());
        const std::size_t npcs = pcs.size();
        VuA64Compiler c(code, 0, mask, qmask, unit, std::move(pcs));
        const ProgramFn fn = c.compile();
        if (!fn) {
            std::fprintf(stderr, "[vu-a64] unit %d image with %zu instructions not supported\n", unit, npcs);
            return false;
        }
        // Register every entry offset whose reachable instructions are all
        // inside the compiled image; the generated function dispatches any
        // such entry at run time, so one compiled image serves them all.
        std::size_t keys = 0;
        for (std::uint32_t pc = 0; pc < limit; pc += 8u) {
            if (!valid[pc >> 3]) continue;
            const std::vector<std::uint32_t> rp = vu::reachable(code, mask, pc);
            bool covered = !rp.empty();
            for (std::uint32_t x : rp) {
                if ((x & 7u) || x >= limit || !valid[x >> 3]) { covered = false; break; }
            }
            if (!covered) continue;
            const std::uint64_t key = vu::program_key(code, rp, pc);
            if (unit) register_aot_key(key, fn);
            else register_aot_vu0_key(key, fn);
            ++keys;
        }
        if (!keys) std::fprintf(stderr, "[vu-a64] unit %d image compiled but has no registerable entry\n", unit);
        return keys > 0;
    } catch (const std::exception &e) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "[vu-a64] image compile failed: %s\n", e.what());
        }
        return false;
    }
}

bool arm64_register_vu_image(const std::uint8_t *code,
                             const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges) {
    return register_image_unit(code, ranges, 1);
}

bool arm64_register_vu0_image(const std::uint8_t *code,
                              const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges) {
    return register_image_unit(code, ranges, 0);
}

} // namespace ps2::vu::jit

#else

namespace ps2::vu::jit {
ProgramFn arm64_compile_vu(const std::uint8_t *, std::uint32_t) { return nullptr; }
ProgramFn arm64_compile_vu0(const std::uint8_t *, std::uint32_t) { return nullptr; }
bool arm64_register_vu_image(const std::uint8_t *, const std::vector<std::pair<std::uint32_t, std::uint32_t>> &) { return false; }
bool arm64_register_vu0_image(const std::uint8_t *, const std::vector<std::pair<std::uint32_t, std::uint32_t>> &) { return false; }
}

#endif
