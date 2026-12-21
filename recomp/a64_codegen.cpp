#include "a64_codegen.hpp"

#include "a64.hpp"
#include "ps2/cpu.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace recomp::a64cg {

namespace {

using namespace recomp::a64;

constexpr std::uint32_t kMaxDepth = 192;

std::size_t off_r(unsigned i) { return offsetof(ps2::Cpu, r) + static_cast<std::size_t>(i) * 16u; }
constexpr std::size_t off_hi() { return offsetof(ps2::Cpu, hi); }
constexpr std::size_t off_lo() { return offsetof(ps2::Cpu, lo); }
constexpr std::size_t off_sa() { return offsetof(ps2::Cpu, sa); }
constexpr std::size_t off_pc() { return offsetof(ps2::Cpu, pc); }
constexpr std::size_t off_budget() { return offsetof(ps2::Cpu, budget); }
constexpr std::size_t off_base() { return offsetof(ps2::Cpu, base); }
std::size_t off_f(unsigned i) { return offsetof(ps2::Cpu, f) + static_cast<std::size_t>(i) * 4u; }
constexpr std::size_t off_facc() { return offsetof(ps2::Cpu, facc); }
constexpr std::size_t off_fcr31() { return offsetof(ps2::Cpu, fcr31); }
constexpr std::size_t off_vu0() { return offsetof(ps2::Cpu, vu0); }
std::size_t off_vf(unsigned i) { return off_vu0() + offsetof(ps2::Vu0Regs, vf) + static_cast<std::size_t>(i) * 16u; }
std::size_t off_acc_vu() { return off_vu0() + offsetof(ps2::Vu0Regs, acc); }
std::size_t off_vi(unsigned i) { return off_vu0() + offsetof(ps2::Vu0Regs, vi) + static_cast<std::size_t>(i) * 2u; }
constexpr std::size_t off_vu_q() { return off_vu0() + offsetof(ps2::Vu0Regs, q); }
constexpr std::size_t off_vu_p() { return off_vu0() + offsetof(ps2::Vu0Regs, p); }
constexpr std::size_t off_vu_i() { return off_vu0() + offsetof(ps2::Vu0Regs, i); }
constexpr std::size_t off_vu_r() { return off_vu0() + offsetof(ps2::Vu0Regs, r); }
constexpr std::size_t off_vu_cmsar0() { return off_vu0() + offsetof(ps2::Vu0Regs, cmsar0); }

struct Layout {
    std::uint32_t bits{};
    std::uint32_t origin{};
    std::uint32_t n_units{};

    Layout(std::uint32_t origin_in, const recomp::Program &p, std::uint32_t bits_in, bool align_origin) {
        bits = bits_in;
        const std::uint32_t size = 1u << bits_in;
        origin = align_origin ? (origin_in & ~(size - 1u)) : origin_in;
        n_units = ((p.end - origin) + size - 1u) >> bits_in;
    }
    std::uint32_t size() const { return 1u << bits; }
    std::uint32_t unit_of(std::uint32_t a) const { return (a - origin) >> bits; }
    std::uint32_t base_of(std::uint32_t u) const { return origin + (u << bits); }
};

std::string UnitPrefixName(const Translation &t, std::uint32_t u) {
    return t.prefix + "unit_" + std::to_string(u);
}

class Generator {
public:
    Generator(const Translation &t, Assembler &a, std::uint64_t helpers_ptr)
        : t_(t), a_(a), helpers_(helpers_ptr), image_(*t.image), p_(*t.program), links_(t.links),
          relocatable_(t.relocatable), fixed_(t.fixed_module), fixed_base_(t.fixed_base),
          layout_(t.fixed_module ? t.fixed_base : t.program->base, *t.program, t.fixed_module ? 12u : 14u, !t.fixed_module) {
        // Same required-entry pass as recomp/codegen.cpp Generator::run():
        // cross-unit branches, fallthrough at a unit boundary and delay-slot
        // continuations need an entry in their target unit.
        for (std::uint32_t pc = p_.base; pc < p_.end; pc += 4) {
            if (!p_.is_code(pc)) continue;
            const Insn ins = at(pc);
            const Flow fl = flow(ins.op);
            if ((fl == Flow::Branch || fl == Flow::BranchLikely || fl == Flow::Jump || ins.op == Op::Jal) && !dynamic_jump(pc)) {
                const std::uint32_t t = ins.branch_target_of();
                if (p_.is_code(t) && layout_.unit_of(t) != layout_.unit_of(pc)) p_.entries.insert(t);
            }
            const std::uint32_t next = pc + 4;
            if (layout_.unit_of(next) != layout_.unit_of(pc) && p_.is_code(next)) p_.entries.insert(next);
            if (has_delay_slot(ins.op) && layout_.unit_of(pc + 8) != layout_.unit_of(pc) && p_.is_code(pc + 8))
                p_.entries.insert(pc + 8);
        }
        const std::size_t n = layout_.n_units;
        ids_.assign(n, {});
        has_code_.assign(n, false);
        unit_labels_.assign(n, Label{});
        for (std::uint32_t u = 0; u < n; ++u) unit_labels_[u] = a_.label();
        for (std::uint32_t at = p_.base; at < p_.end; at += 4)
            if (p_.is_code(at)) has_code_[layout_.unit_of(at)] = true;
        for (std::uint32_t at : p_.entries) {
            if (!p_.is_code(at)) continue;
            auto &unit = ids_[layout_.unit_of(at)];
            const auto id = static_cast<std::uint16_t>(unit.size() + 1);
            unit.emplace(at, id);
        }
    }

    void run(std::vector<Unit> &out_units) {
        for (std::uint32_t u = 0; u < layout_.n_units; ++u) {
            if (!has_code_[u]) continue;
            out_units.push_back(emit_unit(u));
        }
    }

private:
    Insn at(std::uint32_t a) const { return decode(*image_.word(a), a); }
    const Link *link_at(std::uint32_t a) const {
        if (!links_) return nullptr;
        const auto it = links_->find(a);
        return it == links_->end() ? nullptr : &it->second;
    }
    bool dynamic_jump(std::uint32_t a) const {
        const Link *l = link_at(a);
        return l && l->kind == Fix::Jump && (l->external || !relocatable_);
    }
    bool field_link(const Insn &i) const {
        const Link *l = link_at(i.pc);
        return l && (l->kind == Fix::High || l->kind == Fix::Low);
    }
    bool in_unit(std::uint32_t a) const { return a >= base_ && a < base_ + layout_.size(); }
    std::uint16_t id_of(std::uint32_t a) const {
        const auto &unit = ids_[layout_.unit_of(a)];
        const auto it = unit.find(a);
        if (it == unit.end()) throw std::runtime_error("a64 codegen: no entry for address");
        return it->second;
    }
    std::uint32_t pcvalue(std::uint32_t a) const { return a; }

    Label label_for(std::uint32_t a) {
        auto it = addr_labels_.find(a);
        if (it != addr_labels_.end()) return it->second;
        Label l = a_.label();
        addr_labels_[a] = l;
        return l;
    }

    // ---- low level emit helpers ----
    void ld_w(unsigned guest, unsigned wreg) { a_.ldr_uoff(false, wreg, X19, static_cast<std::uint32_t>(off_r(guest))); }
    void ld_x(unsigned guest, unsigned xreg) { a_.ldr_uoff(true, xreg, X19, static_cast<std::uint32_t>(off_r(guest))); }
    void st_w_sx(unsigned guest, unsigned wreg) {
        if (!guest) return;
        a_.sxtw64(15, wreg);
        a_.str_uoff(true, 15, X19, static_cast<std::uint32_t>(off_r(guest)));
    }
    void st_x(unsigned guest, unsigned xreg) {
        if (!guest) return;
        a_.str_uoff(true, xreg, X19, static_cast<std::uint32_t>(off_r(guest)));
    }
    void st_pc_w(unsigned wreg) { a_.str_uoff(false, wreg, X19, static_cast<std::uint32_t>(off_pc())); }
    void st_pc_imm(std::uint32_t v) { a_.mov_imm32(W9, v); st_pc_w(W9); }
    void ld_budget(unsigned wreg) { a_.ldr_uoff(false, wreg, X19, static_cast<std::uint32_t>(off_budget())); }
    void st_budget(unsigned wreg) { a_.str_uoff(false, wreg, X19, static_cast<std::uint32_t>(off_budget())); }
    void add_cpu_ptr(unsigned xreg, std::size_t off) {
        if (off <= 4095) a_.add_imm(true, xreg, X19, static_cast<std::uint32_t>(off));
        else { a_.mov_imm64(16, off); a_.add_reg(true, xreg, X19, X16); }
    }
    void call_helper(std::size_t field_off) {
        a_.ldr_uoff(true, X16, X23, static_cast<std::uint32_t>(field_off));
        a_.blr(X16);
    }
    void load_helper_ptr(unsigned xreg, std::size_t field_off) {
        a_.ldr_uoff(true, xreg, X23, static_cast<std::uint32_t>(field_off));
    }

    void sub_budget(std::uint32_t n) {
        if (!n) return;
        ld_budget(W9);
        if (n <= 4095) a_.sub_imm(false, W9, W9, n);
        else { a_.mov_imm32(W10, n); a_.sub_reg(false, W9, W9, W10); }
        st_budget(W9);
    }
    void flush() {
        if (!pending_) return;
        sub_budget(pending_);
        pending_ = 0;
    }

    void emit_restore_frame() {
        a_.ldp(true, X25, X26, SP, 64);
        a_.ldp(true, X23, X24, SP, 48);
        a_.ldp(true, X21, X22, SP, 32);
        a_.ldp(true, X19, X20, SP, 16);
        a_.ldp_post(true, X29, X30, SP, 96);
    }
    void emit_epilogue() {
        emit_restore_frame();
        a_.ret();
    }
    void emit_tail_dispatch() {
        a_.mov_reg(true, X0, X19);
        a_.mov_reg(false, W1, WZR);
        a_.mov_reg(false, W2, W20);
        load_helper_ptr(X16, offsetof(a64abi::A64Helpers, dispatch_fn));
        emit_restore_frame();
        a_.br(X16);
    }
    void emit_tail_unit(std::uint32_t guest_target) {
        const std::uint32_t u = layout_.unit_of(guest_target);
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, id_of(guest_target));
        a_.mov_reg(false, W2, W20);
        a_.adr_label(X16, unit_labels_[u]);
        emit_restore_frame();
        a_.br(X16);
    }
    void emit_tail_unit_entry(std::uint32_t unit_base_guest, std::uint16_t id, std::uint32_t depth_delta) {
        const std::uint32_t u = layout_.unit_of(unit_base_guest);
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, id);
        if (depth_delta) a_.add_imm(false, W2, W20, depth_delta);
        else a_.mov_reg(false, W2, W20);
        a_.adr_label(X16, unit_labels_[u]);
        emit_restore_frame();
        a_.br(X16);
    }
    void emit_preempt_check(std::uint32_t target) {
        ld_budget(W9);
        a_.cmp_imm(false, W9, 0);
        Label skip = a_.label();
        a_.b_cond(GE, skip);
        a_.mov_reg(true, X0, X19);
        call_helper(offsetof(a64abi::A64Helpers, preempt));
        a_.cbz(false, W0, skip);
        a_.mov_imm32(W9, target | 1u);
        st_pc_w(W9);
        emit_epilogue();
        a_.bind(skip);
    }

    // evaluate link field expression (High/Low) into W10; returns true if field exists
    bool emit_field_value(const Insn &i, unsigned dst_w) {
        const Link *l = link_at(i.pc);
        if (!l || (l->kind != Fix::High && l->kind != Fix::Low)) return false;
        if (l->external || !relocatable_) {
            a_.mov_reg(true, X0, X19);
            a_.mov_imm32(W1, i.pc);
            call_helper(offsetof(a64abi::A64Helpers, field16_fn));
            if (dst_w != W0) a_.mov_reg(false, dst_w, W0);
            return true;
        }
        // Relocatable module: c.base is B.
        a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_base()));
        if (l->kind == Fix::High) {
            const std::uint32_t v = l->value + 0x8000u;
            a_.mov_imm32(W10, v);
            a_.add_reg(false, W9, W9, W10);
            a_.lsr_imm(false, dst_w, W9, 16);
        } else {
            a_.mov_imm32(W10, i.uimm());
            a_.add_reg(false, dst_w, W9, W10);
        }
        return true;
    }
    // signed 16-bit immediate/address offset in W10
    void emit_imm_w(const Insn &i, unsigned dst_w) {
        if (field_link(i)) {
            if (!emit_field_value(i, W10)) throw std::runtime_error("field expected");
            a_.sxth32(dst_w, W10);
        } else {
            a_.mov_imm32(dst_w, static_cast<std::uint32_t>(i.simm()));
        }
    }
    void emit_uimm_w(const Insn &i, unsigned dst_w) {
        if (field_link(i)) {
            if (!emit_field_value(i, W10)) throw std::runtime_error("field expected");
            a_.mov_reg(false, dst_w, W10);
            // and with 0xFFFF
            a_.mov_imm32(W11, 0xFFFFu);
            a_.and_reg(false, dst_w, dst_w, W11);
        } else {
            a_.mov_imm32(dst_w, i.uimm());
        }
    }
    // guest address (rs.w + imm) into W9
    void emit_address(const Insn &i) {
        if (field_link(i)) {
            ld_w(i.rs(), W9);
            if (!emit_field_value(i, W10)) throw std::runtime_error("field expected");
            a_.sxth32(W10, W10);
            a_.add_reg(false, W9, W9, W10);
        } else {
            const std::uint32_t simm = static_cast<std::uint32_t>(static_cast<std::int32_t>(i.simm()));
            ld_w(i.rs(), W9);
            if (!simm) return;
            if (simm <= 4095) a_.add_imm(false, W9, W9, simm);
            else { a_.mov_imm32(W10, simm); a_.add_reg(false, W9, W9, W10); }
        }
    }

    void emit_link_store(std::uint32_t ret) {
        a_.mov_imm32(W9, ret);
        a_.sxtw64(X9, W9);
        a_.str_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(31)));
    }

    // ---- simple MIPS instruction emitters ----
    void emit_set_w_addsub(const Insn &i, bool sub) {
        const unsigned rd = i.rd();
        if (!rd) return;
        ld_w(i.rs(), W10);
        ld_w(i.rt(), W11);
        if (sub) a_.sub_reg(false, W12, W10, W11);
        else a_.add_reg(false, W12, W10, W11);
        st_w_sx(rd, W12);
    }
    void emit_alu3_64(const Insn &i, int kind) { // 0 and,1 or,2 xor,3 nor,4 add,5 sub
        const unsigned rd = i.rd();
        if (!rd) return;
        ld_x(i.rs(), X10);
        ld_x(i.rt(), X11);
        switch (kind) {
        case 0: a_.and_reg(true, X12, X10, X11); break;
        case 1: a_.orr_reg(true, X12, X10, X11); break;
        case 2: a_.eor_reg(true, X12, X10, X11); break;
        case 3: a_.orr_reg(true, X12, X10, X11); a_.movn(true, 13, 0); a_.eor_reg(true, X12, X12, X13); break;
        case 4: a_.add_reg(true, X12, X10, X11); break;
        case 5: a_.sub_reg(true, X12, X10, X11); break;
        }
        st_x(rd, X12);
    }
    void emit_set_w_shift(const Insn &i, int kind) { // 0 sll,1 srl,2 sra imm; 3 sllv,4 srlv,5 srav
        const unsigned rd = i.rd();
        if (!rd) return;
        ld_w(i.rt(), W10);
        if (kind < 3) {
            const unsigned sa = i.sa();
            if (kind == 0) { if (!i.word) return; a_.lsl_imm(false, W11, W10, sa); }
            else if (kind == 1) a_.lsr_imm(false, W11, W10, sa);
            else a_.asr_imm(false, W11, W10, sa);
        } else {
            ld_w(i.rs(), W11);
            if (kind == 3) a_.lslv(false, W12, W10, W11);
            else if (kind == 4) a_.lsrv(false, W12, W10, W11);
            else a_.asrv(false, W12, W10, W11);
            st_w_sx(rd, W12);
            return;
        }
        st_w_sx(rd, W11);
    }
    void emit_shift64_imm(const Insn &i, int kind) { // 0 sll,1 srl,2 sra
        const unsigned rd = i.rd();
        if (!rd) return;
        ld_x(i.rt(), X10);
        const unsigned sh = i.op == Op::Dsll32 || i.op == Op::Dsrl32 || i.op == Op::Dsra32 ? i.sa() + 32u : i.sa();
        if (kind == 0) a_.lsl_imm(true, X11, X10, sh);
        else if (kind == 1) a_.lsr_imm(true, X11, X10, sh);
        else a_.asr_imm(true, X11, X10, sh);
        st_x(rd, X11);
    }
    void emit_shift64_var(const Insn &i, int kind) {
        const unsigned rd = i.rd();
        if (!rd) return;
        ld_x(i.rt(), X10);
        ld_w(i.rs(), W11);
        if (kind == 0) a_.lslv(true, X12, X10, X11);
        else if (kind == 1) a_.lsrv(true, X12, X10, X11);
        else a_.asrv(true, X12, X10, X11);
        st_x(rd, X12);
    }
    void emit_cmp_set(const Insn &i, bool is_signed, bool is_imm, bool less, bool trap) {
        // compare rs with rt (signed/unsigned 64) or rs with sign-extended simm
        ld_x(i.rs(), X9);
        if (is_imm) {
            a_.mov_imm64(X10, static_cast<std::uint64_t>(static_cast<std::int64_t>(i.simm())));
        } else ld_x(i.rt(), X10);
        const Cond cond = is_signed ? (less ? LT : GE) : (less ? LO : HS);
        // For trap we want cond true -> call trap; for set we want less? For slt: less true -> 1.
        if (trap) {
            a_.cmp_reg(true, X9, X10);
            Label skip = a_.label();
            a_.b_cond(static_cast<Cond>(cond ^ 1u), skip);
            a_.mov_reg(true, X0, X19);
            a_.mov_imm32(W1, i.pc);
            call_helper(offsetof(a64abi::A64Helpers, trap_fn));
            a_.bind(skip);
        } else {
            if (less) {
                a_.cmp_reg(true, X9, X10);
                a_.cset(true, X11, cond);
                st_x(i.rd(), X11);
            } else { // eq/ne cases
                a_.cmp_reg(true, X9, X10);
                a_.cset(true, X11, cond);
                st_x(i.rd(), X11);
            }
        }
    }
    void emit_trap_imm(const Insn &i, bool is_unsigned, int kind) {
        // kind: 0 ge, 1 lt, 2 eq, 3 ne
        ld_x(i.rs(), X9);
        a_.mov_imm64(X10, static_cast<std::uint64_t>(static_cast<std::int64_t>(i.simm())));
        a_.cmp_reg(true, X9, X10);
        Cond skip_cond;
        if (kind == 0) skip_cond = is_unsigned ? LO : LT;  // trap if >= -> skip if <
        else if (kind == 1) skip_cond = is_unsigned ? HS : GE; // trap if < -> skip if >=
        else if (kind == 2) skip_cond = NE; // trap if == -> skip if !=
        else skip_cond = EQ; // trap if != -> skip if ==
        Label skip = a_.label();
        a_.b_cond(skip_cond, skip);
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, i.pc);
        call_helper(offsetof(a64abi::A64Helpers, trap_fn));
        a_.bind(skip);
    }

    // ---- memory ----
    // Compute guest address in W9; fast path RAM (<32MiB) uses X10 = ram + addr.
    void emit_ram_guard(Label &slow, Label &done) {
        slow = a_.label();
        done = a_.label();
        a_.lsr_imm(false, W10, W9, 25);
        a_.cbnz(false, W10, slow);
        a_.add_reg_ext(true, X10, X22, W9, 2, 0);
    }
    void emit_load_node(const Insn &i, int size, bool sign, unsigned dst_guest, bool to_f, unsigned freg) {
        emit_address(i);
        Label slow = a_.label(), done = a_.label();
        a_.lsr_imm(false, W10, W9, 25);
        a_.cbnz(false, W10, slow);
        a_.add_reg_ext(true, X10, X22, W9, 2, 0);
        if (size == 1) a_.ldrb_uoff(W11, X10, 0);
        else if (size == 2) a_.ldrh_uoff(W11, X10, 0);
        else if (size == 4) a_.ldr_uoff(false, W11, X10, 0);
        else a_.ldr_uoff(true, X11, X10, 0);
        a_.b(done);
        a_.bind(slow);
        a_.mov_reg(false, W0, W9);
        std::size_t field = offsetof(a64abi::A64Helpers, slow_ld32);
        if (size == 1) field = offsetof(a64abi::A64Helpers, slow_ld8);
        else if (size == 2) field = offsetof(a64abi::A64Helpers, slow_ld16);
        else if (size == 8) field = offsetof(a64abi::A64Helpers, slow_ld64);
        call_helper(field);
        if (size == 8) a_.mov_reg(true, X11, X0);
        else a_.mov_reg(false, W11, W0);
        a_.bind(done);
        if (to_f) {
            a_.str_uoff(false, W11, X19, static_cast<std::uint32_t>(off_f(freg)));
            return;
        }
        if (!dst_guest) return; // read side effect only
        if (size == 1) {
            if (sign) { a_.sxtb64(X12, W11); a_.str_uoff(true, X12, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
            else { a_.uxtb32(W11, W11); a_.str_uoff(true, X11, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
        } else if (size == 2) {
            if (sign) { a_.sxth64(X12, W11); a_.str_uoff(true, X12, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
            else { a_.uxth32(W11, W11); a_.str_uoff(true, X11, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
        } else if (size == 4) {
            if (sign) { a_.sxtw64(X12, W11); a_.str_uoff(true, X12, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
            else { a_.str_uoff(true, X11, X19, static_cast<std::uint32_t>(off_r(dst_guest))); }
        } else {
            a_.str_uoff(true, X11, X19, static_cast<std::uint32_t>(off_r(dst_guest)));
        }
    }
    void emit_store_node(const Insn &i, int size, unsigned src_guest, bool from_f, unsigned freg) {
        emit_address(i);
        Label slow = a_.label(), done = a_.label();
        a_.lsr_imm(false, W10, W9, 25);
        a_.cbnz(false, W10, slow);
        a_.add_reg_ext(true, X10, X22, W9, 2, 0);
        if (from_f) {
            a_.ldr_uoff(false, W11, X19, static_cast<std::uint32_t>(off_f(freg)));
            a_.str_uoff(false, W11, X10, 0);
        } else if (size == 1) {
            ld_w(src_guest, W11);
            a_.strb_uoff(W11, X10, 0);
        } else if (size == 2) {
            ld_w(src_guest, W11);
            a_.strh_uoff(W11, X10, 0);
        } else if (size == 4) {
            ld_w(src_guest, W11);
            a_.str_uoff(false, W11, X10, 0);
        } else {
            ld_x(src_guest, X11);
            a_.str_uoff(true, X11, X10, 0);
        }
        a_.b(done);
        a_.bind(slow);
        a_.mov_reg(false, W0, W9);
        if (from_f) {
            a_.ldr_uoff(false, W1, X19, static_cast<std::uint32_t>(off_f(freg)));
            call_helper(offsetof(a64abi::A64Helpers, slow_st32));
        } else if (size == 1) {
            ld_w(src_guest, W1);
            call_helper(offsetof(a64abi::A64Helpers, slow_st8));
        } else if (size == 2) {
            ld_w(src_guest, W1);
            call_helper(offsetof(a64abi::A64Helpers, slow_st16));
        } else if (size == 4) {
            ld_w(src_guest, W1);
            call_helper(offsetof(a64abi::A64Helpers, slow_st32));
        } else {
            ld_x(src_guest, X1);
            call_helper(offsetof(a64abi::A64Helpers, slow_st64));
        }
        a_.bind(done);
    }
    void emit_unaligned(const Insn &i, std::size_t field, bool store, unsigned rt) {
        if (!store && !rt) return;
        emit_address(i);
        if (store) {
            add_cpu_ptr(X0, off_r(rt));
            a_.mov_reg(false, W1, W9);
        } else {
            add_cpu_ptr(X0, off_r(rt));
            a_.mov_reg(false, W1, W9);
        }
        call_helper(field);
    }
    void emit_lq(const Insn &i, unsigned rt) {
        // address & ~15
        emit_address(i);
        a_.lsr_imm(false, W9, W9, 4);
        a_.lsl_imm(false, W9, W9, 4);
        if (rt) {
            Label slow = a_.label(), done = a_.label();
            a_.lsr_imm(false, W10, W9, 25);
            a_.cbnz(false, W10, slow);
            a_.add_reg_ext(true, X10, X22, W9, 2, 0);
            a_.ldr_q_uoff(0, X10, 0);
            a_.str_q_uoff(0, X19, static_cast<std::uint32_t>(off_r(rt)));
            a_.b(done);
            a_.bind(slow);
            add_cpu_ptr(X0, off_r(rt));
            a_.mov_reg(false, W1, W9);
            call_helper(offsetof(a64abi::A64Helpers, ld128_reg));
            a_.bind(done);
        } else {
            Label slow = a_.label(), done = a_.label();
            a_.lsr_imm(false, W10, W9, 25);
            a_.cbnz(false, W10, slow);
            a_.add_reg_ext(true, X10, X22, W9, 2, 0);
            a_.ldr_q_uoff(0, X10, 0);
            a_.b(done);
            a_.bind(slow);
            a_.mov_reg(true, X0, XZR);
            a_.mov_reg(false, W1, W9);
            call_helper(offsetof(a64abi::A64Helpers, ld128_reg));
            a_.bind(done);
        }
    }
    void emit_sq(const Insn &i, unsigned rt) {
        emit_address(i);
        a_.lsr_imm(false, W9, W9, 4);
        a_.lsl_imm(false, W9, W9, 4);
        Label slow = a_.label(), done = a_.label();
        a_.lsr_imm(false, W10, W9, 25);
        a_.cbnz(false, W10, slow);
        a_.add_reg_ext(true, X10, X22, W9, 2, 0);
        a_.ldr_q_uoff(0, X19, static_cast<std::uint32_t>(off_r(rt)));
        a_.str_q_uoff(0, X10, 0);
        a_.b(done);
        a_.bind(slow);
        add_cpu_ptr(X0, off_r(rt));
        a_.mov_reg(false, W1, W9);
        call_helper(offsetof(a64abi::A64Helpers, st128_reg));
        a_.bind(done);
    }
    void emit_lqc2(const Insn &i, unsigned ft) {
        emit_address(i);
        a_.lsr_imm(false, W9, W9, 4);
        a_.lsl_imm(false, W9, W9, 4);
        if (ft) {
            Label slow = a_.label(), done = a_.label();
            a_.lsr_imm(false, W10, W9, 25);
            a_.cbnz(false, W10, slow);
            a_.add_reg_ext(true, X10, X22, W9, 2, 0);
            a_.ldr_q_uoff(0, X10, 0);
            a_.str_q_uoff(0, X19, static_cast<std::uint32_t>(off_vf(ft)));
            a_.b(done);
            a_.bind(slow);
            add_cpu_ptr(X0, off_vf(ft));
            a_.mov_reg(false, W1, W9);
            call_helper(offsetof(a64abi::A64Helpers, ld128_reg));
            a_.bind(done);
        } else {
            Label slow = a_.label(), done = a_.label();
            a_.lsr_imm(false, W10, W9, 25);
            a_.cbnz(false, W10, slow);
            a_.add_reg_ext(true, X10, X22, W9, 2, 0);
            a_.ldr_q_uoff(0, X10, 0);
            a_.b(done);
            a_.bind(slow);
            a_.mov_reg(true, X0, XZR);
            a_.mov_reg(false, W1, W9);
            call_helper(offsetof(a64abi::A64Helpers, ld128_reg));
            a_.bind(done);
        }
    }
    void emit_sqc2(const Insn &i, unsigned ft) {
        emit_address(i);
        a_.lsr_imm(false, W9, W9, 4);
        a_.lsl_imm(false, W9, W9, 4);
        Label slow = a_.label(), done = a_.label();
        a_.lsr_imm(false, W10, W9, 25);
        a_.cbnz(false, W10, slow);
        a_.add_reg_ext(true, X10, X22, W9, 2, 0);
        a_.ldr_q_uoff(0, X19, static_cast<std::uint32_t>(off_vf(ft)));
        a_.str_q_uoff(0, X10, 0);
        a_.b(done);
        a_.bind(slow);
        add_cpu_ptr(X0, off_vf(ft));
        a_.mov_reg(false, W1, W9);
        call_helper(offsetof(a64abi::A64Helpers, st128_reg));
        a_.bind(done);
    }

    void emit_mmi(std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e) {
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, op);
        a_.mov_imm32(W2, a);
        a_.mov_imm32(W3, b);
        a_.mov_imm32(W4, d);
        a_.mov_imm32(W5, e);
        call_helper(offsetof(a64abi::A64Helpers, mmi_op));
    }
    void emit_fpu(std::uint32_t op, std::uint32_t fd, std::uint32_t fs, std::uint32_t ft) {
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, op);
        a_.mov_imm32(W2, fd);
        a_.mov_imm32(W3, fs);
        a_.mov_imm32(W4, ft);
        call_helper(offsetof(a64abi::A64Helpers, fpu_op));
    }
    void emit_vu0(std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e, std::uint32_t f) {
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, op);
        a_.mov_imm32(W2, a);
        a_.mov_imm32(W3, b);
        a_.mov_imm32(W4, d);
        a_.mov_imm32(W5, e);
        a_.mov_imm32(W6, f);
        call_helper(offsetof(a64abi::A64Helpers, vu0_op));
    }
    std::uint32_t bcv_lane(const Insn &i) const { return i.ft() * 4u + i.bc(); } // lane index in vf words

    void emit_simple(const Insn &i) {
        const std::uint32_t rs = i.rs(), rt = i.rt(), rd = i.rd(), sa = i.sa();
        using enum Op;
        switch (i.op) {
        case Sll: emit_set_w_shift(i, 0); break;
        case Srl: emit_set_w_shift(i, 1); break;
        case Sra: emit_set_w_shift(i, 2); break;
        case Sllv: emit_set_w_shift(i, 3); break;
        case Srlv: emit_set_w_shift(i, 4); break;
        case Srav: emit_set_w_shift(i, 5); break;
        case Movz: case Movn: {
            if (!rd) break;
            ld_x(rt, X9); a_.cmp_imm(true, X9, 0);
            Label skip = a_.label();
            a_.b_cond(i.op == Movz ? NE : EQ, skip);
            ld_x(rs, X10); st_x(rd, X10);
            a_.bind(skip);
            break;
        }
        case Syscall:
            flush();
            st_pc_imm(i.pc + 4);
            a_.mov_reg(true, X0, X19);
            a_.mov_imm32(W1, i.pc);
            call_helper(offsetof(a64abi::A64Helpers, syscall_fn));
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_pc()));
            a_.mov_imm32(W10, i.pc + 4);
            a_.cmp_reg(false, W9, W10);
            {
                Label ok = a_.label();
                a_.b_cond(EQ, ok);
                emit_epilogue();
                a_.bind(ok);
            }
            break;
        case Break:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.pc);
            call_helper(offsetof(a64abi::A64Helpers, breakpoint_fn));
            break;
        case Sync: case Cache: case Pref: break;
        case Mfhi: case Mflo: case Mfhi1: case Mflo1: {
            if (!rd) break;
            const std::size_t base = (i.op == Mfhi || i.op == Mfhi1) ? off_hi() : off_lo();
            const std::size_t add = (i.op == Mfhi1 || i.op == Mflo1) ? 8 : 0;
            a_.ldr_uoff(true, X9, X19, static_cast<std::uint32_t>(base + add));
            st_x(rd, X9);
            break;
        }
        case Mthi: case Mtlo: case Mthi1: case Mtlo1: {
            const std::size_t base = (i.op == Mthi || i.op == Mthi1) ? off_hi() : off_lo();
            const std::size_t add = (i.op == Mthi1 || i.op == Mtlo1) ? 8 : 0;
            ld_x(rs, X9);
            a_.str_uoff(true, X9, X19, static_cast<std::uint32_t>(base + add));
            break;
        }
        case Dsllv: emit_shift64_var(i, 0); break;
        case Dsrlv: emit_shift64_var(i, 1); break;
        case Dsrav: emit_shift64_var(i, 2); break;
        case Mult: emit_mmi(a64abi::MmiMult, rd, rs, rt, 0); break;
        case Multu: emit_mmi(a64abi::MmiMultu, rd, rs, rt, 0); break;
        case Mult1: emit_mmi(a64abi::MmiMult1, rd, rs, rt, 0); break;
        case Multu1: emit_mmi(a64abi::MmiMultu1, rd, rs, rt, 0); break;
        case Madd: emit_mmi(a64abi::MmiMadd, rd, rs, rt, 0); break;
        case Maddu: emit_mmi(a64abi::MmiMaddu, rd, rs, rt, 0); break;
        case Madd1: emit_mmi(a64abi::MmiMadd1, rd, rs, rt, 0); break;
        case Maddu1: emit_mmi(a64abi::MmiMaddu1, rd, rs, rt, 0); break;
        case Div: emit_mmi(a64abi::MmiDiv, 0, rs, rt, 0); break;
        case Divu: emit_mmi(a64abi::MmiDivu, 0, rs, rt, 0); break;
        case Div1: emit_mmi(a64abi::MmiDiv1, 0, rs, rt, 0); break;
        case Divu1: emit_mmi(a64abi::MmiDivu1, 0, rs, rt, 0); break;
        case Add: case Addu: emit_set_w_addsub(i, false); break;
        case Sub: case Subu: emit_set_w_addsub(i, true); break;
        case And: emit_alu3_64(i, 0); break;
        case Or: emit_alu3_64(i, 1); break;
        case Xor: emit_alu3_64(i, 2); break;
        case Nor: emit_alu3_64(i, 3); break;
        case Mfsa:
            if (rd) { a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_sa())); st_x(rd, X9); }
            break;
        case Mtsa: {
            ld_w(rs, W9); a_.mov_imm32(W10, 15); a_.and_reg(false, W9, W9, W10);
            a_.str_uoff(false, W9, X19, static_cast<std::uint32_t>(off_sa())); break;
        }
        case Mtsab: case Mtsah: {
            ld_w(rs, W9);
            a_.mov_imm32(W10, i.uimm()); a_.eor_reg(false, W9, W9, W10);
            if (i.op == Mtsab) { a_.mov_imm32(W10, 15); a_.and_reg(false, W9, W9, W10); }
            else { a_.mov_imm32(W10, 7); a_.and_reg(false, W9, W9, W10); a_.lsl_imm(false, W9, W9, 1); }
            a_.str_uoff(false, W9, X19, static_cast<std::uint32_t>(off_sa()));
            break;
        }
        case Slt: case Sltu: {
            if (!rd) break;
            ld_x(rs, X9); ld_x(rt, X10);
            a_.cmp_reg(true, X9, X10);
            a_.cset(true, X11, i.op == Slt ? LT : LO);
            st_x(rd, X11);
            break;
        }
        case Dadd: case Daddu: emit_alu3_64(i, 4); break;
        case Dsub: case Dsubu: emit_alu3_64(i, 5); break;
        case Tge: case Tgeu: case Tlt: case Tltu: case Teq: case Tne: {
            ld_x(rs, X9); ld_x(rt, X10);
            a_.cmp_reg(true, X9, X10);
            Cond cond;
            if (i.op == Tge) cond = LT; // skip if <
            else if (i.op == Tlt) cond = GE; // skip if >=
            else if (i.op == Tgeu) cond = LO;
            else if (i.op == Tltu) cond = HS;
            else if (i.op == Teq) cond = NE;
            else cond = EQ;
            Label skip = a_.label(); a_.b_cond(cond, skip);
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.pc);
            call_helper(offsetof(a64abi::A64Helpers, trap_fn));
            a_.bind(skip);
            break;
        }
        case Tgei: emit_trap_imm(i, false, 0); break;
        case Tgeiu: emit_trap_imm(i, true, 0); break;
        case Tlti: emit_trap_imm(i, false, 1); break;
        case Tltiu: emit_trap_imm(i, true, 1); break;
        case Teqi: emit_trap_imm(i, false, 2); break;
        case Tnei: emit_trap_imm(i, false, 3); break;
        case Dsll: emit_shift64_imm(i, 0); break;
        case Dsrl: emit_shift64_imm(i, 1); break;
        case Dsra: emit_shift64_imm(i, 2); break;
        case Dsll32: emit_shift64_imm(i, 0); break;
        case Dsrl32: emit_shift64_imm(i, 1); break;
        case Dsra32: emit_shift64_imm(i, 2); break;
        case Addi: case Addiu: {
            if (!rt) break;
            ld_w(rs, W9); emit_imm_w(i, W10);
            a_.add_reg(false, W11, W9, W10);
            st_w_sx(rt, W11);
            break;
        }
        case Slti: case Sltiu: {
            if (!rt) break;
            ld_x(rs, X9);
            a_.mov_imm64(X10, static_cast<std::uint64_t>(static_cast<std::int64_t>(i.simm())));
            a_.cmp_reg(true, X9, X10);
            a_.cset(true, X11, i.op == Slti ? LT : LO);
            st_x(rt, X11);
            break;
        }
        case Andi: case Ori: case Xori: {
            if (!rt) break;
            ld_x(rs, X9); emit_uimm_w(i, W10);
            a_.mov_reg(true, X10, X10); // zero extend w10 -> x10
            if (i.op == Andi) a_.and_reg(true, X11, X9, X10);
            else if (i.op == Ori) a_.orr_reg(true, X11, X9, X10);
            else a_.eor_reg(true, X11, X9, X10);
            st_x(rt, X11);
            break;
        }
        case Lui: {
            if (!rt) break;
            if (field_link(i)) {
                emit_field_value(i, W10);
                a_.lsl_imm(false, W10, W10, 16);
                a_.sxtw64(X11, W10);
                st_x(rt, X11);
            } else {
                a_.mov_imm32(W10, i.uimm() << 16);
                a_.sxtw64(X11, W10);
                st_x(rt, X11);
            }
            break;
        }
        case Daddi: case Daddiu: {
            if (!rt) break;
            ld_x(rs, X9);
            if (field_link(i)) {
                emit_field_value(i, W10);
                a_.sxth32(W10, W10);
                a_.sxtw64(X10, W10);
            } else {
                a_.mov_imm64(X10, static_cast<std::uint64_t>(static_cast<std::int64_t>(i.simm())));
            }
            a_.add_reg(true, X11, X9, X10);
            st_x(rt, X11);
            break;
        }
        case Ldl: if (rt) emit_unaligned(i, offsetof(a64abi::A64Helpers, ldl_fn), false, rt); break;
        case Ldr: if (rt) emit_unaligned(i, offsetof(a64abi::A64Helpers, ldr_fn), false, rt); break;
        case Lwl: if (rt) emit_unaligned(i, offsetof(a64abi::A64Helpers, lwl_fn), false, rt); break;
        case Lwr: if (rt) emit_unaligned(i, offsetof(a64abi::A64Helpers, lwr_fn), false, rt); break;
        case Sdl: emit_unaligned(i, offsetof(a64abi::A64Helpers, sdl_fn), true, rt); break;
        case Sdr: emit_unaligned(i, offsetof(a64abi::A64Helpers, sdr_fn), true, rt); break;
        case Swl: emit_unaligned(i, offsetof(a64abi::A64Helpers, swl_fn), true, rt); break;
        case Swr: emit_unaligned(i, offsetof(a64abi::A64Helpers, swr_fn), true, rt); break;
        case Lq: emit_lq(i, rt); break;
        case Sq: emit_sq(i, rt); break;
        case Lb: emit_load_node(i, 1, true, rt, false, 0); break;
        case Lbu: emit_load_node(i, 1, false, rt, false, 0); break;
        case Lh: emit_load_node(i, 2, true, rt, false, 0); break;
        case Lhu: emit_load_node(i, 2, false, rt, false, 0); break;
        case Lw: emit_load_node(i, 4, true, rt, false, 0); break;
        case Lwu: emit_load_node(i, 4, false, rt, false, 0); break;
        case Ld: emit_load_node(i, 8, false, rt, false, 0); break;
        case Sb: emit_store_node(i, 1, rt, false, 0); break;
        case Sh: emit_store_node(i, 2, rt, false, 0); break;
        case Sw: emit_store_node(i, 4, rt, false, 0); break;
        case Sd: emit_store_node(i, 8, rt, false, 0); break;
        case Lwc1: emit_load_node(i, 4, false, 0, true, i.ft()); break;
        case Swc1: emit_store_node(i, 4, 0, true, i.ft()); break;
        case Lqc2: emit_lqc2(i, i.ft()); break;
        case Sqc2: emit_sqc2(i, i.ft()); break;
        // MMI
        case Plzcw: if (rd) emit_mmi(a64abi::MmiPlzcw, rd, rs, 0, 0); break;
        case Pmfhl: if (rd) emit_mmi(a64abi::MmiPmfhl, rd, 0, 0, sa); break;
        case Pmthl: emit_mmi(a64abi::MmiPmthl, 0, rs, 0, 0); break;
        case Psllh: if (rd) emit_mmi(a64abi::MmiPsllh, rd, 0, rt, sa); break;
        case Psrlh: if (rd) emit_mmi(a64abi::MmiPsrlh, rd, 0, rt, sa); break;
        case Psrah: if (rd) emit_mmi(a64abi::MmiPsrah, rd, 0, rt, sa); break;
        case Psllw: if (rd) emit_mmi(a64abi::MmiPsllw, rd, 0, rt, sa); break;
        case Psrlw: if (rd) emit_mmi(a64abi::MmiPsrlw, rd, 0, rt, sa); break;
        case Psraw: if (rd) emit_mmi(a64abi::MmiPsraw, rd, 0, rt, sa); break;
#define MMI3_CASE(NAME, ID) case NAME: if (rd) emit_mmi(a64abi::ID, rd, rs, rt, 0); break;
        MMI3_CASE(Paddw, MmiPaddw) MMI3_CASE(Psubw, MmiPsubw) MMI3_CASE(Pcgtw, MmiPcgtw) MMI3_CASE(Pmaxw, MmiPmaxw)
        MMI3_CASE(Paddh, MmiPaddh) MMI3_CASE(Psubh, MmiPsubh) MMI3_CASE(Pcgth, MmiPcgth) MMI3_CASE(Pmaxh, MmiPmaxh)
        MMI3_CASE(Paddb, MmiPaddb) MMI3_CASE(Psubb, MmiPsubb) MMI3_CASE(Pcgtb, MmiPcgtb)
        MMI3_CASE(Paddsw, MmiPaddsw) MMI3_CASE(Psubsw, MmiPsubsw) MMI3_CASE(Pextlw, MmiPextlw) MMI3_CASE(Ppacw, MmiPpacw)
        MMI3_CASE(Paddsh, MmiPaddsh) MMI3_CASE(Psubsh, MmiPsubsh) MMI3_CASE(Pextlh, MmiPextlh) MMI3_CASE(Ppach, MmiPpach)
        MMI3_CASE(Paddsb, MmiPaddsb) MMI3_CASE(Psubsb, MmiPsubsb) MMI3_CASE(Pextlb, MmiPextlb) MMI3_CASE(Ppacb, MmiPpacb)
        MMI3_CASE(Pceqw, MmiPceqw) MMI3_CASE(Pminw, MmiPminw) MMI3_CASE(Padsbh, MmiPadsbh) MMI3_CASE(Pceqh, MmiPceqh) MMI3_CASE(Pminh, MmiPminh) MMI3_CASE(Pceqb, MmiPceqb)
        MMI3_CASE(Padduw, MmiPadduw) MMI3_CASE(Psubuw, MmiPsubuw) MMI3_CASE(Pextuw, MmiPextuw) MMI3_CASE(Padduh, MmiPadduh) MMI3_CASE(Psubuh, MmiPsubuh) MMI3_CASE(Pextuh, MmiPextuh)
        MMI3_CASE(Paddub, MmiPaddub) MMI3_CASE(Psubub, MmiPsubub) MMI3_CASE(Pextub, MmiPextub)
        MMI3_CASE(Psllvw, MmiPsllvw) MMI3_CASE(Psrlvw, MmiPsrlvw) MMI3_CASE(Psravw, MmiPsravw)
        MMI3_CASE(Pinth, MmiPinth) MMI3_CASE(Pinteh, MmiPinteh) MMI3_CASE(Pcpyld, MmiPcpyld) MMI3_CASE(Pcpyud, MmiPcpyud)
        MMI3_CASE(Pand, MmiPand) MMI3_CASE(Pxor, MmiPxor) MMI3_CASE(Por, MmiPor) MMI3_CASE(Pnor, MmiPnor)
#undef MMI3_CASE
#define MMI2_CASE(NAME, ID) case NAME: if (rd) emit_mmi(a64abi::ID, rd, 0, rt, 0); break;
        MMI2_CASE(Pext5, MmiPext5) MMI2_CASE(Ppac5, MmiPpac5) MMI2_CASE(Pabsw, MmiPabsw) MMI2_CASE(Pabsh, MmiPabsh)
        MMI2_CASE(Pexeh, MmiPexeh) MMI2_CASE(Prevh, MmiPrevh) MMI2_CASE(Pexew, MmiPexew) MMI2_CASE(Prot3w, MmiProt3w)
        MMI2_CASE(Pexch, MmiPexch) MMI2_CASE(Pcpyh, MmiPcpyh) MMI2_CASE(Pexcw, MmiPexcw)
#undef MMI2_CASE
        case Qfsrv: if (rd) emit_mmi(a64abi::MmiQfsrv, rd, rs, rt, 0); break;
        case Pmaddw: emit_mmi(a64abi::MmiPmaddw, rd, rs, rt, 0); break;
        case Pmsubw: emit_mmi(a64abi::MmiPmsubw, rd, rs, rt, 0); break;
        case Pmadduw: emit_mmi(a64abi::MmiPmadduw, rd, rs, rt, 0); break;
        case Pmultw: emit_mmi(a64abi::MmiPmultw, rd, rs, rt, 0); break;
        case Pmultuw: emit_mmi(a64abi::MmiPmultuw, rd, rs, rt, 0); break;
        case Pmulth: emit_mmi(a64abi::MmiPmulth, rd, rs, rt, 0); break;
        case Pmaddh: emit_mmi(a64abi::MmiPmaddh, rd, rs, rt, 0); break;
        case Pmsubh: emit_mmi(a64abi::MmiPmsubh, rd, rs, rt, 0); break;
        case Phmadh: emit_mmi(a64abi::MmiPhmadh, rd, rs, rt, 0); break;
        case Phmsbh: emit_mmi(a64abi::MmiPhmsbh, rd, rs, rt, 0); break;
        case Pdivw: emit_mmi(a64abi::MmiPdivw, 0, rs, rt, 0); break;
        case Pdivuw: emit_mmi(a64abi::MmiPdivuw, 0, rs, rt, 0); break;
        case Pdivbw: emit_mmi(a64abi::MmiPdivbw, 0, rs, rt, 0); break;
        case Pmfhi: if (rd) emit_mmi(a64abi::MmiPmfhi, rd, 0, 0, 0); break;
        case Pmflo: if (rd) emit_mmi(a64abi::MmiPmflo, rd, 0, 0, 0); break;
        case Pmthi: emit_mmi(a64abi::MmiPmthi, 0, rs, 0, 0); break;
        case Pmtlo: emit_mmi(a64abi::MmiPmtlo, 0, rs, 0, 0); break;
        // COP0 / COP1
        case Mfc0: if (rt) {
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, rd); a_.mov_imm32(W2, i.word & 7u);
            call_helper(offsetof(a64abi::A64Helpers, mfc0_fn));
            st_w_sx(rt, W0); break;
        } break;
        case Mtc0:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, rd); ld_w(rt, W2);
            call_helper(offsetof(a64abi::A64Helpers, mtc0_fn)); break;
        case Ei: case Di:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.op == Ei ? 1u : 0u);
            call_helper(offsetof(a64abi::A64Helpers, set_interrupts_fn)); break;
        case Tlbr: case Tlbwi: case Tlbwr: case Tlbp:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.pc); a_.mov_imm32(W2, static_cast<std::uint32_t>(i.op));
            call_helper(offsetof(a64abi::A64Helpers, stop_fn));
            break;
        case Mfc1: if (rt) { a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_f(i.fs()))); st_w_sx(rt, W9); } break;
        case Mtc1: ld_w(rt, W9); a_.str_uoff(false, W9, X19, static_cast<std::uint32_t>(off_f(i.fs()))); break;
        case Cfc1: if (rt) {
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.fs());
            call_helper(offsetof(a64abi::A64Helpers, cfc1_fn));
            st_w_sx(rt, W0); break;
        } break;
        case Ctc1:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.fs()); ld_w(rt, W2);
            call_helper(offsetof(a64abi::A64Helpers, ctc1_fn)); break;
        case AddS: emit_fpu(a64abi::FpuAddS, i.fd(), i.fs(), i.ft()); break;
        case SubS: emit_fpu(a64abi::FpuSubS, i.fd(), i.fs(), i.ft()); break;
        case MulS: emit_fpu(a64abi::FpuMulS, i.fd(), i.fs(), i.ft()); break;
        case DivS: emit_fpu(a64abi::FpuDivS, i.fd(), i.fs(), i.ft()); break;
        case SqrtS: emit_fpu(a64abi::FpuSqrtS, i.fd(), i.ft(), 0); break;
        case AbsS: emit_fpu(a64abi::FpuAbsS, i.fd(), i.fs(), i.ft()); break;
        case MovS: emit_fpu(a64abi::FpuMovS, i.fd(), i.fs(), i.ft()); break;
        case NegS: emit_fpu(a64abi::FpuNegS, i.fd(), i.fs(), i.ft()); break;
        case RsqrtS: emit_fpu(a64abi::FpuRsqrtS, i.fd(), i.fs(), i.ft()); break;
        case AddaS: emit_fpu(a64abi::FpuAddaS, i.fd(), i.fs(), i.ft()); break;
        case SubaS: emit_fpu(a64abi::FpuSubaS, i.fd(), i.fs(), i.ft()); break;
        case MulaS: emit_fpu(a64abi::FpuMulaS, i.fd(), i.fs(), i.ft()); break;
        case MaddS: emit_fpu(a64abi::FpuMaddS, i.fd(), i.fs(), i.ft()); break;
        case MsubS: emit_fpu(a64abi::FpuMsubS, i.fd(), i.fs(), i.ft()); break;
        case MaddaS: emit_fpu(a64abi::FpuMaddaS, i.fd(), i.fs(), i.ft()); break;
        case MsubaS: emit_fpu(a64abi::FpuMsubaS, i.fd(), i.fs(), i.ft()); break;
        case CvtWS: emit_fpu(a64abi::FpuCvtWS, i.fd(), i.fs(), i.ft()); break;
        case CvtSW: emit_fpu(a64abi::FpuCvtSW, i.fd(), i.fs(), i.ft()); break;
        case MaxS: emit_fpu(a64abi::FpuMaxS, i.fd(), i.fs(), i.ft()); break;
        case MinS: emit_fpu(a64abi::FpuMinS, i.fd(), i.fs(), i.ft()); break;
        case CF: emit_fpu(a64abi::FpuCF, 0, 0, 0); break;
        case CEq: emit_fpu(a64abi::FpuCEq, 0, i.fs(), i.ft()); break;
        case CLt: emit_fpu(a64abi::FpuCLt, 0, i.fs(), i.ft()); break;
        case CLe: emit_fpu(a64abi::FpuCLe, 0, i.fs(), i.ft()); break;
        // COP2 / VU0
        case Qmfc2: {
            if (i.word & 1u) { a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, vu0_wait_fn)); }
            if (rt) {
                a_.ldr_uoff(true, X9, X19, static_cast<std::uint32_t>(off_vf(i.fs())));
                a_.ldr_uoff(true, X10, X19, static_cast<std::uint32_t>(off_vf(i.fs()) + 8));
                a_.str_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(rt)));
                a_.str_uoff(true, X10, X19, static_cast<std::uint32_t>(off_r(rt) + 8));
            }
            break;
        }
        case Qmtc2: {
            if (i.word & 1u) { a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, vu0_wait_fn)); }
            if (i.fs()) {
                a_.ldr_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(i.rt())));
                a_.ldr_uoff(true, X10, X19, static_cast<std::uint32_t>(off_r(i.rt()) + 8));
                a_.str_uoff(true, X9, X19, static_cast<std::uint32_t>(off_vf(i.fs())));
                a_.str_uoff(true, X10, X19, static_cast<std::uint32_t>(off_vf(i.fs()) + 8));
            }
            break;
        }
        case Cfc2: {
            if (!rt) break;
            if (i.fs() < 16) {
                a_.ldrh_uoff(W9, X19, static_cast<std::uint32_t>(off_vi(i.fs())));
                st_w_sx(rt, W9);
            } else {
                a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.fs());
                call_helper(offsetof(a64abi::A64Helpers, cfc2_fn));
                st_w_sx(rt, W0);
            }
            break;
        }
        case Ctc2: {
            if (i.fs() < 16) {
                a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.fs()); ld_w(rt, W2);
                call_helper(offsetof(a64abi::A64Helpers, set_vi_fn));
            } else {
                a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.fs()); ld_w(rt, W2);
                call_helper(offsetof(a64abi::A64Helpers, ctc2_fn));
            }
            break;
        }
#define VU_BC_CASE(NAME, ID) case NAME: emit_vu0(a64abi::ID, i.dest(), i.fd(), i.fs(), bcv_lane(i), 0); break;
#define VU_Q_CASE(NAME, ID, EXTRA) case NAME: emit_vu0(a64abi::ID, i.dest(), i.fd(), i.fs(), 0, EXTRA); break;
        VU_BC_CASE(Vaddbc, VuAddbc) VU_BC_CASE(Vsubbc, VuSubbc) VU_BC_CASE(Vmaddbc, VuMaddbc) VU_BC_CASE(Vmsubbc, VuMsubbc)
        VU_BC_CASE(Vmaxbc, VuMaxbc) VU_BC_CASE(Vminibc, VuMinibc) VU_BC_CASE(Vmulbc, VuMulbc)
        case Vmulq: emit_vu0(a64abi::VuMulq, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmaxi: emit_vu0(a64abi::VuMaxi, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmuli: emit_vu0(a64abi::VuMuli, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vminii: emit_vu0(a64abi::VuMinii, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vaddq: emit_vu0(a64abi::VuAddq, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmaddq: emit_vu0(a64abi::VuMaddq, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vaddi: emit_vu0(a64abi::VuAddi, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmaddi: emit_vu0(a64abi::VuMaddi, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vsubq: emit_vu0(a64abi::VuSubq, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmsubq: emit_vu0(a64abi::VuMsubq, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vsubi: emit_vu0(a64abi::VuSubi, i.dest(), i.fd(), i.fs(), 0, 0); break;
        case Vmsubi: emit_vu0(a64abi::VuMsubi, i.dest(), i.fd(), i.fs(), 0, 0); break;
#define VU_VEC_CASE(NAME, ID) case NAME: emit_vu0(a64abi::ID, i.dest(), i.fd(), i.fs(), i.ft(), 0); break;
        VU_VEC_CASE(Vadd, VuAdd) VU_VEC_CASE(Vmadd, VuMadd) VU_VEC_CASE(Vmul, VuMul) VU_VEC_CASE(Vmax, VuMax)
        VU_VEC_CASE(Vsub, VuSub) VU_VEC_CASE(Vmsub, VuMsub) VU_VEC_CASE(Vmini, VuMini)
#undef VU_VEC_CASE
        case Vopmsub: emit_vu0(a64abi::VuOpmsub, 0, i.fd(), i.fs(), i.ft(), 0); break;
        case Viadd: emit_vu0(a64abi::VuViadd, i.fd(), i.fs(), i.ft(), 0, 0); break;
        case Visub: emit_vu0(a64abi::VuVisub, i.fd(), i.fs(), i.ft(), 0, 0); break;
        case Viaddi: emit_vu0(a64abi::VuViaddi, i.ft(), i.fs(), 0, 0, static_cast<std::uint32_t>(i.imm5())); break;
        case Viand: emit_vu0(a64abi::VuViand, i.fd(), i.fs(), i.ft(), 0, 0); break;
        case Vior: emit_vu0(a64abi::VuVior, i.fd(), i.fs(), i.ft(), 0, 0); break;
        case Vcallms:
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.imm15() * 8u);
            call_helper(offsetof(a64abi::A64Helpers, vcallms_fn)); break;
        case Vcallmsr:
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_vu_cmsar0()));
            a_.lsl_imm(false, W9, W9, 3);
            a_.mov_reg(true, X0, X19); a_.mov_reg(false, W1, W9);
            call_helper(offsetof(a64abi::A64Helpers, vcallms_fn)); break;
#define VU_ABC_CASE(NAME, ID) case NAME: emit_vu0(a64abi::ID, i.dest(), i.fs(), 0, bcv_lane(i), 0); break;
        VU_ABC_CASE(Vaddabc, VuAddabc) VU_ABC_CASE(Vsubabc, VuSubabc) VU_ABC_CASE(Vmaddabc, VuMaddabc) VU_ABC_CASE(Vmsubabc, VuMsubabc) VU_ABC_CASE(Vmulabc, VuMulabc)
#undef VU_ABC_CASE
        case Vmulaq: emit_vu0(a64abi::VuMulaq, i.dest(), i.fs(), 0, 0, 0); break;
        case Vmulai: emit_vu0(a64abi::VuMulai, i.dest(), i.fs(), 0, 0, 0); break;
        case Vaddaq: emit_vu0(a64abi::VuAddaq, i.dest(), i.fs(), 0, 0, 0); break;
        case Vmaddaq: emit_vu0(a64abi::VuMaddaq, i.dest(), i.fs(), 0, 0, 0); break;
        case Vaddai: emit_vu0(a64abi::VuAddai, i.dest(), i.fs(), 0, 0, 0); break;
        case Vmaddai: emit_vu0(a64abi::VuMaddai, i.dest(), i.fs(), 0, 0, 0); break;
        case Vsubaq: emit_vu0(a64abi::VuSubaq, i.dest(), i.fs(), 0, 0, 0); break;
        case Vmsubaq: emit_vu0(a64abi::VuMsubaq, i.dest(), i.fs(), 0, 0, 0); break;
        case Vsubai: emit_vu0(a64abi::VuSubai, i.dest(), i.fs(), 0, 0, 0); break;
        case Vmsubai: emit_vu0(a64abi::VuMsubai, i.dest(), i.fs(), 0, 0, 0); break;
        case Vadda: emit_vu0(a64abi::VuAdda, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vmadda: emit_vu0(a64abi::VuMadda, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vmula: emit_vu0(a64abi::VuMula, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vsuba: emit_vu0(a64abi::VuSuba, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vmsuba: emit_vu0(a64abi::VuMsuba, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vopmula: emit_vu0(a64abi::VuOpmula, 0, i.fs(), i.ft(), 0, 0); break;
        case Vitof0: emit_vu0(a64abi::VuItOf0, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vitof4: emit_vu0(a64abi::VuItOf4, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vitof12: emit_vu0(a64abi::VuItOf12, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vitof15: emit_vu0(a64abi::VuItOf15, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vftoi0: emit_vu0(a64abi::VuFtoI0, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vftoi4: emit_vu0(a64abi::VuFtoI4, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vftoi12: emit_vu0(a64abi::VuFtoI12, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vftoi15: emit_vu0(a64abi::VuFtoI15, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vabs: emit_vu0(a64abi::VuAbs, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vmove: emit_vu0(a64abi::VuMove, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vmr32: emit_vu0(a64abi::VuMr32, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vclip: emit_vu0(a64abi::VuClip, 0, i.fs(), i.ft(), 0, 0); break;
        case Vnop: case Vwaitq: break;
        case Vlqi: emit_vu0(a64abi::VuLqi, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vsqi: emit_vu0(a64abi::VuSqi, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vlqd: emit_vu0(a64abi::VuLqd, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vsqd: emit_vu0(a64abi::VuSqd, i.dest(), i.fs(), i.ft(), 0, 0); break;
        case Vdiv: emit_vu0(a64abi::VuDiv, 0, i.fs(), i.ft(), (i.word >> 21) & 3u, (i.word >> 23) & 3u); break;
        case Vsqrt: emit_vu0(a64abi::VuSqrt, 0, 0, i.ft(), (i.word >> 23) & 3u, 0); break;
        case Vrsqrt: emit_vu0(a64abi::VuRsqrt, 0, i.fs(), i.ft(), (i.word >> 21) & 3u, (i.word >> 23) & 3u); break;
        case Vmtir: emit_vu0(a64abi::VuVmtir, 0, i.fs(), i.ft(), (i.word >> 21) & 3u, 0); break;
        case Vmfir: emit_vu0(a64abi::VuVmfir, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vilwr: emit_vu0(a64abi::VuVilwr, 0, i.fs(), i.ft(), static_cast<std::uint32_t>(std::countl_zero(i.dest() << 28)), 0); break;
        case Viswr: emit_vu0(a64abi::VuViswr, i.dest(), i.ft(), i.fs(), 0, 0); break;
        case Vrnext: emit_vu0(a64abi::VuRnext, i.dest(), i.ft(), 0, 0, 0); break;
        case Vrget: emit_vu0(a64abi::VuRget, i.dest(), i.ft(), 0, 0, 0); break;
        case Vrinit: emit_vu0(a64abi::VuRinit, 0, i.fs(), 0, (i.word >> 21) & 3u, 0); break;
        case Vrxor: emit_vu0(a64abi::VuRxor, 0, i.fs(), 0, (i.word >> 21) & 3u, 0); break;
        case Invalid:
        default:
            flush();
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, i.pc); a_.mov_imm32(W2, static_cast<std::uint32_t>(i.op));
            call_helper(offsetof(a64abi::A64Helpers, stop_fn));
            emit_epilogue();
            break;
        }
    }

    // Evaluate branch condition into W25 (0/1).
    void emit_condition(const Insn &i) {
        using enum Op;
        auto set_cmp = [&](unsigned cmp_cond, bool on_x, unsigned a, unsigned b, bool is_imm0 = false) {
            if (on_x) a_.ldr_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(a)));
            else a_.ldr_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(a)));
            a_.ldr_uoff(true, X10, X19, static_cast<std::uint32_t>(off_r(b)));
            a_.cmp_reg(true, X9, X10);
            a_.cset(true, 25, static_cast<Cond>(cmp_cond));
            (void)is_imm0;
        };
        switch (i.op) {
        case Beq: case Beql: set_cmp(EQ, true, i.rs(), i.rt()); break;
        case Bne: case Bnel: set_cmp(NE, true, i.rs(), i.rt()); break;
        case Blez: case Blezl: {
            ld_x(i.rs(), X9); a_.cmp_imm(true, X9, 0); a_.cset(true, 25, LE); break;
        }
        case Bgtz: case Bgtzl: {
            ld_x(i.rs(), X9); a_.cmp_imm(true, X9, 0); a_.cset(true, 25, GT); break;
        }
        case Bltz: case Bltzl: case Bltzal: case Bltzall: {
            ld_x(i.rs(), X9); a_.cmp_imm(true, X9, 0); a_.cset(true, 25, LT); break;
        }
        case Bgez: case Bgezl: case Bgezal: case Bgezall: {
            ld_x(i.rs(), X9); a_.cmp_imm(true, X9, 0); a_.cset(true, 25, GE); break;
        }
        case Bc0f: case Bc0fl: {
            a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, cpcond0_fn));
            a_.cmp_imm(false, W0, 0); a_.cset(true, 25, EQ); break;
        }
        case Bc0t: case Bc0tl: {
            a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, cpcond0_fn));
            a_.cmp_imm(false, W0, 0); a_.cset(true, 25, NE); break;
        }
        case Bc1f: case Bc1fl: {
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_fcr31()));
            a_.mov_imm32(W10, 1u << 23); a_.and_reg(false, W9, W9, W10);
            a_.cmp_imm(false, W9, 0); a_.cset(true, 25, EQ); break;
        }
        case Bc1t: case Bc1tl: {
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_fcr31()));
            a_.mov_imm32(W10, 1u << 23); a_.and_reg(false, W9, W9, W10);
            a_.cmp_imm(false, W9, 0); a_.cset(true, 25, NE); break;
        }
        case Bc2f: case Bc2fl: {
            a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, vu0_busy_fn));
            a_.cmp_imm(false, W0, 0); a_.cset(true, 25, EQ); break;
        }
        case Bc2t: case Bc2tl: {
            a_.mov_reg(true, X0, X19); call_helper(offsetof(a64abi::A64Helpers, vu0_busy_fn));
            a_.cmp_imm(false, W0, 0); a_.cset(true, 25, NE); break;
        }
        default: throw std::runtime_error("a64 codegen: no condition");
        }
    }

    void emit_delay(const Insn &ds) {
        if (ds.op == Op::Invalid || has_delay_slot(ds.op) || ds.op == Op::Syscall) {
            a_.mov_reg(true, X0, X19); a_.mov_imm32(W1, ds.pc); a_.mov_imm32(W2, static_cast<std::uint32_t>(Op::Invalid));
            call_helper(offsetof(a64abi::A64Helpers, stop_fn));
            emit_epilogue();
            return;
        }
        emit_simple(ds);
    }

    void emit_jump_target(std::uint32_t t, std::uint32_t from) {
        if (t <= from) emit_preempt_check(t);
        if (in_unit(t) && p_.is_code(t)) {
            a_.b(label_for(t));
        } else if (p_.is_code(t)) {
            emit_tail_unit(t);
        } else {
            st_pc_imm(pcvalue(t));
            emit_tail_dispatch();
        }
    }

    bool emit_call_to(std::uint32_t t, std::uint32_t ret) {
        if (p_.is_code(t)) {
            Label fail = a_.label(), ok = a_.label(), done = a_.label();
            a_.cmp_imm(false, W20, static_cast<std::uint32_t>(kMaxDepth));
            a_.b_cond(CS, fail);
            if (relocatable_) {
                // fixed module relocations are absolute; SNR2 modules set c.base
                ld_x(0, X9); // placeholder not needed for fixed modules
            }
            a_.mov_reg(true, X0, X19);
            a_.mov_imm32(W1, id_of(t));
            a_.add_imm(false, W2, W20, 1);
            a_.adr_label(X16, unit_labels_[layout_.unit_of(t)]);
            a_.blr(X16);
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_pc()));
            a_.mov_imm32(W10, ret);
            a_.cmp_reg(false, W9, W10);
            a_.b_cond(EQ, ok);
            emit_epilogue();
            a_.bind(ok);
            a_.b(done);
            a_.bind(fail);
            st_pc_imm(pcvalue(t));
            emit_epilogue();
            a_.bind(done);
        } else {
            Label ok = a_.label();
            a_.mov_reg(true, X0, X19);
            a_.mov_imm32(W1, pcvalue(t));
            a_.add_imm(false, W2, W20, 1);
            call_helper(offsetof(a64abi::A64Helpers, call_fn));
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_pc()));
            a_.mov_imm32(W10, ret);
            a_.cmp_reg(false, W9, W10);
            a_.b_cond(EQ, ok);
            emit_epilogue();
            a_.bind(ok);
        }
        return true;
    }

    void emit_control(const Insn &i, const Insn &ds) {
        using enum Op;
        const std::uint32_t a = i.pc, ret = a + 8;
        sub_budget(pending_ + 2);
        pending_ = 0;
        const std::uint32_t t = i.branch_target_of();
        if (dynamic_jump(a)) throw std::runtime_error("a64 codegen: dynamic linked jump not supported yet");
        switch (i.op) {
        case Jal: {
            emit_link_store(ret);
            emit_delay(ds);
            emit_call_to(t, ret);
            break;
        }
        case Bltzal: case Bgezal: {
            emit_condition(i);
            emit_link_store(ret);
            emit_delay(ds);
            Label skip = a_.label();
            a_.cbz(false, 25, skip);
            emit_call_to(t, ret);
            a_.bind(skip);
            break;
        }
        case Bltzall: case Bgezall: {
            emit_condition(i);
            emit_delay(ds);
            Label skip = a_.label();
            a_.cbz(false, 25, skip);
            emit_link_store(ret);
            emit_call_to(t, ret);
            a_.bind(skip);
            break;
        }
        default: break;
        }
        const Flow fl = flow(i.op);
        switch (fl) {
        case Flow::Branch: {
            emit_condition(i);
            emit_delay(ds);
            Label skip = a_.label();
            a_.cbz(false, 25, skip);
            emit_jump_target(t, a);
            a_.bind(skip);
            break;
        }
        case Flow::BranchLikely: {
            emit_condition(i);
            Label skip = a_.label();
            a_.cbz(false, 25, skip);
            emit_delay(ds);
            emit_jump_target(t, a);
            a_.bind(skip);
            break;
        }
        case Flow::Jump: {
            emit_delay(ds);
            emit_jump_target(t, a);
            break;
        }
        case Flow::JumpRegister: {
            if (i.rs() == 31) {
                ld_w(31, W24);
                emit_delay(ds);
                st_pc_w(W24);
                emit_epilogue();
            } else {
                ld_w(i.rs(), W24);
                emit_delay(ds);
                st_pc_w(W24);
                Label out = a_.label();
                // t - base < size ?
                a_.mov_imm32(W10, base_);
                a_.sub_reg(false, W10, W24, W10);
                a_.mov_imm32(W11, layout_.size());
                a_.cmp_reg(false, W10, W11);
                a_.b_cond(CS, out);
                // entry = entries[(t-base)>>2] (uint16 array)
                a_.lsr_imm(false, W10, W10, 1); // byte offset = ((t-base)>>2)*2
                a_.add_reg_ext(true, X12, X21, W10, 2, 0);
                a_.ldrh_uoff(W11, X12, 0);
                a_.cbz(false, W11, out);
                a_.mov_reg(false, W1, W11);
                a_.b(dispatch_entry_);
                a_.bind(out);
                emit_tail_dispatch();
            }
            break;
        }
        case Flow::CallRegister: {
            ld_w(i.rs(), W24);
            if (i.rd()) {
                a_.mov_imm32(W9, ret);
                a_.sxtw64(X9, W9);
                a_.str_uoff(true, X9, X19, static_cast<std::uint32_t>(off_r(i.rd())));
            }
            emit_delay(ds);
            st_pc_w(W24);
            Label ok = a_.label();
            a_.mov_reg(true, X0, X19);
            a_.mov_reg(false, W1, W24);
            a_.add_imm(false, W2, W20, 1);
            call_helper(offsetof(a64abi::A64Helpers, call_fn));
            a_.ldr_uoff(false, W9, X19, static_cast<std::uint32_t>(off_pc()));
            a_.mov_imm32(W10, ret);
            a_.cmp_reg(false, W9, W10);
            a_.b_cond(EQ, ok);
            emit_epilogue();
            a_.bind(ok);
            break;
        }
        default:
            break;
        }
    }

    void exit_to(std::uint32_t at_addr) {
        flush();
        if (p_.is_code(at_addr)) {
            emit_tail_unit(at_addr);
        } else {
            st_pc_imm(pcvalue(at_addr));
            emit_tail_dispatch();
        }
    }

    Unit emit_unit(std::uint32_t u) {
        const std::uint32_t base = layout_.base_of(u);
        base_ = base;
        const std::uint32_t unit_size = layout_.size();
        const std::uint32_t unit_end = base + unit_size;
        const std::uint32_t unit_off = fixed_ ? (base - fixed_base_) : base;
        const auto &ids = ids_[u];
        const std::uint32_t n_entries = static_cast<std::uint32_t>(ids.size());

        std::unique_ptr<std::uint16_t[]> entries(new std::uint16_t[unit_size / 4u]());
        for (const auto &[addr, id] : ids) entries[(addr - base) >> 2] = id;

        // labels_ exactly as C++ Generator::write_unit
        labels_set_.clear();
        for (const auto &[addr, id] : ids) labels_set_.insert(addr);
        for (std::uint32_t pc = base; pc < unit_end; pc += 4) {
            if (!p_.is_code(pc)) continue;
            const Insn i = at(pc);
            const Flow fl = flow(i.op);
            if ((fl == Flow::Branch || fl == Flow::BranchLikely || fl == Flow::Jump) && !dynamic_jump(pc)) {
                const std::uint32_t target = i.branch_target_of();
                if (in_unit(target) && p_.is_code(target)) labels_set_.insert(target);
            }
            if (has_delay_slot(i.op) && labels_set_.count(pc + 4) && in_unit(pc + 8) && p_.is_code(pc + 8))
                labels_set_.insert(pc + 8);
        }
        addr_labels_.clear();
        for (std::uint32_t a : labels_set_) addr_labels_[a] = a_.label();

        // function entry
        a_.bind(unit_labels_[u]);
        const std::uint32_t fn_offset = static_cast<std::uint32_t>(a_.label_offset(unit_labels_[u]));

        // prologue
        a_.stp_pre(true, X29, X30, SP, -96);
        a_.stp(true, X19, X20, SP, 16);
        a_.stp(true, X21, X22, SP, 32);
        a_.stp(true, X23, X24, SP, 48);
        a_.stp(true, X25, X26, SP, 64);
        a_.mov_reg(true, X19, X0);
        a_.mov_reg(false, W20, W2);
        const std::uint32_t helpers_reloc = static_cast<std::uint32_t>(a_.here());
        a_.mov_imm64_fixed(X23, helpers_);
        a_.ldr_uoff(true, X22, X23, static_cast<std::uint32_t>(offsetof(a64abi::A64Helpers, ram)));
        const std::uint32_t entries_reloc = static_cast<std::uint32_t>(a_.here());
        a_.mov_imm64_fixed(X21, reinterpret_cast<std::uintptr_t>(entries.get()));

        // dispatch switch(entry)
        dispatch_entry_ = a_.label();
        a_.bind(dispatch_entry_);
        bad_label_ = a_.label();
        table_label_ = a_.label();
        a_.cbz(false, W1, bad_label_);
        a_.mov_imm32(W10, n_entries);
        a_.cmp_reg(false, W1, W10);
        a_.b_cond(HI, bad_label_);
        a_.adr_label(X9, table_label_);
        a_.add_reg_ext(true, X10, X9, W1, 2, 2); // x10 = table + entry*4
        a_.ldr_uoff(false, W11, X10, 0);
        a_.cbz(false, W11, bad_label_);
        a_.add_reg_ext(true, X11, X9, W11, 2, 0); // x11 = table_base + offset
        a_.br(X11);

        a_.bind(bad_label_);
        a_.mov_reg(true, X0, X19);
        a_.mov_imm32(W1, base);
        call_helper(offsetof(a64abi::A64Helpers, bad_entry));
        // Note a64abi currently does not declare bad_entry in the struct.
        emit_epilogue();

        a_.bind(table_label_);
        const std::size_t table_at = a_.here();
        for (std::uint32_t k = 0; k <= n_entries; ++k) a_.emit32(0);

        pending_ = 0;
        bool falls = false, skip = false;
        for (std::uint32_t pc = base; pc < unit_end; pc += 4) {
            if (!p_.is_code(pc)) {
                if (falls) exit_to(pc);
                falls = skip = false;
                continue;
            }
            const bool labelled = labels_set_.count(pc) != 0;
            if (skip && !labelled) {
                skip = false;
                continue;
            }
            skip = false;
            if (labelled) {
                flush();
                a_.bind(label_for(pc));
            }
            // Game-specific animation timing hooks, matching the PC
            // retime_patch.py hooks in unit_002F/unit_002E:
            //   0x001BF9A0  MAX/scene animation step (title intro, ADV scenes)
            //   0x001B8FFC  CCS actor frame accumulator block (9 instructions)
            if (pc == 0x001BF9A0u) {
                flush();
                a_.mov_reg(true, X0, X19);
                call_helper(offsetof(a64abi::A64Helpers, scene_step_fn));
            } else if (pc == 0x001B8FFCu) {
                flush();
                a_.mov_reg(true, X0, X19);
                call_helper(offsetof(a64abi::A64Helpers, actor_step_fn));
                sub_budget(9);
                constexpr std::uint32_t kNext = 0x001B9020u;
                if (in_unit(kNext) && p_.is_code(kNext)) {
                    if (!addr_labels_.count(kNext)) addr_labels_[kNext] = a_.label();
                    labels_set_.insert(kNext);
                    a_.b(label_for(kNext));
                } else {
                    st_pc_imm(kNext);
                    emit_tail_dispatch();
                }
                pc = kNext - 4;
                falls = false;
                continue;
            }
            const Insn i = at(pc);
            const Flow fl = flow(i.op);
            if (fl == Flow::None) {
                emit_simple(i);
                ++pending_;
                falls = true;
            } else if (i.op == Op::Eret) {
                flush();
                a_.mov_reg(true, X0, X19);
                call_helper(offsetof(a64abi::A64Helpers, eret_fn));
                st_pc_w(W0);
                emit_tail_dispatch();
                falls = false;
            } else if (fl == Flow::Stop) {
                flush();
                a_.mov_reg(true, X0, X19);
                a_.mov_imm32(W1, pc);
                a_.mov_imm32(W2, static_cast<std::uint32_t>(i.op));
                call_helper(offsetof(a64abi::A64Helpers, stop_fn));
                emit_epilogue();
                falls = false;
            } else {
                const Insn ds = p_.is_code(pc + 4) ? at(pc + 4) : Insn{pc + 4, 0, Op::Invalid};
                emit_control(i, ds);
                falls = fl != Flow::Jump && fl != Flow::JumpRegister;
                skip = true;
                if (falls && (labels_set_.count(pc + 4) || !in_unit(pc + 4))) {
                    if (in_unit(pc + 8) && p_.is_code(pc + 8)) {
                        labels_set_.insert(pc + 8);
                        if (!addr_labels_.count(pc + 8)) addr_labels_[pc + 8] = a_.label();
                        a_.b(label_for(pc + 8));
                    } else {
                        exit_to(pc + 8);
                    }
                    falls = false;
                }
            }
        }
        if (falls) exit_to(unit_end);

        // patch entry jump table: offsets relative to table base
        for (const auto &[addr, id] : ids) {
            const Label l = label_for(addr);
            if (!a_.bound(l)) throw std::runtime_error("a64 codegen: unbound entry label");
            const std::uint64_t off = a_.label_offset(l) - table_at;
            if (off > 0xFFFFFFFFull) throw std::runtime_error("a64 codegen: table offset overflow");
            a_.patch32(table_at + static_cast<std::size_t>(id) * 4u, static_cast<std::uint32_t>(off));
        }

        Unit out;
        out.base = unit_off;
        out.size = unit_size;
        out.function_offset = fn_offset;
        out.entries = std::move(entries);
        out.entry_count = n_entries;
        out.helpers_reloc = helpers_reloc;
        out.entries_reloc = entries_reloc;
        return out;
    }

    const Translation &t_;
    Assembler &a_;
    std::uint64_t helpers_;
    const Image &image_;
    recomp::Program &p_;
    const Links *links_;
    bool relocatable_;
    bool fixed_;
    std::uint32_t fixed_base_;
    Layout layout_;
    std::vector<std::map<std::uint32_t, std::uint16_t>> ids_;
    std::vector<bool> has_code_;
    std::vector<Label> unit_labels_;
    std::map<std::uint32_t, Label> addr_labels_;
    std::set<std::uint32_t> labels_set_;
    std::uint32_t base_{};
    std::uint32_t pending_{};
    Label dispatch_entry_, table_label_, bad_label_;
};

} // namespace

CompiledProgram compile(const std::vector<Translation> &translations, std::uint64_t helpers_ptr) {
    CompiledProgram out;
    Assembler a;
    for (const Translation &t : translations) {
        Generator g(t, a, helpers_ptr);
        std::vector<Unit> units;
        g.run(units);
        if (!t.relocatable && !t.fixed_module) {
            out.main_units = std::move(units);
        } else {
            Module m;
            m.name = t.name;
            m.fixed_base = t.fixed_module ? t.fixed_base : 0;
            m.size = t.fixed_module ? t.size : 0;
            m.checks = t.checks;
            m.units = std::move(units);
            out.modules.push_back(std::move(m));
        }
    }
    a.finalize();
    out.code = std::move(a.bytes);
    return out;
}

} // namespace recomp::a64cg
