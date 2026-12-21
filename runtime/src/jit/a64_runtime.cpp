// Bunshin64 — runtime for the project's AArch64 recompiler backend:
// on-device compilation, executable cache and the EE/R5900 helper ABI.
#include "a64_runtime.hpp"

#include "a64_abi.hpp"
#include "a64_codegen.hpp"
#include "vu_jit_a64.hpp"
#include "vu_extract.hpp"

#include "analysis.hpp"
#include "elf.hpp"
#include "r5900.hpp"
#include "snr2.hpp"

#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/mmi.hpp"
#include "ps2/fpu.hpp"
#include "ps2/vu.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace ps2::jit {

namespace {

using namespace ps2;
namespace a64abi = recomp::a64abi;
namespace a64cg = recomp::a64cg;

static bool g_a64_prof = false;
struct A64ProfCounts {
    std::atomic<std::uint64_t> t_start{0};
};
static A64ProfCounts g_prof_counts;

static constexpr std::uint32_t kMaxSamples = 65536;
static std::uint64_t g_samp_pc[kMaxSamples];
static std::uint32_t g_samp_tid[kMaxSamples];
static std::atomic<std::uint32_t> g_samp_n{0};

static void a64_sigprof(int, siginfo_t *, void *vctx) {
#if defined(__linux__) && defined(__aarch64__)
    auto *uc = static_cast<ucontext_t *>(vctx);
    const std::uint64_t pc = static_cast<std::uint64_t>(uc->uc_mcontext.pc);
    const std::uint32_t i = g_samp_n.fetch_add(1, std::memory_order_relaxed);
    if (i < kMaxSamples) {
        g_samp_pc[i] = pc;
        g_samp_tid[i] = static_cast<std::uint32_t>(::syscall(SYS_gettid));
    }
#endif
}

// ---- wrappers for the A64Helpers table ----
// All wrappers use only the C ABI subset documented in recomp/a64_abi.hpp.
static Cpu *C(void *p) { return static_cast<Cpu *>(p); }
static Reg128 *R(void *p) { return static_cast<Reg128 *>(p); }
static const Reg128 *CR(const void *p) { return static_cast<const Reg128 *>(p); }

static void h_bad_entry(void *c, std::uint32_t base) { bad_entry(*C(c), base); }
static std::uint32_t h_preempt(void *c) { return preempt(*C(c)) ? 1u : 0u; }
static void h_call(void *c, std::uint32_t target, std::uint32_t depth) { call(*C(c), target, depth); }
static void h_dispatch(void *c, std::uint32_t entry, std::uint32_t depth) { dispatch(*C(c), entry, depth); }
static std::uint32_t h_eret(void *c) { return eret(*C(c)); }
static void h_syscall(void *c, std::uint32_t pc) { syscall(*C(c), pc); }
static void h_breakpoint(void *c, std::uint32_t pc) { breakpoint(*C(c), pc); }
static void h_trap(void *c, std::uint32_t pc) { trap(*C(c), pc); }
static void h_stop(void *c, std::uint32_t pc, std::uint32_t op) {
    stop(*C(c), pc, recomp::name(static_cast<recomp::Op>(op)));
}
static void h_probe(void *c, std::uint32_t pc) { probe(*C(c), pc); }
static std::uint32_t h_field16(void *, std::uint32_t pc) { return ld16(pc); }
static void h_scene_step(void *vp) {
    Cpu &c = *C(vp);
    const std::uint32_t step = c.r[5].w[0];
    note_scene_delta(step);
    c.r[5].w[0] = scene_anim_step(c.r[4].w[0], step);
}
static void h_actor_step(void *vp) {
    Cpu &c = *C(vp);
    const std::uint32_t actor = c.r[18].w[0];
    const std::int32_t step = static_cast<std::int16_t>(ld16(actor + 156u));
    c.r[5].w[0] = anim_step_accum(actor, step);
}

static std::uint8_t h_slow_ld8(std::uint32_t a) { return slow_ld8(a); }
static std::uint16_t h_slow_ld16(std::uint32_t a) { return slow_ld16(a); }
static std::uint32_t h_slow_ld32(std::uint32_t a) { return slow_ld32(a); }
static std::uint64_t h_slow_ld64(std::uint32_t a) { return slow_ld64(a); }
static void h_slow_ld128(std::uint32_t a, void *out) { slow_ld128(a, *R(out)); }
static void h_slow_st8(std::uint32_t a, std::uint32_t v) { slow_st8(a, static_cast<std::uint8_t>(v)); }
static void h_slow_st16(std::uint32_t a, std::uint32_t v) { slow_st16(a, static_cast<std::uint16_t>(v)); }
static void h_slow_st32(std::uint32_t a, std::uint32_t v) { slow_st32(a, v); }
static void h_slow_st64(std::uint32_t a, std::uint64_t v) { slow_st64(a, v); }
static void h_slow_st128(std::uint32_t a, const void *v) { slow_st128(a, *CR(v)); }
static void h_ld128_reg(void *reg, std::uint32_t a) {
    if (reg) ld128(a, *R(reg));
    else { Reg128 tmp; ld128(a, tmp); }
}
static void h_st128_reg(const void *reg, std::uint32_t a) { st128(a, *CR(reg)); }
static void h_ldl(void *reg, std::uint32_t a) { ldl(*R(reg), a); }
static void h_ldr(void *reg, std::uint32_t a) { ldr(*R(reg), a); }
static void h_lwl(void *reg, std::uint32_t a) { lwl(*R(reg), a); }
static void h_lwr(void *reg, std::uint32_t a) { lwr(*R(reg), a); }
static void h_sdl(const void *reg, std::uint32_t a) { sdl(*CR(reg), a); }
static void h_sdr(const void *reg, std::uint32_t a) { sdr(*CR(reg), a); }
static void h_swl(const void *reg, std::uint32_t a) { swl(*CR(reg), a); }
static void h_swr(const void *reg, std::uint32_t a) { swr(*CR(reg), a); }

static std::uint32_t h_mfc0(void *c, std::uint32_t reg, std::uint32_t sel) { return mfc0(*C(c), reg, sel); }
static void h_mtc0(void *c, std::uint32_t reg, std::uint32_t value) { mtc0(*C(c), reg, value); }
static void h_set_interrupts(void *c, std::uint32_t on) { set_interrupts(*C(c), on != 0); }
static std::uint32_t h_cpcond0(void *c) { return cpcond0(*C(c)) ? 1u : 0u; }
static std::uint32_t h_vu0_busy(void *c) { return vu0_busy(*C(c)) ? 1u : 0u; }
static void h_vu0_wait(void *c) { vu0_wait(*C(c)); }
static std::uint32_t h_cfc1(void *c, std::uint32_t reg) { return cfc1(*C(c), reg); }
static void h_ctc1(void *c, std::uint32_t reg, std::uint32_t value) { ctc1(*C(c), reg, value); }
static std::uint32_t h_cfc2(void *c, std::uint32_t reg) { return cfc2(*C(c), reg); }
static void h_ctc2(void *c, std::uint32_t reg, std::uint32_t value) { ctc2(*C(c), reg, value); }
static void h_set_vi(void *c, std::uint32_t index, std::uint32_t value) { vu::set_vi(C(c)->vu0, index, value); }

static void h_fpu_op(void *vp, std::uint32_t op, std::uint32_t fd, std::uint32_t fs, std::uint32_t ft) {
    Cpu &c = *C(vp);
    switch (static_cast<a64abi::FpuOp>(op)) {
    case a64abi::FpuAddS: c.f[fd] = fp::add(c.f[fs], c.f[ft]); break;
    case a64abi::FpuSubS: c.f[fd] = fp::sub(c.f[fs], c.f[ft]); break;
    case a64abi::FpuMulS: c.f[fd] = fp::mul(c.f[fs], c.f[ft]); break;
    case a64abi::FpuDivS: fpu_div(c, fd, c.f[fs], c.f[ft]); break;
    case a64abi::FpuSqrtS: c.f[fd] = fp::sqrt(c.f[fs]); break;
    case a64abi::FpuAbsS: c.f[fd] = c.f[fs] & fp::kAbs; break;
    case a64abi::FpuMovS: c.f[fd] = c.f[fs]; break;
    case a64abi::FpuNegS: c.f[fd] = c.f[fs] ^ fp::kSign; break;
    case a64abi::FpuRsqrtS: fpu_rsqrt(c, fd, c.f[fs], c.f[ft]); break;
    case a64abi::FpuAddaS: c.facc = fp::add(c.f[fs], c.f[ft]); break;
    case a64abi::FpuSubaS: c.facc = fp::sub(c.f[fs], c.f[ft]); break;
    case a64abi::FpuMulaS: c.facc = fp::mul(c.f[fs], c.f[ft]); break;
    case a64abi::FpuMaddS: c.f[fd] = fp::add(c.facc, fp::mul(c.f[fs], c.f[ft])); break;
    case a64abi::FpuMsubS: c.f[fd] = fp::sub(c.facc, fp::mul(c.f[fs], c.f[ft])); break;
    case a64abi::FpuMaddaS: c.facc = fp::add(c.facc, fp::mul(c.f[fs], c.f[ft])); break;
    case a64abi::FpuMsubaS: c.facc = fp::sub(c.facc, fp::mul(c.f[fs], c.f[ft])); break;
    case a64abi::FpuCvtWS: c.f[fd] = fp::cvt_w_s(c.f[fs]); break;
    case a64abi::FpuCvtSW: c.f[fd] = fp::cvt_s_w(c.f[fs]); break;
    case a64abi::FpuMaxS: c.f[fd] = fp::max(c.f[fs], c.f[ft]); break;
    case a64abi::FpuMinS: c.f[fd] = fp::min(c.f[fs], c.f[ft]); break;
    case a64abi::FpuCF: fpu_compare(c, false); break;
    case a64abi::FpuCEq: fpu_compare(c, fp::key(c.f[fs]) == fp::key(c.f[ft])); break;
    case a64abi::FpuCLt: fpu_compare(c, fp::key(c.f[fs]) < fp::key(c.f[ft])); break;
    case a64abi::FpuCLe: fpu_compare(c, fp::key(c.f[fs]) <= fp::key(c.f[ft])); break;
    }
}

static void h_mmi_op(void *vp, std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e) {
    Cpu &c = *C(vp);
    Reg128 scratch;
    Reg128 &dest = a ? c.r[a] : scratch;
    const Reg128 &s = c.r[b];
    const Reg128 &t = c.r[d];
    switch (static_cast<a64abi::MmiOp>(op)) {
    case a64abi::MmiMult: mmi::mult(c, 0, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[0]; break;
    case a64abi::MmiMultu: mmi::multu(c, 0, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[0]; break;
    case a64abi::MmiMult1: mmi::mult(c, 1, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[1]; break;
    case a64abi::MmiMultu1: mmi::multu(c, 1, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[1]; break;
    case a64abi::MmiMadd: mmi::madd(c, 0, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[0]; break;
    case a64abi::MmiMaddu: mmi::maddu(c, 0, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[0]; break;
    case a64abi::MmiMadd1: mmi::madd(c, 1, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[1]; break;
    case a64abi::MmiMaddu1: mmi::maddu(c, 1, s.w[0], t.w[0]); if (a) c.r[a].d[0] = c.lo.d[1]; break;
    case a64abi::MmiDiv: mmi::div(c, 0, s.w[0], t.w[0]); break;
    case a64abi::MmiDivu: mmi::divu(c, 0, s.w[0], t.w[0]); break;
    case a64abi::MmiDiv1: mmi::div(c, 1, s.w[0], t.w[0]); break;
    case a64abi::MmiDivu1: mmi::divu(c, 1, s.w[0], t.w[0]); break;
    case a64abi::MmiPlzcw: mmi::plzcw(dest, s); break;
    case a64abi::MmiPmfhl: mmi::pmfhl(c, dest, e); break;
    case a64abi::MmiPmthl: mmi::pmthl(c, s); break;
    case a64abi::MmiPsllh: mmi::psllh(dest, t, e); break;
    case a64abi::MmiPsrlh: mmi::psrlh(dest, t, e); break;
    case a64abi::MmiPsrah: mmi::psrah(dest, t, e); break;
    case a64abi::MmiPsllw: mmi::psllw(dest, t, e); break;
    case a64abi::MmiPsrlw: mmi::psrlw(dest, t, e); break;
    case a64abi::MmiPsraw: mmi::psraw(dest, t, e); break;
#define MMI3(ID, NAME) case a64abi::ID: if (a) mmi::NAME(dest, s, t); break;
    MMI3(MmiPaddw, paddw) MMI3(MmiPsubw, psubw)
    MMI3(MmiPcgtw, pcgtw) MMI3(MmiPmaxw, pmaxw)
    MMI3(MmiPaddh, paddh) MMI3(MmiPsubh, psubh)
    MMI3(MmiPcgth, pcgth) MMI3(MmiPmaxh, pmaxh)
    MMI3(MmiPaddb, paddb) MMI3(MmiPsubb, psubb) MMI3(MmiPcgtb, pcgtb)
    MMI3(MmiPaddsw, paddsw) MMI3(MmiPsubsw, psubsw)
    MMI3(MmiPextlw, pextlw) MMI3(MmiPpacw, ppacw)
    MMI3(MmiPaddsh, paddsh) MMI3(MmiPsubsh, psubsh)
    MMI3(MmiPextlh, pextlh) MMI3(MmiPpach, ppach)
    MMI3(MmiPaddsb, paddsb) MMI3(MmiPsubsb, psubsb)
    MMI3(MmiPextlb, pextlb) MMI3(MmiPpacb, ppacb)
    MMI3(MmiPceqw, pceqw) MMI3(MmiPminw, pminw) MMI3(MmiPadsbh, padsbh)
    MMI3(MmiPceqh, pceqh) MMI3(MmiPminh, pminh) MMI3(MmiPceqb, pceqb)
    MMI3(MmiPadduw, padduw) MMI3(MmiPsubuw, psubuw) MMI3(MmiPextuw, pextuw)
    MMI3(MmiPadduh, padduh) MMI3(MmiPsubuh, psubuh) MMI3(MmiPextuh, pextuh)
    MMI3(MmiPaddub, paddub) MMI3(MmiPsubub, psubub) MMI3(MmiPextub, pextub)
    MMI3(MmiPsllvw, psllvw) MMI3(MmiPsrlvw, psrlvw) MMI3(MmiPsravw, psravw)
    MMI3(MmiPinth, pinth) MMI3(MmiPinteh, pinteh)
    MMI3(MmiPcpyld, pcpyld) MMI3(MmiPcpyud, pcpyud)
    MMI3(MmiPand, pand) MMI3(MmiPxor, pxor) MMI3(MmiPor, por) MMI3(MmiPnor, pnor)
#undef MMI3
#define MMI2(ID, NAME) case a64abi::ID: if (a) mmi::NAME(dest, t); break;
    MMI2(MmiPext5, pext5) MMI2(MmiPpac5, ppac5)
    MMI2(MmiPabsw, pabsw) MMI2(MmiPabsh, pabsh)
    MMI2(MmiPexeh, pexeh) MMI2(MmiPrevh, prevh) MMI2(MmiPexew, pexew)
    MMI2(MmiProt3w, prot3w) MMI2(MmiPexch, pexch) MMI2(MmiPcpyh, pcpyh) MMI2(MmiPexcw, pexcw)
#undef MMI2
    case a64abi::MmiQfsrv: if (a) mmi::qfsrv(dest, s, t, c.sa); break;
    case a64abi::MmiPmaddw: mmi::pmaddw(c, dest, s, t, false); break;
    case a64abi::MmiPmsubw: mmi::pmaddw(c, dest, s, t, true); break;
    case a64abi::MmiPmadduw: mmi::pmadduw(c, dest, s, t); break;
    case a64abi::MmiPmultw: mmi::pmultw(c, dest, s, t); break;
    case a64abi::MmiPmultuw: mmi::pmultuw(c, dest, s, t); break;
    case a64abi::MmiPmulth: mmi::pmulth(c, dest, s, t, 0); break;
    case a64abi::MmiPmaddh: mmi::pmulth(c, dest, s, t, 1); break;
    case a64abi::MmiPmsubh: mmi::pmulth(c, dest, s, t, 2); break;
    case a64abi::MmiPhmadh: mmi::phmadh(c, dest, s, t, false); break;
    case a64abi::MmiPhmsbh: mmi::phmadh(c, dest, s, t, true); break;
    case a64abi::MmiPdivw: mmi::pdivw(c, s, t); break;
    case a64abi::MmiPdivuw: mmi::pdivuw(c, s, t); break;
    case a64abi::MmiPdivbw: mmi::pdivbw(c, s, t); break;
    case a64abi::MmiPmfhi: if (a) c.r[a] = c.hi; break;
    case a64abi::MmiPmflo: if (a) c.r[a] = c.lo; break;
    case a64abi::MmiPmthi: c.hi = s; break;
    case a64abi::MmiPmtlo: c.lo = s; break;
    }
}

static std::uint32_t vu_lane_val(Cpu &c, std::uint32_t packed) {
    return c.vu0.vf[(packed >> 2) & 31u].w[packed & 3u];
}

static void h_vu0_op(void *vp, std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e, std::uint32_t f) {
    Cpu &c = *C(vp);
    auto &v = c.vu0;
    using enum a64abi::Vu0Op;
    switch (static_cast<a64abi::Vu0Op>(op)) {
    case VuAddbc: vu::addbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuSubbc: vu::subbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMaddbc: vu::maddbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMsubbc: vu::msubbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMaxbc: vu::maxbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMinibc: vu::minibc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMulbc: vu::mulbc(v, a, b, d, vu_lane_val(c, e)); break;
    case VuMulq: vu::mulbc(v, a, b, d, v.q); break;
    case VuMaxi: vu::maxbc(v, a, b, d, v.i); break;
    case VuMuli: vu::mulbc(v, a, b, d, v.i); break;
    case VuMinii: vu::minibc(v, a, b, d, v.i); break;
    case VuAddq: vu::addbc(v, a, b, d, v.q); break;
    case VuMaddq: vu::maddbc(v, a, b, d, v.q); break;
    case VuAddi: vu::addbc(v, a, b, d, v.i); break;
    case VuMaddi: vu::maddbc(v, a, b, d, v.i); break;
    case VuSubq: vu::subbc(v, a, b, d, v.q); break;
    case VuMsubq: vu::msubbc(v, a, b, d, v.q); break;
    case VuSubi: vu::subbc(v, a, b, d, v.i); break;
    case VuMsubi: vu::msubbc(v, a, b, d, v.i); break;
    case VuAdd: vu::add(v, a, b, d, e); break;
    case VuMadd: vu::madd(v, a, b, d, e); break;
    case VuMul: vu::mul(v, a, b, d, e); break;
    case VuMax: vu::max(v, a, b, d, e); break;
    case VuSub: vu::sub(v, a, b, d, e); break;
    case VuMsub: vu::msub(v, a, b, d, e); break;
    case VuMini: vu::mini(v, a, b, d, e); break;
    case VuOpmsub: vu::opmsub(v, b, d, e); break;
    case VuViadd: vu::set_vi(v, a, v.vi[b] + v.vi[d]); break;
    case VuVisub: vu::set_vi(v, a, v.vi[b] - v.vi[d]); break;
    case VuViaddi: vu::set_vi(v, a, v.vi[b] + static_cast<std::int32_t>(f)); break;
    case VuViand: vu::set_vi(v, a, v.vi[b] & v.vi[d]); break;
    case VuVior: vu::set_vi(v, a, v.vi[b] | v.vi[d]); break;
    case VuVcallms: vcallms(c, a); break;
    case VuVcallmsr: vcallms(c, v.cmsar0 * 8u); break;
    case VuAddabc: vu::addabc(v, a, b, vu_lane_val(c, e)); break;
    case VuSubabc: vu::subabc(v, a, b, vu_lane_val(c, e)); break;
    case VuMaddabc: vu::maddabc(v, a, b, vu_lane_val(c, e)); break;
    case VuMsubabc: vu::msubabc(v, a, b, vu_lane_val(c, e)); break;
    case VuMulabc: vu::mulabc(v, a, b, vu_lane_val(c, e)); break;
    case VuMulaq: vu::mulabc(v, a, b, v.q); break;
    case VuMulai: vu::mulabc(v, a, b, v.i); break;
    case VuAddaq: vu::addabc(v, a, b, v.q); break;
    case VuMaddaq: vu::maddabc(v, a, b, v.q); break;
    case VuAddai: vu::addabc(v, a, b, v.i); break;
    case VuMaddai: vu::maddabc(v, a, b, v.i); break;
    case VuSubaq: vu::subabc(v, a, b, v.q); break;
    case VuMsubaq: vu::msubabc(v, a, b, v.q); break;
    case VuSubai: vu::subabc(v, a, b, v.i); break;
    case VuMsubai: vu::msubabc(v, a, b, v.i); break;
    case VuAdda: vu::adda(v, a, b, d); break;
    case VuMadda: vu::madda(v, a, b, d); break;
    case VuMula: vu::mula(v, a, b, d); break;
    case VuSuba: vu::suba(v, a, b, d); break;
    case VuMsuba: vu::msuba(v, a, b, d); break;
    case VuOpmula: vu::opmula(v, b, d); break;
    case VuItOf0: vu::itof(v, a, b, d, 0); break;
    case VuItOf4: vu::itof(v, a, b, d, 4); break;
    case VuItOf12: vu::itof(v, a, b, d, 12); break;
    case VuItOf15: vu::itof(v, a, b, d, 15); break;
    case VuFtoI0: vu::ftoi(v, a, b, d, 0); break;
    case VuFtoI4: vu::ftoi(v, a, b, d, 4); break;
    case VuFtoI12: vu::ftoi(v, a, b, d, 12); break;
    case VuFtoI15: vu::ftoi(v, a, b, d, 15); break;
    case VuAbs: vu::abs(v, a, b, d); break;
    case VuMove: vu::move(v, a, b, d); break;
    case VuMr32: vu::mr32(v, a, b, d); break;
    case VuClip: vu::clip(v, b, d); break;
    case VuLqi: {
        const std::uint32_t idx = v.vi[d];
        lqc2_vu(c, a, b, idx);
        vu::set_vi(v, d, idx + 1u);
        break;
    }
    case VuSqi: {
        const std::uint32_t idx = v.vi[d];
        sqc2_vu(c, a, b, idx);
        vu::set_vi(v, d, idx + 1u);
        break;
    }
    case VuLqd: {
        const std::uint32_t idx = v.vi[d] - 1u;
        vu::set_vi(v, d, idx);
        lqc2_vu(c, a, b, idx);
        break;
    }
    case VuSqd: {
        const std::uint32_t idx = v.vi[d] - 1u;
        vu::set_vi(v, d, idx);
        sqc2_vu(c, a, b, idx);
        break;
    }
    case VuDiv: vu::div(v, v.vf[b].w[e & 3u], v.vf[d].w[f & 3u]); break;
    case VuSqrt: vu::sqrt(v, v.vf[d].w[e & 3u]); break;
    case VuRsqrt: vu::rsqrt(v, v.vf[b].w[e & 3u], v.vf[d].w[f & 3u]); break;
    case VuVmtir: vu::set_vi(v, d, v.vf[b].w[e & 3u]); break;
    case VuVmfir: vu::mfir(v, a, b, d); break;
    case VuVilwr: {
        std::uint16_t val = 0;
        __builtin_memcpy(&val, vu0_data() + vu0_addr(v.vi[b]) + 4u * e, 2);
        vu::set_vi(v, d, val);
        break;
    }
    case VuViswr: {
        for (int k = 0; k < 4; ++k)
            if (vu::lane(a, k)) {
                const std::uint32_t val = v.vi[b];
                __builtin_memcpy(vu0_data() + vu0_addr(v.vi[d]) + 4u * k, &val, 4);
            }
        break;
    }
    case VuRnext:
        v.r = vu::rand_next(v.r);
        vu::apply(v, a, b, [&](int) { return v.r | fp::kOne; });
        break;
    case VuRget:
        vu::apply(v, a, b, [&](int) { return v.r | fp::kOne; });
        break;
    case VuRinit: v.r = v.vf[b].w[e & 3u] & 0x7FFFFFu; break;
    case VuRxor: v.r = (v.r ^ v.vf[b].w[e & 3u]) & 0x7FFFFFu; break;
    }
}

static void h_lqc2_vu(void *c, std::uint32_t dest, std::uint32_t ft, std::uint32_t vi) {
    lqc2_vu(*C(c), dest, ft, vi);
}
static void h_sqc2_vu(void *c, std::uint32_t dest, std::uint32_t fs, std::uint32_t vi) {
    sqc2_vu(*C(c), dest, fs, vi);
}
static void h_vcallms(void *c, std::uint32_t addr) { vcallms(*C(c), addr); }

a64abi::A64Helpers make_helpers() {
    a64abi::A64Helpers h{};
    h.ram = g_ram;
    h.spr = g_spr;
    h.bad_entry = &h_bad_entry;
    h.preempt = &h_preempt;
    h.call_fn = &h_call;
    h.dispatch_fn = &h_dispatch;
    h.eret_fn = &h_eret;
    h.syscall_fn = &h_syscall;
    h.breakpoint_fn = &h_breakpoint;
    h.trap_fn = &h_trap;
    h.stop_fn = &h_stop;
    h.probe_fn = &h_probe;
    h.field16_fn = &h_field16;
    h.slow_ld8 = &h_slow_ld8;
    h.slow_ld16 = &h_slow_ld16;
    h.slow_ld32 = &h_slow_ld32;
    h.slow_ld64 = &h_slow_ld64;
    h.slow_ld128 = &h_slow_ld128;
    h.slow_st8 = &h_slow_st8;
    h.slow_st16 = &h_slow_st16;
    h.slow_st32 = &h_slow_st32;
    h.slow_st64 = &h_slow_st64;
    h.slow_st128 = &h_slow_st128;
    h.ld128_reg = &h_ld128_reg;
    h.st128_reg = &h_st128_reg;
    h.ldl_fn = &h_ldl;
    h.ldr_fn = &h_ldr;
    h.lwl_fn = &h_lwl;
    h.lwr_fn = &h_lwr;
    h.sdl_fn = &h_sdl;
    h.sdr_fn = &h_sdr;
    h.swl_fn = &h_swl;
    h.swr_fn = &h_swr;
    h.mfc0_fn = &h_mfc0;
    h.mtc0_fn = &h_mtc0;
    h.set_interrupts_fn = &h_set_interrupts;
    h.cpcond0_fn = &h_cpcond0;
    h.vu0_busy_fn = &h_vu0_busy;
    h.vu0_wait_fn = &h_vu0_wait;
    h.cfc1_fn = &h_cfc1;
    h.ctc1_fn = &h_ctc1;
    h.cfc2_fn = &h_cfc2;
    h.ctc2_fn = &h_ctc2;
    h.set_vi_fn = &h_set_vi;
    h.fpu_op = &h_fpu_op;
    h.mmi_op = &h_mmi_op;
    h.vu0_op = &h_vu0_op;
    h.lqc2_vu_fn = &h_lqc2_vu;
    h.sqc2_vu_fn = &h_sqc2_vu;
    h.vcallms_fn = &h_vcallms;
    h.scene_step_fn = &h_scene_step;
    h.actor_step_fn = &h_actor_step;
    return h;
}

static a64abi::A64Helpers g_helpers = make_helpers();

struct JitModuleStore {
    std::string name;
    std::vector<ps2::UnitInfo> units;
    std::vector<std::uint32_t> checks;
};

struct LazyObject {
    a64cg::CompiledProgram program;
    void *mem = nullptr;
    std::size_t map_size = 0;
};

struct JitState {
    void *code_mem = nullptr;
    std::size_t code_map_size = 0;
    a64cg::CompiledProgram program;
    std::vector<ps2::UnitInfo> main_units;
    std::vector<std::unique_ptr<JitModuleStore>> module_stores;
    std::vector<ps2::ModuleInfo> modules;
    std::vector<std::unique_ptr<LazyObject>> lazy_objects;
    std::uint32_t lazy_seq = 0;
};

static JitState g_jit;

static std::string env_dir(const char *name) {
    const char *v = std::getenv(name);
    return v && *v ? std::string(v) : std::string();
}

static std::vector<std::uint32_t> read_entries_file(const std::string &path, std::map<std::string, std::vector<std::uint32_t>> &modules) {
    std::vector<std::uint32_t> main;
    std::ifstream f(path);
    std::string token;
    while (f >> token) {
        if (token.empty() || token[0] == '#') continue;
        const auto colon = token.find(':');
        try {
            if (colon == std::string::npos)
                main.push_back(static_cast<std::uint32_t>(std::stoul(token, nullptr, 16)));
            else
                modules[token.substr(0, colon)].push_back(static_cast<std::uint32_t>(std::stoul(token.substr(colon + 1), nullptr, 16)));
        } catch (...) {}
    }
    return main;
}

static std::set<std::uint32_t> dynamic_sites(const recomp::Links &links) {
    std::set<std::uint32_t> out;
    for (const auto &[at, link] : links)
        if (link.kind == recomp::Fix::Jump && link.external) out.insert(at);
    return out;
}

static std::vector<std::uint32_t> window_entries(const recomp::Image &image, const recomp::Program &program, std::uint32_t base, std::uint32_t size) {
    std::vector<std::uint32_t> seeds;
    for (std::uint32_t pc = program.base; pc < program.end; pc += 4) {
        if (!program.is_code(pc)) continue;
        const recomp::Insn i = recomp::decode(*image.word(pc), pc);
        const recomp::Flow f = recomp::flow(i.op);
        if (f != recomp::Flow::Jump && f != recomp::Flow::Call) continue;
        const std::uint32_t t = i.jump_target();
        if (t - base < size) seeds.push_back(t);
    }
    for (const auto &segment : image.segments())
        for (std::size_t offset = 0; offset + 4 <= segment.bytes.size(); offset += 4) {
            const std::uint32_t value = *image.word(segment.address + static_cast<std::uint32_t>(offset));
            if (value - base < size) seeds.push_back(value);
        }
    std::sort(seeds.begin(), seeds.end());
    seeds.erase(std::unique(seeds.begin(), seeds.end()), seeds.end());
    return seeds;
}

static std::vector<std::pair<std::uint32_t, std::uint32_t>> checks_for_window(const recomp::Snr2Module &o, const recomp::Program &program) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
    auto collect = [&](bool only_functions) {
        for (std::uint32_t at = 0; at + 4 <= o.size; at += 4) {
            if (!program.is_code(o.base + at)) continue;
            if (only_functions && !program.functions.count(o.base + at)) continue;
            std::uint32_t word = 0;
            std::memcpy(&word, o.bytes.data() + at, 4);
            words.emplace_back(at, word);
        }
    };
    collect(true);
    if (words.size() < 8) { words.clear(); collect(false); }
    constexpr std::size_t kMaxChecks = 256;
    if (words.size() <= kMaxChecks) return words;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> checks;
    checks.reserve(kMaxChecks);
    for (std::size_t k = 0; k < kMaxChecks; ++k) {
        const std::size_t at = k * (words.size() - 1) / (kMaxChecks - 1);
        if (checks.empty() || checks.back().first != words[at].first) checks.push_back(words[at]);
    }
    return checks;
}

struct OverlayFile { std::string name; std::uint32_t base; std::vector<std::uint8_t> bytes; };

static std::uint32_t crc32_ieee(const std::vector<std::uint8_t> &data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::uint8_t b : data) {
        crc ^= b;
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static std::vector<std::pair<std::uint32_t, std::uint32_t>> elf_empty_exec_windows(const std::string &elf_path) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    std::ifstream f(elf_path, std::ios::binary);
    if (!f) return out;
    std::vector<std::uint8_t> d{std::istreambuf_iterator<char>(f), {}};
    auto u16 = [&](std::size_t o) -> std::uint32_t { return o + 2 <= d.size() ? (d[o] | (d[o + 1] << 8)) : 0; };
    auto u32 = [&](std::size_t o) -> std::uint32_t {
        return o + 4 <= d.size() ? (d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (static_cast<std::uint32_t>(d[o + 3]) << 24)) : 0;
    };
    if (d.size() < 52 || std::memcmp(d.data(), "\x7f" "ELF\x01\x01", 6) != 0) return out;
    const std::uint32_t phoff = u32(28);
    const std::uint32_t phentsize = u16(42), phnum = u16(44);
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t ph = phoff + i * phentsize;
        if (ph + 32 > d.size()) break;
        const std::uint32_t type = u32(ph), vaddr = u32(ph + 8), filesz = u32(ph + 16), memsz = u32(ph + 20), flags = u32(ph + 24);
        if (type == 1 && filesz == 0 && (flags & 1u) && memsz) out.emplace_back(vaddr, memsz);
    }
    return out;
}

static int payload_prologues(const std::vector<std::uint8_t> &b) {
    int n = 0;
    for (std::size_t at = 0; at + 4 <= b.size(); at += 4) {
        std::uint32_t w = 0;
        std::memcpy(&w, b.data() + at, 4);
        if ((w & 0xFFFF8000u) == 0x27BD8000u || (w & 0xFFFF8000u) == 0x67BD8000u) ++n;
    }
    return n;
}

// Reproduces scripts/payloads.py: PRG files from the disc that look like code
// payloads become overlay images for the code windows in the ELF.
static void add_payload_overlays(const std::string &elf_path, const std::string &prg_dir, std::vector<OverlayFile> &out) {
    std::error_code ec;
    if (prg_dir.empty() || !std::filesystem::is_directory(prg_dir, ec)) return;
    const auto windows = elf_empty_exec_windows(elf_path);
    if (windows.empty()) return;
    std::set<std::string> have;
    for (const auto &o : out) have.insert(o.name);
    std::vector<std::filesystem::path> paths;
    for (const auto &e : std::filesystem::directory_iterator(prg_dir, ec))
        if (e.is_regular_file()) paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());
    for (const auto &path : paths) {
        std::ifstream in(path, std::ios::binary);
        if (!in) continue;
        std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
        if (bytes.size() < 0x400u || (bytes.size() & 3u)) continue;
        if (payload_prologues(bytes) < 8) continue;
        std::uint32_t base = 0;
        for (const auto &[vaddr, memsz] : windows) {
            if (memsz >= bytes.size()) { base = vaddr & ~3u; break; }
        }
        if (!base) continue;
        char name[64];
        std::snprintf(name, sizeof name, "%08X_%08X", base, crc32_ieee(bytes));
        if (have.count(name)) continue;
        OverlayFile o;
        o.name = name;
        o.base = base;
        o.bytes = std::move(bytes);
        out.push_back(std::move(o));
        have.insert(o.name);
    }
}

static std::vector<OverlayFile> read_overlay_dir(const std::string &dir) {
    std::vector<OverlayFile> out;
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return out;
    std::vector<std::filesystem::path> paths;
    for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file()) paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());
    for (const auto &path : paths) {
        const std::string file = path.filename().string();
        if (file.size() < 6 || file.substr(file.size() - 4) != ".bin") continue;
        const auto underscore = file.find('_');
        if (underscore == std::string::npos) continue;
        const std::string base_s = file.substr(0, underscore);
        if (base_s.empty() || base_s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) continue;
        std::ifstream in(path, std::ios::binary);
        std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
        if (bytes.size() < 0x400u || (bytes.size() & 3u)) continue;
        OverlayFile o;
        try { o.base = static_cast<std::uint32_t>(std::stoul(base_s, nullptr, 16)); } catch (...) { continue; }
        o.name = file.substr(0, file.size() - 4);
        o.bytes = std::move(bytes);
        out.push_back(std::move(o));
    }
    return out;
}

// ---- A64 code cache (on-device recompilation result) ----
//
// The compiled code contains two absolute pointers per translated unit (the
// helpers table and the unit's entry map). They are emitted as fixed 4-word
// MOVZ/MOVK sequences; the cache records their offsets and rewrites them when
// the image is mapped into a process. Everything else is PC-relative or
// embedded in the unit entry table.

constexpr char kCacheMagic[8] = {'N', 'U', 'N', 'R', 'A', '6', '4', 'C'};
constexpr std::uint32_t kCacheVersion = 3;
constexpr std::uint64_t kCacheHeaderBytes = 4096;

struct CacheHeader {
    char magic[8];
    std::uint32_t version;
    std::uint32_t header_bytes;
    std::uint64_t key;
    std::uint64_t code_size;
    std::uint64_t code_map_size;
    std::uint64_t meta_offset;
    std::uint64_t meta_size;
    std::uint64_t main_units;
    std::uint64_t modules;
};
static_assert(sizeof(CacheHeader) <= kCacheHeaderBytes, "cache header too large");

struct ByteWriter {
    std::vector<std::uint8_t> b;
    void raw(const void *p, std::size_t n) {
        const auto *q = static_cast<const std::uint8_t *>(p);
        b.insert(b.end(), q, q + n);
    }
    void u16(std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    }
    void str(const std::string &v) {
        u32(static_cast<std::uint32_t>(v.size()));
        raw(v.data(), v.size());
    }
};

struct ByteReader {
    const std::uint8_t *p;
    std::size_t n;
    std::size_t at = 0;
    ByteReader(const std::uint8_t *p_in, std::size_t n_in) : p(p_in), n(n_in) {}
    void need(std::size_t k) const {
        if (k > n - at) throw std::runtime_error("a64 cache: truncated metadata");
    }
    void raw(void *out, std::size_t k) {
        need(k);
        std::memcpy(out, p + at, k);
        at += k;
    }
    std::uint16_t u16() {
        std::uint8_t v[2];
        raw(v, 2);
        return static_cast<std::uint16_t>(v[0] | (v[1] << 8));
    }
    std::uint32_t u32() {
        std::uint8_t v[4];
        raw(v, 4);
        return static_cast<std::uint32_t>(v[0]) | (static_cast<std::uint32_t>(v[1]) << 8) |
               (static_cast<std::uint32_t>(v[2]) << 16) | (static_cast<std::uint32_t>(v[3]) << 24);
    }
    std::uint64_t u64() {
        std::uint8_t v[8];
        raw(v, 8);
        std::uint64_t out = 0;
        for (int i = 0; i < 8; ++i) out |= static_cast<std::uint64_t>(v[i]) << (i * 8);
        return out;
    }
    std::string str() {
        const std::uint32_t len = u32();
        if (len > (1u << 20)) throw std::runtime_error("a64 cache: bad string");
        need(len);
        std::string out(reinterpret_cast<const char *>(p + at), len);
        at += len;
        return out;
    }
};

static void write_unit(ByteWriter &w, const a64cg::Unit &u) {
    w.u32(u.base);
    w.u32(u.size);
    w.u32(u.function_offset);
    w.u32(u.helpers_reloc);
    w.u32(u.entries_reloc);
    const std::size_t words = u.size / 4u;
    std::uint32_t count = 0;
    for (std::size_t i = 0; i < words; ++i) if (u.entries[i]) ++count;
    w.u32(count);
    for (std::size_t i = 0; i < words; ++i)
        if (u.entries[i]) { w.u32(static_cast<std::uint32_t>(i)); w.u16(u.entries[i]); }
}

static a64cg::Unit read_unit(ByteReader &r) {
    a64cg::Unit u;
    u.base = r.u32();
    u.size = r.u32();
    u.function_offset = r.u32();
    u.helpers_reloc = r.u32();
    u.entries_reloc = r.u32();
    const std::uint32_t count = r.u32();
    if (u.size < 4 || (u.size & 3u) || u.size > (1u << 20)) throw std::runtime_error("a64 cache: bad unit size");
    const std::size_t words = u.size / 4u;
    u.entries = std::make_unique<std::uint16_t[]>(words);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t idx = r.u32();
        const std::uint16_t id = r.u16();
        if (idx >= words) throw std::runtime_error("a64 cache: bad entry index");
        u.entries[idx] = id;
    }
    return u;
}

static void write_module(ByteWriter &w, const a64cg::Module &m) {
    w.str(m.name);
    w.u32(m.fixed_base);
    w.u32(m.size);
    w.u32(static_cast<std::uint32_t>(m.checks.size()));
    for (const auto &[at, value] : m.checks) { w.u32(at); w.u32(value); }
    w.u32(static_cast<std::uint32_t>(m.units.size()));
    for (const auto &u : m.units) write_unit(w, u);
}

static a64cg::Module read_module(ByteReader &r) {
    a64cg::Module m;
    m.name = r.str();
    m.fixed_base = r.u32();
    m.size = r.u32();
    const std::uint32_t checks = r.u32();
    if (checks > (1u << 20)) throw std::runtime_error("a64 cache: bad checks");
    m.checks.reserve(checks);
    for (std::uint32_t i = 0; i < checks; ++i) {
        const std::uint32_t at = r.u32(), value = r.u32();
        m.checks.emplace_back(at, value);
    }
    const std::uint32_t units = r.u32();
    if (units > 65536) throw std::runtime_error("a64 cache: bad unit count");
    m.units.reserve(units);
    for (std::uint32_t i = 0; i < units; ++i) m.units.push_back(read_unit(r));
    return m;
}

static std::uint64_t hash_update(std::uint64_t h, const void *data, std::size_t n) {
    const auto *p = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static std::uint64_t hash_file(std::uint64_t h, const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        static const char missing[] = "<missing>";
        return hash_update(h, missing, sizeof missing - 1);
    }
    hash_update(h, "<file>", 6);
    char buf[65536];
    while (f) {
        f.read(buf, sizeof buf);
        const std::streamsize n = f.gcount();
        if (n > 0) h = hash_update(h, buf, static_cast<std::size_t>(n));
    }
    return h;
}

static std::uint64_t hash_dir(std::uint64_t h, const std::string &dir, bool bin_only) {
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) {
        static const char missing[] = "<nodir>";
        return hash_update(h, missing, sizeof missing - 1);
    }
    std::vector<std::filesystem::path> paths;
    for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file()) {
            if (bin_only && e.path().extension() != ".bin") continue;
            paths.push_back(e.path());
        }
    std::sort(paths.begin(), paths.end());
    for (const auto &p : paths) {
        std::string name = p.filename().string();
        h = hash_update(h, name.data(), name.size());
        h = hash_file(h, p.string());
    }
    return h;
}

static std::uint64_t input_key(const std::string &elf, const std::string &overlays,
                               const std::string &payloads, const std::string &entries) {
    std::uint64_t h = 1469598103934665603ull;
    static const char tag[] = "NUN-A64-CACHE-V2";
    h = hash_update(h, tag, sizeof tag - 1);
    h = hash_file(h, elf);
    h = hash_file(h, entries);
    h = hash_dir(h, overlays, true);
    h = hash_dir(h, payloads, false);
    return h;
}

// Generated recompiler artifacts live in Documents/NUN Recomp/recomp on the
// shared storage so players can inspect/back them up and mod game files.
// Fall back to the old private internal directory only when shared storage is
// unavailable.
static std::string ensure_recomp_root(const std::string &base, const std::string &internal) {
    std::error_code ec;
    if (!base.empty()) {
        const std::string r = base + "/recomp";
        std::filesystem::create_directories(r, ec);
        if (std::filesystem::is_directory(r, ec)) return r;
    }
    if (!internal.empty()) {
        const std::string r = internal + "/recomp";
        std::filesystem::create_directories(r, ec);
        if (std::filesystem::is_directory(r, ec)) return r;
    }
    return base.empty() ? (internal + "/recomp") : (base + "/recomp");
}

static std::string cache_dir_for(const std::string &base, const std::string &internal) {
    if (const char *v = std::getenv("PS2_A64_CACHE_DIR")) if (*v) return v;
    return ensure_recomp_root(base, internal) + "/a64cache";
}

static std::string payload_dir_for(const std::string &base, const std::string &internal) {
    std::error_code ec;
    if (!base.empty() && std::filesystem::is_directory(base + "/recomp/payloads", ec))
        return base + "/recomp/payloads";
    if (!internal.empty() && std::filesystem::is_directory(internal + "/prg/PRG", ec))
        return internal + "/prg/PRG";
    if (!base.empty() && std::filesystem::is_directory(base + "/prg/PRG", ec))
        return base + "/prg/PRG";
    return "";
}

static std::string cache_path_for(const std::string &dir, std::uint64_t key) {
    char name[64];
    std::snprintf(name, sizeof name, "a64_%016llx.bin", static_cast<unsigned long long>(key));
    return dir + "/" + name;
}

static bool cache_header_valid(const std::string &path, std::uint64_t key) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    CacheHeader h{};
    const bool ok = std::fread(&h, 1, sizeof h, f) == sizeof h;
    long long file_size = -1;
    if (ok) {
        std::fseek(f, 0, SEEK_END);
        file_size = std::ftell(f);
    }
    std::fclose(f);
    if (!ok) return false;
    if (std::memcmp(h.magic, kCacheMagic, sizeof h.magic) != 0 || h.version != kCacheVersion ||
        h.header_bytes != kCacheHeaderBytes || h.key != key || h.code_size == 0 ||
        (h.code_map_size & 4095u) || h.code_map_size < h.code_size ||
        h.meta_offset != kCacheHeaderBytes + h.code_map_size || h.meta_size == 0)
        return false;
    return file_size >= 0 && h.meta_offset + h.meta_size <= static_cast<std::uint64_t>(file_size);
}

static bool save_cache(const std::string &path, std::uint64_t key, const a64cg::CompiledProgram &program) {
    if (path.empty() || program.code.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    ByteWriter meta;
    meta.u32(static_cast<std::uint32_t>(program.main_units.size()));
    for (const auto &u : program.main_units) write_unit(meta, u);
    meta.u32(static_cast<std::uint32_t>(program.modules.size()));
    for (const auto &m : program.modules) write_module(meta, m);

    constexpr std::uint64_t page = 4096;
    const std::uint64_t code_size = program.code.size();
    const std::uint64_t code_map_size = (code_size + page - 1u) & ~(page - 1u);
    CacheHeader header{};
    std::memcpy(header.magic, kCacheMagic, sizeof header.magic);
    header.version = kCacheVersion;
    header.header_bytes = static_cast<std::uint32_t>(kCacheHeaderBytes);
    header.key = key;
    header.code_size = code_size;
    header.code_map_size = code_map_size;
    header.meta_offset = kCacheHeaderBytes + code_map_size;
    header.meta_size = meta.b.size();
    header.main_units = program.main_units.size();
    header.modules = program.modules.size();

    std::vector<std::uint8_t> header_bytes(static_cast<std::size_t>(kCacheHeaderBytes), 0);
    std::memcpy(header_bytes.data(), &header, sizeof header);
    std::vector<std::uint8_t> pad(static_cast<std::size_t>(code_map_size - code_size), 0);

    const std::string tmp = path + ".tmp";
    bool ok = false;
    if (std::FILE *f = std::fopen(tmp.c_str(), "wb")) {
        ok = std::fwrite(header_bytes.data(), 1, header_bytes.size(), f) == header_bytes.size();
        ok = ok && std::fwrite(program.code.data(), 1, code_size, f) == code_size;
        if (ok && !pad.empty()) ok = std::fwrite(pad.data(), 1, pad.size(), f) == pad.size();
        ok = ok && std::fwrite(meta.b.data(), 1, meta.b.size(), f) == meta.b.size();
        if (ok) ok = std::fflush(f) == 0;
        ok = std::fclose(f) == 0 && ok;
    }
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    // Keep only the current cache image.
    if (std::filesystem::is_directory(parent, ec)) {
        const std::string keep = std::filesystem::path(path).filename().string();
        for (const auto &e : std::filesystem::directory_iterator(parent, ec))
            if (e.is_regular_file()) {
                const std::string name = e.path().filename().string();
                if (name.rfind("a64_", 0) == 0 && name != keep) std::filesystem::remove(e.path(), ec);
            }
    }
    return true;
}

static void write_fixed_mov_imm64(std::uint8_t *dst, unsigned rd, std::uint64_t v) {
    auto movz = [](unsigned r, std::uint32_t imm16, unsigned shift) -> std::uint32_t {
        return 0xD2800000u | (((shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (r & 31u);
    };
    auto movk = [](unsigned r, std::uint32_t imm16, unsigned shift) -> std::uint32_t {
        return 0xF2800000u | (((shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (r & 31u);
    };
    const std::uint32_t words[4] = {
            movz(rd, static_cast<std::uint32_t>(v & 0xFFFFu), 0),
            movk(rd, static_cast<std::uint32_t>((v >> 16) & 0xFFFFu), 16),
            movk(rd, static_cast<std::uint32_t>((v >> 32) & 0xFFFFu), 32),
            movk(rd, static_cast<std::uint32_t>((v >> 48) & 0xFFFFu), 48),
    };
    std::memcpy(dst, words, sizeof words);
}

static void install_program(a64cg::CompiledProgram &&compiled, void *mem, std::size_t map_size) {
    g_jit.code_mem = mem;
    g_jit.code_map_size = map_size;
    g_jit.program = std::move(compiled);
    g_jit.program.code.clear();
    g_jit.program.code.shrink_to_fit();

    g_jit.main_units.clear();
    for (const auto &u : g_jit.program.main_units) {
        ps2::UnitInfo info{};
        info.base = u.base;
        info.size = u.size;
        info.function = reinterpret_cast<ps2::UnitFn>(static_cast<std::uint8_t *>(mem) + u.function_offset);
        info.entries = u.entries.get();
        g_jit.main_units.push_back(info);
    }
    ps2::register_units(g_jit.main_units.data(), static_cast<std::uint32_t>(g_jit.main_units.size()));

    g_jit.module_stores.clear();
    g_jit.modules.clear();
    for (auto &m : g_jit.program.modules) {
        auto store = std::make_unique<JitModuleStore>();
        store->name = m.name;
        store->units.reserve(m.units.size());
        for (const auto &u : m.units) {
            ps2::UnitInfo info{};
            info.base = u.base;
            info.size = u.size;
            info.function = reinterpret_cast<ps2::UnitFn>(static_cast<std::uint8_t *>(mem) + u.function_offset);
            info.entries = u.entries.get();
            store->units.push_back(info);
        }
        store->checks.reserve(m.checks.size() * 2);
        for (const auto &[at, value] : m.checks) { store->checks.push_back(at); store->checks.push_back(value); }
        g_jit.module_stores.push_back(std::move(store));
    }
    g_jit.modules.reserve(g_jit.module_stores.size());
    for (const auto &store : g_jit.module_stores) {
        ps2::ModuleInfo info{};
        info.name = store->name.c_str();
        const auto &src = g_jit.program.modules[g_jit.modules.size()];
        info.fixed_base = src.fixed_base;
        info.size = src.size;
        info.checks = store->checks.data();
        info.check_count = static_cast<std::uint32_t>(src.checks.size());
        info.units = store->units.data();
        info.count = static_cast<std::uint32_t>(store->units.size());
        g_jit.modules.push_back(info);
    }
    if (!g_jit.modules.empty()) ps2::register_modules(g_jit.modules.data(), static_cast<std::uint32_t>(g_jit.modules.size()));
}

static bool load_cache(const std::string &path, std::uint64_t key) {
    if (!cache_header_valid(path, key)) return false;
    const auto t0 = std::chrono::steady_clock::now();
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    CacheHeader h{};
    bool ok = std::fread(&h, 1, sizeof h, f) == sizeof h;
    if (ok) ok = std::fseek(f, static_cast<long>(h.meta_offset), SEEK_SET) == 0;
    std::vector<std::uint8_t> meta;
    if (ok) {
        meta.resize(static_cast<std::size_t>(h.meta_size));
        ok = std::fread(meta.data(), 1, meta.size(), f) == meta.size();
    }
    std::fclose(f);
    if (!ok) return false;

#if defined(__linux__)
    const std::size_t map_size = static_cast<std::size_t>(h.code_map_size);
    void *mem = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        std::fprintf(stderr, "[a64] cache mmap(%zu) failed: %s\n", map_size, std::strerror(errno));
        return false;
    }
    auto unmap = [&] { ::munmap(mem, map_size); };
    f = std::fopen(path.c_str(), "rb");
    if (!f) { unmap(); return false; }
    const bool rd_ok = std::fseek(f, static_cast<long>(kCacheHeaderBytes), SEEK_SET) == 0 &&
                       std::fread(mem, 1, static_cast<std::size_t>(h.code_size), f) == h.code_size;
    std::fclose(f);
    if (!rd_ok) { unmap(); return false; }
    auto *code = static_cast<std::uint8_t *>(mem);
    try {
        ByteReader r(meta.data(), meta.size());
        a64cg::CompiledProgram prog;
        const std::uint32_t main_n = r.u32();
        if (main_n > (1u << 20)) throw std::runtime_error("bad main units");
        prog.main_units.reserve(main_n);
        for (std::uint32_t i = 0; i < main_n; ++i) prog.main_units.push_back(read_unit(r));
        const std::uint32_t mod_n = r.u32();
        if (mod_n > (1u << 20)) throw std::runtime_error("bad modules");
        prog.modules.reserve(mod_n);
        for (std::uint32_t i = 0; i < mod_n; ++i) prog.modules.push_back(read_module(r));

        const std::uint64_t helpers_addr = reinterpret_cast<std::uint64_t>(&g_helpers);
        auto patch_unit = [&](const a64cg::Unit &u) {
            if (static_cast<std::uint64_t>(u.helpers_reloc) + 16u > h.code_size ||
                static_cast<std::uint64_t>(u.entries_reloc) + 16u > h.code_size)
                throw std::runtime_error("reloc out of range");
            write_fixed_mov_imm64(code + u.helpers_reloc, 23, helpers_addr);
            write_fixed_mov_imm64(code + u.entries_reloc, 21,
                                   reinterpret_cast<std::uint64_t>(u.entries.get()));
        };
        for (const auto &u : prog.main_units) patch_unit(u);
        for (const auto &m : prog.modules) for (const auto &u : m.units) patch_unit(u);
        if (::mprotect(mem, map_size, PROT_READ | PROT_EXEC) != 0) {
            std::fprintf(stderr, "[a64] cache mprotect RX failed: %s\n", std::strerror(errno));
            unmap();
            return false;
        }
        __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + map_size);
        install_program(std::move(prog), mem, map_size);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "[a64] loaded cache %s (%llu bytes code) in %.0f ms\n",
                     std::filesystem::path(path).filename().string().c_str(),
                     static_cast<unsigned long long>(h.code_size), ms);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[a64] cache load failed: %s\n", e.what());
        unmap();
        return false;
    }
#else
    return false;
#endif
}

// ---- VU1/VU0 microcode recovery (from the user's own ELF) ----
// The shared extractor finds VIF MPG clusters in the executable and groups
// contiguous VU code blocks into images. No game bytes are embedded.

static bool write_vu_images(const std::string &elf_path, const std::string &out_root) {
    if (elf_path.empty() || out_root.empty()) return false;
    std::ifstream in(elf_path, std::ios::binary);
    if (!in) return false;
    std::vector<std::uint8_t> elf{std::istreambuf_iterator<char>(in), {}};
    const auto images = recomp::vu_extract::from_elf(elf);
    if (images.empty()) return false;
    ByteWriter w;
    w.raw("NUNVUIMG", 8);
    w.u32(1);
    w.u32(static_cast<std::uint32_t>(images.size()));
    for (const auto &img : images) {
        w.u32(static_cast<std::uint32_t>(img.blocks.size()));
        for (const auto &b : img.blocks) {
            w.u32(b.addr);
            w.u32(static_cast<std::uint32_t>(b.bytes.size()));
            w.raw(b.bytes.data(), b.bytes.size());
        }
    }
    std::error_code ec;
    const std::string dir = out_root;
    std::filesystem::create_directories(dir, ec);
    const std::string path = dir + "/vu_images.bin";
    // If the extracted file is already current (mods to the ELF change it),
    // avoid touching it so manual inspection/timestamps stay stable.
    if (std::FILE *old = std::fopen(path.c_str(), "rb")) {
        std::fseek(old, 0, SEEK_END);
        const long old_size = std::ftell(old);
        std::fseek(old, 0, SEEK_SET);
        bool same = old_size == static_cast<long>(w.b.size());
        if (same) {
            std::vector<std::uint8_t> have(w.b.size());
            if (std::fread(have.data(), 1, have.size(), old) == have.size() && std::memcmp(have.data(), w.b.data(), have.size()) == 0) {
                std::fclose(old);
                return true;
            }
        }
        std::fclose(old);
    }
    const std::string tmp = path + ".tmp";
    bool ok = false;
    if (std::FILE *f = std::fopen(tmp.c_str(), "wb")) {
        ok = std::fwrite(w.b.data(), 1, w.b.size(), f) == w.b.size();
        if (ok) ok = std::fflush(f) == 0;
        ok = std::fclose(f) == 0 && ok;
    }
    if (!ok) { std::remove(tmp.c_str()); return false; }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
    std::size_t nblocks = 0;
    for (const auto &img : images) nblocks += img.blocks.size();
    std::fprintf(stderr, "[a64] VU1 images extracted: %zu images, %zu blocks\n", images.size(), nblocks);
    return true;
}

static bool register_vu_images(const std::string &path) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<std::uint8_t> data;
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz > 0 && sz < (64 << 20)) {
        data.resize(static_cast<std::size_t>(sz));
        if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
    }
    std::fclose(f);
    if (data.size() < 16 || std::memcmp(data.data(), "NUNVUIMG", 8) != 0) return false;
    ByteReader r(data.data() + 8, data.size() - 8);
    try {
        const std::uint32_t ver = r.u32();
        if (ver != 1) return false;
        const std::uint32_t n = r.u32();
        if (n == 0 || n > 512) return false;
        const auto t0 = std::chrono::steady_clock::now();
        std::size_t ok_images = 0;
        unsigned ok_vu0 = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t nb = r.u32();
            if (nb == 0 || nb > 256) throw std::runtime_error("bad VU image");
            std::vector<std::uint8_t> code(16384, 0);
            std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
            for (std::uint32_t k = 0; k < nb; ++k) {
                const std::uint32_t addr = r.u32(), len = r.u32();
                if (addr + len > code.size()) throw std::runtime_error("bad VU block");
                r.raw(code.data() + addr, len);
                ranges.emplace_back(addr, addr + len);
            }
            if (ps2::vu::jit::arm64_register_vu_image(code.data(), ranges)) ++ok_images;
            bool fits_vu0 = true;
            for (const auto &r : ranges) if (r.second > 4096u) fits_vu0 = false;
            if (fits_vu0) {
                std::vector<std::uint8_t> code0(code.begin(), code.begin() + 4096);
                if (ps2::vu::jit::arm64_register_vu0_image(code0.data(), ranges)) ++ok_vu0;
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "[a64] VU AOT precompiled %zu/%u VU1 images, %u VU0 candidates in %.0f ms\n", ok_images, n, ok_vu0, ms);
        return ok_images > 0 || ok_vu0 > 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[a64] VU image load failed: %s\n", e.what());
        return false;
    }
}

static a64cg::CompiledProgram compile_program(const std::string &elf_path, const std::string &overlay_dir,
                                              const std::string &payload_dir, const std::string &entries_path) {
    using namespace recomp;
    const auto t_start = std::chrono::steady_clock::now();
    Image image = Image::load(elf_path);
    const Links imports = snr2_imports(image);
    std::map<std::string, std::vector<std::uint32_t>> entry_modules;
    std::vector<std::uint32_t> main_entries;
    if (!entries_path.empty()) main_entries = read_entries_file(entries_path, entry_modules);
    Program program = analyse(image, main_entries, dynamic_sites(imports));

    // Keep all analysis objects alive until compile() returns.
    std::deque<Image> overlay_images;
    std::deque<Program> overlay_programs;
    std::vector<OverlayFile> overlays = read_overlay_dir(overlay_dir);
    if (!payload_dir.empty()) add_payload_overlays(elf_path, payload_dir, overlays);

    // Same order as recomp/main.cpp: analyse the windows first, collect the
    // program addresses they call/jump to, and re-analyse the program with
    // those targets as entries (0x1FC230 and friends are only reachable
    // through JAL/J from overlay code).
    std::set<std::uint32_t> called_out;
    for (const OverlayFile &o : overlays) {
        Snr2Module mod;
        mod.name = o.name;
        mod.bytes = o.bytes;
        mod.size = static_cast<std::uint32_t>(o.bytes.size());
        mod.base = o.base;
        mod.code_begin = 0;
        mod.code_end = mod.size;
        overlay_images.push_back(Image::raw(o.base, o.bytes, {0, static_cast<std::uint32_t>(o.bytes.size())}));
        std::vector<std::uint32_t> seeds = window_entries(image, program, o.base, mod.size);
        if (const auto it = entry_modules.find(o.name); it != entry_modules.end())
            seeds.insert(seeds.end(), it->second.begin(), it->second.end());
        overlay_programs.push_back(analyse(overlay_images.back(), seeds, {}));
        const Program &op = overlay_programs.back();
        for (std::uint32_t pc = o.base; pc < o.base + mod.size; pc += 4) {
            if (!op.is_code(pc)) continue;
            const Insn i = decode(*overlay_images.back().word(pc), pc);
            const Flow f = flow(i.op);
            const std::uint32_t t = i.jump_target();
            if ((f == Flow::Jump || f == Flow::Call) && t >= program.base && t < program.end && !program.entries.count(t))
                called_out.insert(t);
        }
    }
    if (!called_out.empty()) {
        std::vector<std::uint32_t> seeds = main_entries;
        seeds.insert(seeds.end(), called_out.begin(), called_out.end());
        program = analyse(image, seeds, dynamic_sites(imports));
        std::fprintf(stderr, "[a64] %zu program entry points called from code windows\n", called_out.size());
    }
    // Indirect targets stored in overlay/payload data (function pointer tables)
    // and generic function boundaries (after return/jump delay slots, save-ra
    // prologues) become dispatch entries, so dynamic calls never need a lazy
    // 16 KB module in the middle of gameplay.
    std::set<std::uint32_t> extra_main;
    for (const OverlayFile &o : overlays) {
        for (std::size_t at = 0; at + 4 <= o.bytes.size(); at += 4) {
            std::uint32_t v = 0;
            std::memcpy(&v, o.bytes.data() + at, 4);
            if (v >= program.base && v < program.end && (v & 3u) == 0 && program.is_code(v))
                extra_main.insert(v);
        }
    }
    for (std::uint32_t v : extra_main) program.entries.insert(v);

    std::vector<Translation> translations;
    translations.reserve(1 + overlays.size());
    translations.push_back(Translation{&image, &program, imports.empty() ? nullptr : &imports, "", false, "", 0, {}});
    for (std::size_t k = 0; k < overlays.size(); ++k) {
        const OverlayFile &o = overlays[k];
        const Program &op = overlay_programs[k];
        Snr2Module mod;
        mod.name = o.name;
        mod.bytes = o.bytes;
        mod.size = static_cast<std::uint32_t>(o.bytes.size());
        mod.base = o.base;
        translations.push_back(Translation{&overlay_images[k], &overlay_programs[k], nullptr, "m_" + o.name + "_", false, o.name, mod.size,
                                           checks_for_window(mod, op), true, o.base});
    }

    a64cg::CompiledProgram compiled = a64cg::compile(translations, reinterpret_cast<std::uint64_t>(&g_helpers));
    const auto t_end = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    std::fprintf(stderr, "[a64] generated %zu main units + %zu windows, %zu bytes code in %.0f ms\n",
                 compiled.main_units.size(), compiled.modules.size(), compiled.code.size(), ms);
    return compiled;
}

static bool install_compiled(a64cg::CompiledProgram &&compiled) {
    const std::size_t map_size = (compiled.code.size() + 4095u) & ~std::size_t(4095u);
    if (!map_size) return false;
#if defined(__linux__)
    void *mem = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        std::fprintf(stderr, "[a64] mmap(%zu) failed: %s\n", map_size, std::strerror(errno));
        return false;
    }
    std::memcpy(mem, compiled.code.data(), compiled.code.size());
    if (::mprotect(mem, map_size, PROT_READ | PROT_EXEC) != 0) {
        std::fprintf(stderr, "[a64] mprotect RX failed: %s\n", std::strerror(errno));
        ::munmap(mem, map_size);
        return false;
    }
    __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + map_size);
    install_program(std::move(compiled), mem, map_size);
    return true;
#else
    // Non-Linux hosts are not supported by the A64 runtime.
    return false;
#endif
}

} // namespace

bool a64_lazy_compile(std::uint32_t pc) {
    using namespace recomp;
    if (g_jit.lazy_objects.size() > 4096) return false;
    if (pc < 0x1000u || (pc & 3u) || pc + 4u > kRamSize) return false;
    constexpr std::uint32_t kSliceBits = 14;
    constexpr std::uint32_t kSliceSize = 1u << kSliceBits;
    const std::uint32_t base = pc & ~(kSliceSize - 1u);
    if (base + kSliceSize > kRamSize) return false;
    try {
        std::vector<std::uint8_t> bytes(kSliceSize);
        std::memcpy(bytes.data(), g_ram + base, kSliceSize);
        Image image = Image::raw(base, bytes, {0, kSliceSize});
        const std::uint32_t seed = pc;
        Program program = analyse(image, std::vector<std::uint32_t>{seed}, {});
        if (!program.is_code(pc) || !program.entries.count(pc)) {
            std::fprintf(stderr, "[a64] lazy: no code at 0x%08X\n", pc);
            return false;
        }
        Snr2Module mod;
        mod.name = "lazy";
        mod.bytes = bytes;
        mod.size = kSliceSize;
        mod.base = base;
        mod.code_begin = 0;
        mod.code_end = kSliceSize;
        auto checks = checks_for_window(mod, program);
        const std::uint32_t seq = ++g_jit.lazy_seq;
        char name[48];
        std::snprintf(name, sizeof name, "lazy_%08X_%u", base, seq);
        std::vector<Translation> translations;
        translations.push_back(Translation{&image, &program, nullptr, std::string("m_") + name + "_", false, name,
                                           kSliceSize, checks, true, base});
        auto object = std::make_unique<LazyObject>();
        object->program = a64cg::compile(translations, reinterpret_cast<std::uint64_t>(&g_helpers));
        const std::size_t code_size = object->program.code.size();
        if (!code_size) return false;
        const long page_raw = ::sysconf(_SC_PAGESIZE);
        const std::size_t page = page_raw > 0 ? static_cast<std::size_t>(page_raw) : 4096u;
        const std::size_t map_size = (code_size + page - 1u) & ~(page - 1u);
        void *mem = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            std::fprintf(stderr, "[a64] lazy mmap(%zu) failed: %s\n", map_size, std::strerror(errno));
            return false;
        }
        std::memcpy(mem, object->program.code.data(), code_size);
        if (::mprotect(mem, map_size, PROT_READ | PROT_EXEC) != 0) {
            std::fprintf(stderr, "[a64] lazy mprotect RX failed: %s\n", std::strerror(errno));
            ::munmap(mem, map_size);
            return false;
        }
        __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + map_size);
        object->mem = mem;
        object->map_size = map_size;
        object->program.code.clear();
        object->program.code.shrink_to_fit();

        for (auto &m : object->program.modules) {
            auto store = std::make_unique<JitModuleStore>();
            store->name = m.name;
            store->units.reserve(m.units.size());
            for (const auto &u : m.units) {
                ps2::UnitInfo info{};
                info.base = u.base;
                info.size = u.size;
                info.function = reinterpret_cast<ps2::UnitFn>(static_cast<std::uint8_t *>(mem) + u.function_offset);
                info.entries = u.entries.get();
                store->units.push_back(info);
            }
            store->checks.reserve(m.checks.size() * 2);
            for (const auto &[at, value] : m.checks) {
                store->checks.push_back(at);
                store->checks.push_back(value);
            }
            g_jit.module_stores.push_back(std::move(store));
            ps2::ModuleInfo info{};
            info.name = g_jit.module_stores.back()->name.c_str();
            info.fixed_base = m.fixed_base;
            info.size = m.size;
            info.checks = g_jit.module_stores.back()->checks.data();
            info.check_count = static_cast<std::uint32_t>(m.checks.size());
            info.units = g_jit.module_stores.back()->units.data();
            info.count = static_cast<std::uint32_t>(m.units.size());
            g_jit.modules.push_back(info);
        }
        if (g_jit.modules.empty()) return false;
        ps2::register_modules(g_jit.modules.data(), static_cast<std::uint32_t>(g_jit.modules.size()));
        std::fprintf(stderr, "[a64] lazy compiled 0x%08X..0x%08X (%zu bytes code, %zu modules)\n",
                     base, base + kSliceSize, code_size, g_jit.modules.size());
        g_jit.lazy_objects.push_back(std::move(object));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[a64] lazy compile at 0x%08X failed: %s\n", pc, e.what());
        return false;
    }
}

bool a64_boot() {
    if (g_jit.code_mem) return true;
    g_a64_prof = std::getenv("PS2_A64_PROFILE") != nullptr;
    if (g_a64_prof) {
        std::thread([] {
#if defined(__linux__)
            struct sigaction sa{};
            sa.sa_sigaction = a64_sigprof;
            sa.sa_flags = SA_SIGINFO | SA_RESTART;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGPROF, &sa, nullptr);
            itimerval tv{};
            tv.it_interval.tv_usec = 1000;
            tv.it_value.tv_usec = 1000;
            setitimer(ITIMER_PROF, &tv, nullptr);
#endif
            const std::string spath = env_dir("PS2_APP_FILES_DIR") + "/a64samples.txt";
            {
                std::ofstream sf(spath, std::ios::binary | std::ios::trunc);
                if (sf) {
                    std::ifstream maps("/proc/self/maps");
                    sf << "# maps\n" << maps.rdbuf() << "# jit " << reinterpret_cast<std::uintptr_t>(g_jit.code_mem)
                       << " " << g_jit.code_map_size << "\n# samples\n";
                }
            }
            std::uint32_t dumped = 0;
            std::vector<std::uint32_t> dumped_tids;
            static auto last = std::chrono::steady_clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(3));
                {
                    const std::uint32_t n = std::min(g_samp_n.load(std::memory_order_relaxed), kMaxSamples);
                    if (n > dumped) {
                        std::ofstream sf(spath, std::ios::binary | std::ios::app);
                        char line[64];
                        for (; dumped < n; ++dumped) {
                            std::snprintf(line, sizeof line, "%llx %u\n",
                                          static_cast<unsigned long long>(g_samp_pc[dumped]), g_samp_tid[dumped]);
                            sf << line;
                        }
                        if (dumped >= kMaxSamples) g_samp_n.store(0, std::memory_order_relaxed);
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(now - last).count();
                last = now;
                (void)dt;
            }
        }).detach();
    }
    namespace fs = std::filesystem;
    const std::string base = env_dir("PS2_APP_FILES_DIR");
    const std::string internal = env_dir("PS2_INTERNAL_FILES_DIR");
    std::string elf = base.empty() ? std::string() : base + "/SLES_556.05";
    if (elf.empty() || !fs::is_regular_file(elf)) {
        if (!internal.empty() && fs::is_regular_file(internal + "/SLES_556.05")) elf = internal + "/SLES_556.05";
    }
    if (elf.empty() || !fs::is_regular_file(elf)) {
        std::fprintf(stderr, "[a64] boot ELF not found (PS2_APP_FILES_DIR=%s)\n", base.c_str());
        return false;
    }
    std::string overlays;
    for (const std::string &root : {internal, base}) {
        if (root.empty()) continue;
        if (fs::is_directory(root + "/overlays")) { overlays = root + "/overlays"; break; }
    }
    std::string payloads = payload_dir_for(base, internal);
    std::string entries;
    for (const std::string &root : {internal, base}) {
        if (root.empty()) continue;
        if (fs::is_regular_file(root + "/entries.txt")) { entries = root + "/entries.txt"; break; }
    }
    const std::uint64_t key = input_key(elf, overlays, payloads, entries);
    const std::string cache_dir = cache_dir_for(base, internal);
    const std::string cache_path = cache_path_for(cache_dir, key);
    {
        const std::string root = ensure_recomp_root(base, internal);
        write_vu_images(elf, root + "/vuaot");
    }
    if (load_cache(cache_path, key)) return true;
    try {
        a64cg::CompiledProgram compiled = compile_program(elf, overlays, payloads, entries);
        if (save_cache(cache_path, key, compiled))
            std::fprintf(stderr, "[a64] cache saved: %s\n", cache_path.c_str());
        return install_compiled(std::move(compiled));
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[a64] compilation failed: %s\n", e.what());
        return false;
    }
}

bool a64_precompile(const std::string &public_dir, const std::string &internal_dir) {
    namespace fs = std::filesystem;
    std::string elf = public_dir.empty() ? std::string() : public_dir + "/SLES_556.05";
    if (elf.empty() || !fs::is_regular_file(elf)) {
        if (!internal_dir.empty() && fs::is_regular_file(internal_dir + "/SLES_556.05"))
            elf = internal_dir + "/SLES_556.05";
    }
    if (elf.empty() || !fs::is_regular_file(elf)) {
        std::fprintf(stderr, "[a64] precompile: boot ELF not found\n");
        return false;
    }
    std::string overlays;
    for (const std::string &root : {internal_dir, public_dir}) {
        if (root.empty()) continue;
        if (fs::is_directory(root + "/overlays")) { overlays = root + "/overlays"; break; }
    }
    std::string payloads = payload_dir_for(public_dir, internal_dir);
    std::string entries;
    for (const std::string &root : {internal_dir, public_dir}) {
        if (root.empty()) continue;
        if (fs::is_regular_file(root + "/entries.txt")) { entries = root + "/entries.txt"; break; }
    }
    const std::uint64_t key = input_key(elf, overlays, payloads, entries);
    const std::string cache_dir = cache_dir_for(public_dir, internal_dir);
    const std::string cache_path = cache_path_for(cache_dir, key);
    const std::string recomp_root = ensure_recomp_root(public_dir, internal_dir);
    write_vu_images(elf, recomp_root + "/vuaot");
    if (cache_header_valid(cache_path, key)) {
        std::fprintf(stderr, "[a64] precompile: cache already up to date (%s)\n", cache_path.c_str());
        return true;
    }
    try {
        a64cg::CompiledProgram compiled = compile_program(elf, overlays, payloads, entries);
        if (!save_cache(cache_path, key, compiled)) {
            std::fprintf(stderr, "[a64] precompile: could not write %s\n", cache_path.c_str());
            return false;
        }
        std::fprintf(stderr, "[a64] precompile: cache saved: %s\n", cache_path.c_str());
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[a64] precompile failed: %s\n", e.what());
        return false;
    }
}

bool a64_register_vu_aot() {
    const std::string base = env_dir("PS2_APP_FILES_DIR");
    const std::string internal = env_dir("PS2_INTERNAL_FILES_DIR");
    for (const std::string &root : {base, internal}) {
        if (root.empty()) continue;
        if (register_vu_images(root + "/recomp/vuaot/vu_images.bin")) return true;
        // Legacy locations used before recomp/ was exposed in Documents.
        if (register_vu_images(root + "/vuaot/vu_images.bin")) return true;
    }
    return false;
}

} // namespace ps2::jit

#ifdef PS2_A64_RECOMP
// Generic Android build hook expected by host/main.cpp.
void register_generated_code() {
    if (!ps2::jit::a64_boot()) {
        std::fprintf(stderr, "[a64] no generated code registered\n");
    }
}
void register_generated_vu() {
    if (!ps2::jit::a64_register_vu_aot())
        std::fprintf(stderr, "[a64] VU1 AOT images not found (on-demand compile remains enabled)\n");
}
#endif
