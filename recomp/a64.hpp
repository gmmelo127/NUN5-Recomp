#pragma once

// Bunshin64: small ARM64 (AArch64) machine-code emitter used by the on-device
// recompiler backend. Only the integer/branch/load-store instructions needed
// by the recompiled code are emitted; FPU/SIMD and other complex guest
// operations call C++ runtime helpers through a helper table.
//
// The emitter works on a flat byte buffer. Labels are offsets relative to the
// start of that buffer; finalize() patches all PC-relative fixups. The buffer
// is copied to a page-aligned executable mapping, so offsets inside the buffer
// are valid PC-relative distances independent of the final load address for
// B/BL/ADR/ADRP (as long as the mapping is 4 KiB aligned, which mmap provides).

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace recomp::a64 {

enum Reg : unsigned {
    X0 = 0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12, X13, X14, X15,
    X16, X17, X18, X19, X20, X21, X22, X23, X24, X25, X26, X27, X28, X29, X30, XZR = 31,
    SP = 31,
};
enum WReg : unsigned {
    W0 = 0, W1, W2, W3, W4, W5, W6, W7, W8, W9, W10, W11, W12, W13, W14, W15,
    W16, W17, W18, W19, W20, W21, W22, W23, W24, W25, W26, W27, W28, W29, W30, WZR = 31,
};

enum Cond : unsigned {
    EQ = 0, NE = 1, CS = 2, HS = 2, CC = 3, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7,
    HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13, AL = 14, NV = 15,
};

struct Label {
    int id = -1;
    bool valid() const { return id >= 0; }
};

class Assembler {
public:
    std::vector<std::uint8_t> bytes;

    std::size_t size() const { return bytes.size(); }
    std::size_t here() const { return bytes.size(); }
    void align(std::size_t n) { while (bytes.size() % n) emit32(0xD503201Fu); } // nop

    Label label() {
        Label l;
        l.id = static_cast<int>(label_pos_.size());
        label_pos_.push_back(0);
        label_bound_.push_back(false);
        return l;
    }
    void bind(Label l) {
        if (l.id < 0) return;
        label_pos_[l.id] = bytes.size();
        label_bound_[l.id] = true;
    }
    bool bound(Label l) const { return l.id >= 0 && l.id < label_bound_.size() && label_bound_[l.id]; }
    std::size_t label_offset(Label l) const { return label_pos_[l.id]; }

    void emit32(std::uint32_t v) {
        const std::size_t at = bytes.size();
        bytes.resize(at + 4);
        std::memcpy(&bytes[at], &v, 4);
    }
    void emit64(std::uint64_t v) {
        const std::size_t at = bytes.size();
        bytes.resize(at + 8);
        std::memcpy(&bytes[at], &v, 8);
    }
    void patch32(std::size_t at, std::uint32_t v) {
        if (at + 4 > bytes.size()) throw std::runtime_error("a64 patch out of range");
        std::memcpy(&bytes[at], &v, 4);
    }
    std::uint32_t read32(std::size_t at) const {
        std::uint32_t v = 0;
        if (at + 4 <= bytes.size()) std::memcpy(&v, &bytes[at], 4);
        return v;
    }

    // ---- data processing ----
    void movz(bool sf, unsigned rd, std::uint32_t imm16, unsigned shift = 0) {
        emit32((sf ? 0xD2800000u : 0x52800000u) | (((shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (rd & 31u));
    }
    void movk(bool sf, unsigned rd, std::uint32_t imm16, unsigned shift) {
        emit32((sf ? 0xF2800000u : 0x72800000u) | (((shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (rd & 31u));
    }
    void movn(bool sf, unsigned rd, std::uint32_t imm16, unsigned shift = 0) {
        emit32((sf ? 0x92800000u : 0x12800000u) | (((shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (rd & 31u));
    }
    void mov_imm(bool sf, unsigned rd, std::uint64_t v) {
        if (!sf) v &= 0xFFFFFFFFull;
        const unsigned parts = sf ? 4 : 2;
        bool started = false;
        for (unsigned i = 0; i < parts; ++i) {
            const std::uint32_t c = static_cast<std::uint32_t>((v >> (i * 16)) & 0xFFFFu);
            if (!started) {
                if (i + 1 == parts || c) {
                    movz(sf, rd, c, i * 16);
                    started = true;
                }
            } else if (c) {
                movk(sf, rd, c, i * 16);
            }
        }
        // If every chunk was zero, movz already emitted at the last chunk.
        // (started is always true for parts >= 1.)
    }
    void mov_imm32(unsigned rd, std::uint32_t v) { mov_imm(false, rd, v); }
    void mov_imm64(unsigned rd, std::uint64_t v) { mov_imm(true, rd, v); }
    // Always emits four instructions (MOVZ + 3 MOVK), so a cached code image
    // can rewrite the immediate in place when relocated to another process.
    void mov_imm64_fixed(unsigned rd, std::uint64_t v) {
        movz(true, rd, static_cast<std::uint32_t>(v & 0xFFFFu), 0);
        movk(true, rd, static_cast<std::uint32_t>((v >> 16) & 0xFFFFu), 16);
        movk(true, rd, static_cast<std::uint32_t>((v >> 32) & 0xFFFFu), 32);
        movk(true, rd, static_cast<std::uint32_t>((v >> 48) & 0xFFFFu), 48);
    }

    void mov_reg(bool sf, unsigned rd, unsigned rm) { orr_reg(sf, rd, XZR, rm); }

    void add_imm(bool sf, unsigned rd, unsigned rn, std::uint32_t imm12, bool shift12 = false, bool set_flags = false) {
        const std::uint32_t base = sf ? (set_flags ? 0xB1000000u : 0x91000000u) : (set_flags ? 0x31000000u : 0x11000000u);
        emit32(base | ((shift12 ? 1u : 0u) << 22) | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void sub_imm(bool sf, unsigned rd, unsigned rn, std::uint32_t imm12, bool shift12 = false, bool set_flags = false) {
        const std::uint32_t base = sf ? (set_flags ? 0xF1000000u : 0xD1000000u) : (set_flags ? 0x71000000u : 0x51000000u);
        emit32(base | ((shift12 ? 1u : 0u) << 22) | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void add_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0x8B000000u : 0x0B000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void sub_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xCB000000u : 0x4B000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void adds_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xAB000000u : 0x2B000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void subs_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xEB000000u : 0x6B000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void add_reg_ext(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned option, unsigned shift = 0) {
        // ADD (extended register): option 010=UXTW, 011=UXTX, 000=UXTB, 001=UXTH.
        emit32((sf ? 0x8B200000u : 0x0B200000u) | ((rm & 31u) << 16) | ((option & 7u) << 13) |
               ((shift & 7u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void sub_reg_ext(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned option, unsigned shift = 0) {
        emit32((sf ? 0xCB200000u : 0x4B200000u) | ((rm & 31u) << 16) | ((option & 7u) << 13) |
               ((shift & 7u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }

    void and_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0x8A000000u : 0x0A000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void orr_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xAA000000u : 0x2A000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void eor_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xCA000000u : 0x4A000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void ands_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0xEA000000u : 0x6A000000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void bic_reg(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) {
        emit32((sf ? 0x8A200000u : 0x0A200000u) | ((shift_type & 3u) << 22) | ((rm & 31u) << 16) |
               ((shift & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }

    // Shift by immediate (UBFM/SBFM).  sf=1 for 64-bit, sf=0 for 32-bit.
    void ubfm(bool sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
        const unsigned n = sf ? 1u : 0u;
        const unsigned width = sf ? 63u : 31u;
        emit32((sf ? 0xD3400000u : 0x53000000u) | (n << 22) | ((immr & width) << 16) | ((imms & width) << 10) |
               ((rn & 31u) << 5) | (rd & 31u));
    }
    void sbfm(bool sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
        const unsigned n = sf ? 1u : 0u;
        const unsigned width = sf ? 63u : 31u;
        emit32((sf ? 0x93400000u : 0x13000000u) | (n << 22) | ((immr & width) << 16) | ((imms & width) << 10) |
               ((rn & 31u) << 5) | (rd & 31u));
    }
    void lsl_imm(bool sf, unsigned rd, unsigned rn, unsigned shift) {
        const unsigned w = sf ? 64u : 32u;
        shift &= (sf ? 63u : 31u);
        if (!shift) { mov_reg(sf, rd, rn); return; }
        ubfm(sf, rd, rn, (w - shift) & (w - 1), w - 1 - shift);
    }
    void lsr_imm(bool sf, unsigned rd, unsigned rn, unsigned shift) {
        shift &= (sf ? 63u : 31u);
        if (!shift) { mov_reg(sf, rd, rn); return; }
        ubfm(sf, rd, rn, shift, (sf ? 63u : 31u));
    }
    void asr_imm(bool sf, unsigned rd, unsigned rn, unsigned shift) {
        shift &= (sf ? 63u : 31u);
        if (!shift) { mov_reg(sf, rd, rn); return; }
        sbfm(sf, rd, rn, shift, (sf ? 63u : 31u));
    }
    void lslv(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9AC02000u : 0x1AC02000u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void lsrv(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9AC02400u : 0x1AC02400u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void asrv(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9AC02800u : 0x1AC02800u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void sxtb64(unsigned rd, unsigned rn) { sbfm(true, rd, rn, 0, 7); }
    void sxth64(unsigned rd, unsigned rn) { sbfm(true, rd, rn, 0, 15); }
    void sxtw64(unsigned rd, unsigned rn) { sbfm(true, rd, rn, 0, 31); }
    void sxtb32(unsigned rd, unsigned rn) { sbfm(false, rd, rn, 0, 7); }
    void sxth32(unsigned rd, unsigned rn) { sbfm(false, rd, rn, 0, 15); }
    void uxtb32(unsigned rd, unsigned rn) { ubfm(false, rd, rn, 0, 7); }
    void uxth32(unsigned rd, unsigned rn) { ubfm(false, rd, rn, 0, 15); }
    void movz_x(unsigned rd, std::uint64_t v) { mov_imm64(rd, v); }

    void mul(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9B007C00u : 0x1B007C00u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void madd(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
        emit32((sf ? 0x9B000000u : 0x1B000000u) | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void udiv(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9AC00800u : 0x1AC00800u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void sdiv(bool sf, unsigned rd, unsigned rn, unsigned rm) {
        emit32((sf ? 0x9AC00C00u : 0x1AC00C00u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
    }

    // Conditional select: csel/csinc/csinv/csneg.  variant: 0=csel 1=csinc 2=csinv 3=csneg.
    void csel(bool sf, unsigned rd, unsigned rn, unsigned rm, Cond cond, unsigned variant = 0) {
        emit32((sf ? 0x9A800000u : 0x1A800000u) | ((rm & 31u) << 16) | ((cond & 15u) << 12) |
               ((variant & 3u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
    }
    void cset(bool sf, unsigned rd, Cond cond) { csel(sf, rd, XZR, XZR, static_cast<Cond>(cond ^ 1u), 1); }
    void csel_true_false(bool sf, unsigned rd, unsigned r_true, unsigned r_false, Cond cond) {
        csel(sf, rd, r_true, r_false, cond, 0);
    }

    void cmp_imm(bool sf, unsigned rn, std::uint32_t imm12, bool shift12 = false) { sub_imm(sf, XZR, rn, imm12, shift12, true); }
    void cmp_reg(bool sf, unsigned rn, unsigned rm, unsigned shift = 0, unsigned shift_type = 0) { subs_reg(sf, XZR, rn, rm, shift, shift_type); }
    void tst_reg(bool sf, unsigned rn, unsigned rm) { ands_reg(sf, XZR, rn, rm); }
    // TST Wn, #(logical immediate) where enc12 is the N:immr:imms field from a known encoding.
    void tst_imm32_enc(unsigned rn, std::uint32_t enc12) {
        emit32(0x7200001Fu | ((enc12 & 0xFFFu) << 10) | ((rn & 31u) << 5));
    }

    // ---- load/store (unsigned scaled immediate offset) ----
    void ldr_uoff(bool is64, unsigned rt, unsigned rn, std::uint32_t byte_off) {
        const unsigned scale = is64 ? 8u : 4u;
        if (byte_off % scale) throw std::runtime_error("ldr unaligned immediate");
        const std::uint32_t imm = byte_off / scale;
        if (imm > 4095) throw std::runtime_error("ldr immediate too large");
        emit32((is64 ? 0xF9400000u : 0xB9400000u) | (imm << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void str_uoff(bool is64, unsigned rt, unsigned rn, std::uint32_t byte_off) {
        const unsigned scale = is64 ? 8u : 4u;
        if (byte_off % scale) throw std::runtime_error("str unaligned immediate");
        const std::uint32_t imm = byte_off / scale;
        if (imm > 4095) throw std::runtime_error("str immediate too large");
        emit32((is64 ? 0xF9000000u : 0xB9000000u) | (imm << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    // Unscaled signed 9-bit offset (LDUR/STUR), used for larger struct offsets.
    void ldur_uoff(bool is64, unsigned rt, unsigned rn, std::int32_t byte_off) {
        if (byte_off < -256 || byte_off > 255) throw std::runtime_error("ldur offset out of range");
        emit32((is64 ? 0xF8400000u : 0xB8400000u) | ((static_cast<std::uint32_t>(byte_off) & 0x1FFu) << 12) |
               ((rn & 31u) << 5) | (rt & 31u));
    }
    void stur_uoff(bool is64, unsigned rt, unsigned rn, std::int32_t byte_off) {
        if (byte_off < -256 || byte_off > 255) throw std::runtime_error("stur offset out of range");
        emit32((is64 ? 0xF8000000u : 0xB8000000u) | ((static_cast<std::uint32_t>(byte_off) & 0x1FFu) << 12) |
               ((rn & 31u) << 5) | (rt & 31u));
    }
    void ldrb_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off > 4095) throw std::runtime_error("ldrb immediate too large");
        emit32(0x39400000u | (byte_off << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void strb_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off > 4095) throw std::runtime_error("strb immediate too large");
        emit32(0x39000000u | (byte_off << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void ldrh_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off % 2 || byte_off / 2 > 4095) throw std::runtime_error("ldrh immediate");
        emit32(0x79400000u | ((byte_off / 2) << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void strh_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off % 2 || byte_off / 2 > 4095) throw std::runtime_error("strh immediate");
        emit32(0x79000000u | ((byte_off / 2) << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    // Signed word load into X (LDRSW).
    void ldrsw_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off % 4 || byte_off / 4 > 4095) throw std::runtime_error("ldrsw immediate");
        emit32(0xB9800000u | ((byte_off / 4) << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    // LDR/STR Q (128-bit) for potential inline vector copies.
    void ldr_q_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off % 16 || byte_off / 16 > 4095) throw std::runtime_error("ldr q immediate");
        emit32(0x3DC00000u | ((byte_off / 16) << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void str_q_uoff(unsigned rt, unsigned rn, std::uint32_t byte_off) {
        if (byte_off % 16 || byte_off / 16 > 4095) throw std::runtime_error("str q immediate");
        emit32(0x3D800000u | ((byte_off / 16) << 10) | ((rn & 31u) << 5) | (rt & 31u));
    }
    void ldp(bool is64, unsigned rt1, unsigned rt2, unsigned rn, std::int32_t byte_off) {
        const unsigned scale = is64 ? 8u : 4u;
        if (byte_off % scale) throw std::runtime_error("ldp offset");
        const std::int32_t imm = byte_off / static_cast<std::int32_t>(scale);
        if (imm < -64 || imm > 63) throw std::runtime_error("ldp offset range");
        emit32((is64 ? 0xA9400000u : 0x29400000u) | ((static_cast<std::uint32_t>(imm) & 0x7Fu) << 15) |
               ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
    }
    void stp(bool is64, unsigned rt1, unsigned rt2, unsigned rn, std::int32_t byte_off) {
        const unsigned scale = is64 ? 8u : 4u;
        if (byte_off % scale) throw std::runtime_error("stp offset");
        const std::int32_t imm = byte_off / static_cast<std::int32_t>(scale);
        if (imm < -64 || imm > 63) throw std::runtime_error("stp offset range");
        emit32((is64 ? 0xA9000000u : 0x29000000u) | ((static_cast<std::uint32_t>(imm) & 0x7Fu) << 15) |
               ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
    }
    // Pre-/post-indexed stack pair used by prologue/epilogue.
    void stp_pre(bool is64, unsigned rt1, unsigned rt2, unsigned rn, std::int32_t imm) {
        const unsigned scale = is64 ? 8u : 4u;
        const std::int32_t v = imm / static_cast<std::int32_t>(scale);
        emit32((is64 ? 0xA9800000u : 0x29800000u) | ((static_cast<std::uint32_t>(v) & 0x7Fu) << 15) |
               ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
    }
    void ldp_post(bool is64, unsigned rt1, unsigned rt2, unsigned rn, std::int32_t imm) {
        const unsigned scale = is64 ? 8u : 4u;
        const std::int32_t v = imm / static_cast<std::int32_t>(scale);
        emit32((is64 ? 0xA8C00000u : 0x28C00000u) | ((static_cast<std::uint32_t>(v) & 0x7Fu) << 15) |
               ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt1 & 31u));
    }

    // ---- AArch64 NEON / scalar FP (used by the VU1 JIT) ----
    void mov_v(unsigned vd, unsigned vn) { orr_v(vd, vn, vn); }
    void and_v(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4E201C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void orr_v(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA01C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void bic_v(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4E601C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void bsl_v(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6E601C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void add_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA08400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void sub_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6EA08400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void neg_v4s(unsigned vd, unsigned vn) {
        emit32(0x6EA0B800u | ((vn & 31u) << 5) | (vd & 31u));
    }
    void smin_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA06C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void umin_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6EA06C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void cmeq_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6EA08C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void cmgt_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA03400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void cmge_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA03C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fadd_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4E20D400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fsub_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x4EA0D400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fmul_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6E20DC00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fcmgt_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6EA0E400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fcmge_v4s(unsigned vd, unsigned vn, unsigned vm) {
        emit32(0x6E20E400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fcvtzs_v4s(unsigned vd, unsigned vn) {
        emit32(0x4EA1B800u | ((vn & 31u) << 5) | (vd & 31u));
    }
    void scvtf_v4s(unsigned vd, unsigned vn) {
        emit32(0x4E21D800u | ((vn & 31u) << 5) | (vd & 31u));
    }
    void dup_v4s(unsigned vd, unsigned wn) {
        emit32(0x4E040C00u | ((wn & 31u) << 5) | (vd & 31u));
    }
    void umov_ws(unsigned wd, unsigned vn, unsigned lane) {
        const unsigned imm5 = 4u + (lane & 3u) * 8u;
        emit32(0x0E003C00u | (imm5 << 16) | ((vn & 31u) << 5) | (wd & 31u));
    }
    void shl_v4s_imm(unsigned vd, unsigned vn, unsigned shift) {
        emit32(0x4F205400u | ((shift & 63u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void addv_s4(unsigned sd, unsigned vn) {
        emit32(0x4EB1B800u | ((vn & 31u) << 5) | (sd & 31u));
    }
    void tbl2_v16b(unsigned vd, unsigned vn, unsigned vidx) {
        // {Vn.16B, Vn+1.16B}: the table registers must be consecutive.
        emit32(0x4E002000u | ((vidx & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
    }
    void fmov_dx(unsigned dd, unsigned xn) { emit32(0x9E670000u | ((xn & 31u) << 5) | (dd & 31u)); }
    void fmov_xd(unsigned xd, unsigned dn) { emit32(0x9E660000u | ((dn & 31u) << 5) | (xd & 31u)); }
    void fdiv_d(unsigned dd, unsigned dn, unsigned dm) {
        emit32(0x1E601800u | ((dm & 31u) << 16) | ((dn & 31u) << 5) | (dd & 31u));
    }
    void fsqrt_d(unsigned dd, unsigned dn) { emit32(0x1E61C000u | ((dn & 31u) << 5) | (dd & 31u)); }
    void fcvtzs_xd(unsigned xd, unsigned dn) { emit32(0x9E780000u | ((dn & 31u) << 5) | (xd & 31u)); }
    void scvtf_dx(unsigned dd, unsigned xn) { emit32(0x9E620000u | ((xn & 31u) << 5) | (dd & 31u)); }
    void ldr_reg_w_uxtw_s2(unsigned wt, unsigned wn, unsigned wm) {
        emit32(0xB8605800u | ((wm & 31u) << 16) | ((wn & 31u) << 5) | (wt & 31u));
    }
    void ldr_literal_q(unsigned vt, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::LDR_LIT19, false});
        emit32(0x9C000000u | (vt & 31u));
    }
    void ldr_literal_x(unsigned rt, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::LDR_LIT19, false});
        emit32(0x58000000u | (rt & 31u));
    }
    // Emit a 32-bit signed offset (target - base) to be patched in finalize().
    void emit_rel32(Label target, Label base) {
        data_refs_.push_back({bytes.size(), target.id, base.id});
        emit32(0);
    }

    // ---- branches and PC-relative ----
    void nop() { emit32(0xD503201Fu); }
    void ret(unsigned rn = X30) { emit32(0xD65F0000u | ((rn & 31u) << 5)); }
    void br(unsigned rn) { emit32(0xD61F0000u | ((rn & 31u) << 5)); }
    void blr(unsigned rn) { emit32(0xD63F0000u | ((rn & 31u) << 5)); }
    void b(Label l) { fixups_.push_back({bytes.size(), l.id, FixKind::B26, false}); emit32(0x14000000u); }
    void bl(Label l) { fixups_.push_back({bytes.size(), l.id, FixKind::B26, true}); emit32(0x94000000u); }
    void b_cond(Cond c, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::B19, false});
        emit32(0x54000000u | ((c & 15u)));
    }
    void cbz(bool sf, unsigned rt, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::CB19, false});
        emit32((sf ? 0xB4000000u : 0x34000000u) | (rt & 31u));
    }
    void cbnz(bool sf, unsigned rt, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::CB19, false});
        emit32((sf ? 0xB5000000u : 0x35000000u) | (rt & 31u));
    }
    void adr(unsigned rd, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::ADR, false});
        emit32(0x10000000u | (rd & 31u));
    }
    void adrp(unsigned rd, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::ADRP, false});
        emit32(0x90000000u | (rd & 31u));
    }
    void add_label_lo(unsigned rd, unsigned rn, Label l) {
        fixups_.push_back({bytes.size(), l.id, FixKind::ADD_LO12, false});
        add_imm(true, rd, rn, 0);
    }
    // Load the address of a label (page-aligned code mapping required).
    void adr_label(unsigned rd, Label l) { adrp(rd, l); add_label_lo(rd, rd, l); }

    void finalize() {
        for (const Fixup &f : fixups_) {
            if (f.label < 0 || f.label >= static_cast<int>(label_bound_.size()) || !label_bound_[f.label])
                throw std::runtime_error("a64 unbound label");
            const std::int64_t target = static_cast<std::int64_t>(label_pos_[f.label]);
            const std::int64_t at = static_cast<std::int64_t>(f.at);
            const std::int64_t delta = target - at;
            std::uint32_t insn = read32(static_cast<std::size_t>(f.at));
            switch (f.kind) {
            case FixKind::B26: {
                const std::int64_t words = delta >> 2;
                if (words < -(1 << 25) || words >= (1 << 25)) throw std::runtime_error("a64 branch out of range");
                insn |= static_cast<std::uint32_t>(words) & 0x03FFFFFFu;
                break;
            }
            case FixKind::B19: {
                const std::int64_t words = delta >> 2;
                if (words < -(1 << 18) || words >= (1 << 18)) throw std::runtime_error("a64 cond branch out of range");
                insn |= (static_cast<std::uint32_t>(words) & 0x7FFFFu) << 5;
                break;
            }
            case FixKind::CB19: {
                const std::int64_t words = delta >> 2;
                if (words < -(1 << 18) || words >= (1 << 18)) throw std::runtime_error("a64 cb branch out of range");
                insn |= (static_cast<std::uint32_t>(words) & 0x7FFFFu) << 5;
                break;
            }
            case FixKind::ADR: {
                const std::int64_t imm = delta;
                if (imm < -(1 << 20) || imm >= (1 << 20)) throw std::runtime_error("a64 adr out of range");
                const std::uint32_t u = static_cast<std::uint32_t>(imm);
                insn |= ((u & 3u) << 29) | (((u >> 2) & 0x7FFFFu) << 5);
                break;
            }
            case FixKind::ADRP: {
                // The code buffer is mapped page-aligned, so page deltas are
                // pure offsets inside the buffer.
                const std::int64_t imm = (target >> 12) - (at >> 12);
                if (imm < -(1 << 20) || imm >= (1 << 20)) throw std::runtime_error("a64 adrp out of range");
                const std::uint32_t u = static_cast<std::uint32_t>(imm);
                insn |= ((u & 3u) << 29) | (((u >> 2) & 0x7FFFFu) << 5);
                break;
            }
            case FixKind::ADD_LO12: {
                const std::uint32_t lo = static_cast<std::uint32_t>(target & 0xFFF);
                insn |= (lo << 10);
                break;
            }
            case FixKind::LDR_LIT19: {
                if (delta & 3) throw std::runtime_error("a64 ldr literal unaligned label");
                const std::int64_t imm19 = delta >> 2;
                if (imm19 < -(1 << 18) || imm19 >= (1 << 18)) throw std::runtime_error("a64 ldr literal out of range");
                insn |= (static_cast<std::uint32_t>(imm19) & 0x7FFFFu) << 5;
                break;
            }
            }
            patch32(static_cast<std::size_t>(f.at), insn);
        }
        fixups_.clear();
        for (const DataRef &r : data_refs_) {
            if (r.target < 0 || r.target >= static_cast<int>(label_bound_.size()) || !label_bound_[r.target] ||
                r.base < 0 || r.base >= static_cast<int>(label_bound_.size()) || !label_bound_[r.base])
                throw std::runtime_error("a64 unbound data label");
            const std::int64_t delta = static_cast<std::int64_t>(label_pos_[r.target]) - static_cast<std::int64_t>(label_pos_[r.base]);
            if (delta < -2147483648ll || delta > 2147483647ll) throw std::runtime_error("a64 rel32 out of range");
            const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(delta));
            patch32(r.at, v);
        }
        data_refs_.clear();
    }

private:
    enum class FixKind { B26, B19, CB19, ADR, ADRP, ADD_LO12, LDR_LIT19 };
    struct DataRef { std::size_t at; int target; int base; };
    std::vector<DataRef> data_refs_;
    struct Fixup { std::size_t at; int label; FixKind kind; bool is_call; };
    std::vector<std::size_t> label_pos_;
    std::vector<bool> label_bound_;
    std::vector<Fixup> fixups_;
};

} // namespace recomp::a64
