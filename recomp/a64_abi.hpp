#pragma once

// ABI between the ARM64 recompiler output and the runtime helper table.
// Generated code keeps the helper table pointer in a callee-saved register and
// loads entry addresses from fixed offsets (offsetof(A64Helpers, field)).
// Only scalar POD types cross this boundary.

#include <cstddef>
#include <cstdint>

namespace recomp::a64abi {

enum FpuOp : std::uint32_t {
    FpuAddS, FpuSubS, FpuMulS, FpuDivS, FpuSqrtS, FpuAbsS, FpuMovS, FpuNegS,
    FpuRsqrtS, FpuAddaS, FpuSubaS, FpuMulaS, FpuMaddS, FpuMsubS, FpuMaddaS,
    FpuMsubaS, FpuCvtWS, FpuCvtSW, FpuMaxS, FpuMinS, FpuCF, FpuCEq, FpuCLt, FpuCLe,
};

enum MmiOp : std::uint32_t {
    MmiMult, MmiMultu, MmiMult1, MmiMultu1, MmiMadd, MmiMaddu, MmiMadd1, MmiMaddu1,
    MmiDiv, MmiDivu, MmiDiv1, MmiDivu1,
    MmiPlzcw, MmiPmfhl, MmiPmthl,
    MmiPsllh, MmiPsrlh, MmiPsrah, MmiPsllw, MmiPsrlw, MmiPsraw,
    MmiPaddw, MmiPsubw, MmiPcgtw, MmiPmaxw,
    MmiPaddh, MmiPsubh, MmiPcgth, MmiPmaxh,
    MmiPaddb, MmiPsubb, MmiPcgtb,
    MmiPaddsw, MmiPsubsw, MmiPextlw, MmiPpacw,
    MmiPaddsh, MmiPsubsh, MmiPextlh, MmiPpach,
    MmiPaddsb, MmiPsubsb, MmiPextlb, MmiPpacb,
    MmiPext5, MmiPpac5, MmiPabsw, MmiPceqw, MmiPminw, MmiPadsbh, MmiPabsh,
    MmiPceqh, MmiPminh, MmiPceqb,
    MmiPadduw, MmiPsubuw, MmiPextuw, MmiPadduh, MmiPsubuh, MmiPextuh,
    MmiPaddub, MmiPsubub, MmiPextub, MmiQfsrv, MmiPsllvw, MmiPsrlvw, MmiPsravw,
    MmiPmaddw, MmiPmsubw, MmiPmadduw, MmiPmultw, MmiPmultuw,
    MmiPmulth, MmiPmaddh, MmiPmsubh, MmiPhmadh, MmiPhmsbh,
    MmiPdivw, MmiPdivuw, MmiPdivbw,
    MmiPmfhi, MmiPmflo, MmiPmthi, MmiPmtlo,
    MmiPinth, MmiPinteh, MmiPcpyld, MmiPcpyud, MmiPand, MmiPxor, MmiPor, MmiPnor,
    MmiPexeh, MmiPrevh, MmiPexew, MmiProt3w, MmiPexch, MmiPcpyh, MmiPexcw,
};

enum Vu0Op : std::uint32_t {
    VuAddbc, VuSubbc, VuMaddbc, VuMsubbc, VuMaxbc, VuMinibc, VuMulbc,
    VuMulq, VuMaxi, VuMuli, VuMinii, VuAddq, VuMaddq, VuAddi, VuMaddi,
    VuSubq, VuMsubq, VuSubi, VuMsubi,
    VuAdd, VuMadd, VuMul, VuMax, VuSub, VuMsub, VuMini, VuOpmsub,
    VuViadd, VuVisub, VuViaddi, VuViand, VuVior,
    VuVcallms, VuVcallmsr,
    VuAddabc, VuSubabc, VuMaddabc, VuMsubabc,
    VuItOf0, VuItOf4, VuItOf12, VuItOf15, VuFtoI0, VuFtoI4, VuFtoI12, VuFtoI15,
    VuMulabc, VuMulaq, VuAbs, VuMulai, VuClip,
    VuAddaq, VuMaddaq, VuAddai, VuMaddai, VuSubaq, VuMsubaq, VuSubai, VuMsubai,
    VuAdda, VuMadda, VuMula, VuSuba, VuMsuba, VuOpmula, VuMove, VuMr32,
    VuLqi, VuSqi, VuLqd, VuSqd, VuDiv, VuSqrt, VuRsqrt,
    VuVmtir, VuVmfir, VuVilwr, VuViswr, VuRnext, VuRget, VuRinit, VuRxor,
};

// The helper table layout. The runtime fills one static instance and passes
// its address to generated code; codegen only uses offsetof() on this struct.
struct A64Helpers {
    void *ram;
    void *spr;
    void (*bad_entry)(void *c, std::uint32_t base);
    std::uint32_t (*preempt)(void *c);
    void (*call_fn)(void *c, std::uint32_t target, std::uint32_t depth);
    void (*dispatch_fn)(void *c, std::uint32_t entry, std::uint32_t depth);
    std::uint32_t (*eret_fn)(void *c);
    void (*syscall_fn)(void *c, std::uint32_t pc);
    void (*breakpoint_fn)(void *c, std::uint32_t pc);
    void (*trap_fn)(void *c, std::uint32_t pc);
    void (*stop_fn)(void *c, std::uint32_t pc, std::uint32_t op);
    void (*probe_fn)(void *c, std::uint32_t pc);
    std::uint32_t (*field16_fn)(void *c, std::uint32_t pc);

    std::uint8_t (*slow_ld8)(std::uint32_t);
    std::uint16_t (*slow_ld16)(std::uint32_t);
    std::uint32_t (*slow_ld32)(std::uint32_t);
    std::uint64_t (*slow_ld64)(std::uint32_t);
    void (*slow_ld128)(std::uint32_t, void *out);
    void (*slow_st8)(std::uint32_t, std::uint32_t);
    void (*slow_st16)(std::uint32_t, std::uint32_t);
    void (*slow_st32)(std::uint32_t, std::uint32_t);
    void (*slow_st64)(std::uint32_t, std::uint64_t);
    void (*slow_st128)(std::uint32_t, const void *v);
    void (*ld128_reg)(void *reg, std::uint32_t a);
    void (*st128_reg)(const void *reg, std::uint32_t a);
    void (*ldl_fn)(void *reg, std::uint32_t a);
    void (*ldr_fn)(void *reg, std::uint32_t a);
    void (*lwl_fn)(void *reg, std::uint32_t a);
    void (*lwr_fn)(void *reg, std::uint32_t a);
    void (*sdl_fn)(const void *reg, std::uint32_t a);
    void (*sdr_fn)(const void *reg, std::uint32_t a);
    void (*swl_fn)(const void *reg, std::uint32_t a);
    void (*swr_fn)(const void *reg, std::uint32_t a);

    std::uint32_t (*mfc0_fn)(void *c, std::uint32_t reg, std::uint32_t sel);
    void (*mtc0_fn)(void *c, std::uint32_t reg, std::uint32_t value);
    void (*set_interrupts_fn)(void *c, std::uint32_t on);
    std::uint32_t (*cpcond0_fn)(void *c);
    std::uint32_t (*vu0_busy_fn)(void *c);
    void (*vu0_wait_fn)(void *c);
    std::uint32_t (*cfc1_fn)(void *c, std::uint32_t reg);
    void (*ctc1_fn)(void *c, std::uint32_t reg, std::uint32_t value);
    std::uint32_t (*cfc2_fn)(void *c, std::uint32_t reg);
    void (*ctc2_fn)(void *c, std::uint32_t reg, std::uint32_t value);
    void (*set_vi_fn)(void *c, std::uint32_t index, std::uint32_t value);

    void (*fpu_op)(void *c, std::uint32_t op, std::uint32_t fd, std::uint32_t fs, std::uint32_t ft);
    void (*mmi_op)(void *c, std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e);
    void (*vu0_op)(void *c, std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e, std::uint32_t f);
    void (*lqc2_vu_fn)(void *c, std::uint32_t dest, std::uint32_t ft, std::uint32_t vi);
    void (*sqc2_vu_fn)(void *c, std::uint32_t dest, std::uint32_t fs, std::uint32_t vi);
    void (*vcallms_fn)(void *c, std::uint32_t addr);
    // Game-specific animation timing hooks (PAL 25 Hz-compensated clocks on
    // NTSC 30 Hz logic): scene/MAX node step and CCS actor frame accumulator.
    void (*scene_step_fn)(void *c);
    void (*actor_step_fn)(void *c);
};

} // namespace recomp::a64abi
