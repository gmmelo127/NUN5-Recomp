// Bunshin64 — AArch64 compilation helpers for VU microcode.
#include "vu_jit_a64.hpp"

#include "vu_jit_web.hpp"
#include "vu_arena.hpp"

#if defined(PS2_A64_RECOMP) && defined(__aarch64__) && !defined(__EMSCRIPTEN__)

#include "a64.hpp"

#include "ps2/cpu.hpp"
#include "ps2/vu_ops.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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

using namespace recomp::a64;

// ---------------------------------------------------------------------------
// Import stubs: generated code may keep vector values in any V0..V31 across
// helper calls, while the C++ helpers only preserve the low 64 bits of
// V8..V15. Each import goes through a tiny stub that saves and restores the
// full vector register file around the call.
// ---------------------------------------------------------------------------

void *g_stubs[9] = {};

void *make_stub(std::uint64_t target) {
    Assembler a;
    a.stp_pre(true, X29, X30, SP, -16);
    a.sub_imm(true, SP, SP, 576);
    a.stp(true, X8, X9, SP, 0);
    a.stp(true, X10, X11, SP, 16);
    a.stp(true, X12, X13, SP, 32);
    a.stp(true, X14, X15, SP, 48);
    for (unsigned i = 0; i < 32; ++i) a.str_q_uoff(i, SP, 64 + i * 16);
    a.mov_imm64(X16, target);
    a.blr(X16);
    for (unsigned i = 0; i < 32; ++i) a.ldr_q_uoff(i, SP, 64 + i * 16);
    a.ldp(true, X8, X9, SP, 0);
    a.ldp(true, X10, X11, SP, 16);
    a.ldp(true, X12, X13, SP, 32);
    a.ldp(true, X14, X15, SP, 48);
    a.add_imm(true, SP, SP, 576);
    a.ldp_post(true, X29, X30, SP, 16);
    a.ret();
    a.finalize();
#if defined(__linux__)
    const long ps_raw = ::sysconf(_SC_PAGESIZE);
    const std::size_t page = ps_raw > 0 ? static_cast<std::size_t>(ps_raw) : 4096u;
    const std::size_t n = (a.bytes.size() + page - 1u) & ~(page - 1u);
    void *mem = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return nullptr;
    std::memcpy(mem, a.bytes.data(), a.bytes.size());
    if (::mprotect(mem, n, PROT_READ | PROT_EXEC) != 0) {
        ::munmap(mem, n);
        return nullptr;
    }
    __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + n);
    return mem;
#else
    return nullptr;
#endif
}

struct StubTargets {
    std::uint64_t fn[9];
};
StubTargets g_stub_targets{};
bool g_stubs_ready = false;

void *import_stub(unsigned idx) {
    if (idx >= 9) return nullptr;
    if (!g_stubs_ready) {
        g_stubs_ready = true;
        for (unsigned i = 0; i < 9; ++i) g_stubs[i] = make_stub(g_stub_targets.fn[i]);
    }
    return g_stubs[idx];
}

enum class KT : std::uint8_t { I32, I64, V128 };

struct LocalInfo {
    KT type = KT::I32;
    bool inReg = false;
    unsigned reg = 0;
    int off = 0;
};

struct Value {
    KT type = KT::I32;
    int marker = 0; // unused debug
};

struct Reader {
    const std::uint8_t *b;
    std::size_t p;
    std::size_t end;
    std::uint8_t byte() {
        if (p >= end) throw std::runtime_error("wasm truncated");
        return b[p++];
    }
    std::uint32_t uleb() {
        std::uint32_t r = 0;
        unsigned shift = 0;
        for (int i = 0; i < 5; ++i) {
            const std::uint8_t c = byte();
            r |= static_cast<std::uint32_t>(c & 0x7Fu) << shift;
            if (!(c & 0x80u)) return r;
            shift += 7;
        }
        throw std::runtime_error("wasm bad uleb");
    }
    std::int64_t sleb() {
        std::uint64_t r = 0;
        unsigned shift = 0;
        std::uint8_t c = 0;
        for (int i = 0; i < 10; ++i) {
            c = byte();
            r |= static_cast<std::uint64_t>(c & 0x7Fu) << shift;
            shift += 7;
            if (!(c & 0x80u)) break;
        }
        if (shift < 64 && (c & 0x40u)) r |= (~0ull) << shift;
        return static_cast<std::int64_t>(r);
    }
};

struct Ctrl {
    enum Kind { Block, Loop, If } kind = Block;
    Label startLabel, elseLabel, endLabel;
    std::size_t height = 0;
    bool hasElse = false;
};

class WasmCompiler {
public:
    WasmCompiler(const std::uint8_t *wasm, std::size_t size) { parse_module(wasm, size); }

    ProgramFn compile() {
        compute_layout();
        if (!compile_body()) return nullptr;
        return finish();
    }

private:
    // parsed module
    Reader r_{};
    const std::uint8_t *wasm_base_ = nullptr;
    std::size_t body_begin_ = 0, body_end_ = 0;
    std::vector<KT> local_types_;
    std::vector<std::uint32_t> local_counts_;

    // layout
    std::vector<LocalInfo> locals_;
    int scalar_stack_base_ = 0;
    int frame_size_ = 0;

    Assembler a_;
    std::vector<KT> stack_;
    std::vector<Ctrl> ctrl_;
    bool unreachable_ = false;
    bool ended_ = false;
    Label epilogue_;

    std::map<std::array<std::uint8_t, 16>, Label> lit_map_;
    std::vector<std::pair<Label, std::array<std::uint8_t, 16>>> lits_;
    struct Table {
        Label label;
        std::vector<Label> targets;
    };
    std::vector<Table> tables_;

    static std::uint32_t r32(const std::uint8_t *p) {
        std::uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }

    static KT kt_of_wasm(std::uint8_t t) {
        if (t == 0x7F) return KT::I32;
        if (t == 0x7E) return KT::I64;
        if (t == 0x7B) return KT::V128;
        throw std::runtime_error("wasm unsupported local type");
    }

    void parse_module(const std::uint8_t *wasm, std::size_t size) {
        wasm_base_ = wasm;
        if (size < 8 || std::memcmp(wasm, "\0asm\x01\0\0\0", 8) != 0)
            throw std::runtime_error("not a wasm module");
        Reader top{wasm, 8, size};
        bool found = false;
        while (top.p < size) {
            const std::uint8_t id = top.byte();
            const std::uint32_t len = top.uleb();
            const std::size_t start = top.p;
            if (start + len > size) throw std::runtime_error("wasm section overflow");
            if (id == 10) {
                Reader sec{wasm, start, start + len};
                const std::uint32_t count = sec.uleb();
                if (count != 1) throw std::runtime_error("wasm expected one function");
                const std::uint32_t body_len = sec.uleb();
                const std::size_t body_start = sec.p;
                if (body_start + body_len > sec.end) throw std::runtime_error("wasm body overflow");
                Reader body{wasm, body_start, body_start + body_len};
                // Params: (i32 r, i32 mem).
                local_types_.push_back(KT::I32);
                local_types_.push_back(KT::I32);
                const std::uint32_t groups = body.uleb();
                for (std::uint32_t g = 0; g < groups; ++g) {
                    const std::uint32_t n = body.uleb();
                    const KT t = kt_of_wasm(body.byte());
                    if (n > 4096) throw std::runtime_error("wasm too many locals");
                    for (std::uint32_t i = 0; i < n; ++i) local_types_.push_back(t);
                }
                body_begin_ = body.p;
                body_end_ = body.end;
                found = true;
                break;
            }
            top.p = start + len;
        }
        if (!found) throw std::runtime_error("wasm has no code section");
    }

    static int align_up(int v, int a) { return (v + a - 1) / a * a; }

    void scan_local_counts() {
        local_counts_.assign(local_types_.size(), 0);
        Reader s{wasm_base_, body_begin_, body_end_};
        while (s.p < s.end) {
            const std::uint8_t op = s.byte();
            switch (op) {
            case 0x20: case 0x21: case 0x22: {
                const std::uint32_t idx = s.uleb();
                if (idx < local_counts_.size()) local_counts_[idx]++;
                break;
            }
            case 0x10: case 0x12: case 0x0C: case 0x0D: s.uleb(); break;
            case 0x0E: {
                const std::uint32_t n = s.uleb();
                for (std::uint32_t i = 0; i <= n; ++i) s.uleb();
                break;
            }
            case 0x41: case 0x42: s.sleb(); break;
            case 0x28: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
            case 0x36: case 0x3A: case 0x3B: case 0x29: case 0x37:
                s.uleb(); s.uleb(); break;
            case 0x02: case 0x03: case 0x04: s.byte(); break;
            case 0xFD: {
                const std::uint32_t sub = s.uleb();
                if (sub == 0x00 || sub == 0x0B) { s.uleb(); s.uleb(); }
                else if (sub == 0x0C || sub == 0x0D) { for (int i = 0; i < 16; ++i) s.byte(); }
                else if (sub == 0x1B) s.byte();
                break;
            }
            case 0x0A: s.byte(); break;
            default: break;
            }
        }
    }

    void compute_layout() {
        scan_local_counts();
        locals_.resize(local_types_.size());
        // Ten hottest scalar locals live in callee-saved registers X20..X29.
        std::vector<std::uint32_t> order;
        for (std::size_t i = 0; i < local_types_.size(); ++i)
            if (local_types_[i] != KT::V128) order.push_back(static_cast<std::uint32_t>(i));
        std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
            return local_counts_[a] > local_counts_[b];
        });
        for (std::size_t k = 0; k < order.size() && k < 10; ++k) {
            LocalInfo &l = locals_[order[k]];
            l.inReg = true;
            l.reg = static_cast<unsigned>(20 + k);
        }
        int off = 0;
        unsigned vec_reg = 0;
        for (std::size_t i = 0; i < local_types_.size(); ++i) {
            LocalInfo &l = locals_[i];
            l.type = local_types_[i];
            if (l.type == KT::V128) {
                if (vec_reg < 20) {
                    l.inReg = true;
                    l.reg = vec_reg++;
                } else {
                    off = align_up(off, 16);
                    l.off = off;
                    off += 16;
                }
            } else if (!l.inReg) {
                const int sz = l.type == KT::I64 ? 8 : 4;
                off = align_up(off, sz);
                l.off = off;
                off += sz;
            }
        }
        scalar_stack_base_ = align_up(off, 8);
        off = scalar_stack_base_ + 8 * 8; // spill slots for scalar depths >= 8
        frame_size_ = align_up(off, 16);
        if (frame_size_ > 60000) throw std::runtime_error("wasm frame too large");
    }

    int sOff(int depth) const { return scalar_stack_base_ + (depth - 8) * 8; }
    unsigned vReg(int depth) const {
        if (depth < 0 || depth >= 8) throw std::runtime_error("wasm vector stack depth exceeded");
        return 20u + static_cast<unsigned>(depth);
    }
    unsigned tempV(unsigned i = 0) const { return 28u + i; }
    static unsigned sreg(int depth) { return 8u + static_cast<unsigned>(depth); }

    // Scalar operand stack: depths 0..7 live in X8..X15 (preserved across
    // helper calls by the import stubs); deeper values spill to the frame.
    void load_scalar(int depth, KT t, unsigned reg) {
        const bool is64 = t != KT::I32;
        if (depth < 8) a_.mov_reg(is64, reg, sreg(depth));
        else a_.ldr_uoff(is64, reg, X19, static_cast<std::uint32_t>(sOff(depth)));
    }
    void store_scalar(int depth, KT t, unsigned reg) {
        const bool is64 = t != KT::I32;
        if (depth < 8) a_.mov_reg(is64, sreg(depth), reg);
        else a_.str_uoff(is64, reg, X19, static_cast<std::uint32_t>(sOff(depth)));
    }
    void loadW(int depth, unsigned w) { load_scalar(depth, KT::I32, w); }
    void storeW(int depth, unsigned w) { store_scalar(depth, KT::I32, w); }
    void loadX(int depth, unsigned x) { load_scalar(depth, KT::I64, x); }
    void storeX(int depth, unsigned x) { store_scalar(depth, KT::I64, x); }

    void loadLocalV(std::size_t idx, unsigned vdst) {
        const LocalInfo &l = locals_.at(idx);
        if (l.type != KT::V128) throw std::runtime_error("local type mismatch");
        if (l.inReg) a_.mov_v(vdst, l.reg);
        else a_.ldr_q_uoff(vdst, X19, static_cast<std::uint32_t>(l.off));
    }
    void storeLocalV(std::size_t idx, unsigned vsrc) {
        const LocalInfo &l = locals_.at(idx);
        if (l.type != KT::V128) throw std::runtime_error("local type mismatch");
        if (l.inReg) a_.mov_v(l.reg, vsrc);
        else a_.str_q_uoff(vsrc, X19, static_cast<std::uint32_t>(l.off));
    }

    void pushType(KT t) {
        if (stack_.size() >= 16) throw std::runtime_error("wasm stack too deep");
        if (t == KT::V128 && stack_.size() >= 8) throw std::runtime_error("wasm vector stack too deep");
        stack_.push_back(t);
    }
    KT popType() {
        if (stack_.empty()) throw std::runtime_error("wasm stack underflow");
        const KT t = stack_.back();
        stack_.pop_back();
        return t;
    }

    Label literal(const std::array<std::uint8_t, 16> &bytes) {
        auto it = lit_map_.find(bytes);
        if (it != lit_map_.end()) return it->second;
        Label l = a_.label();
        lit_map_[bytes] = l;
        lits_.push_back({l, bytes});
        return l;
    }
    Label literal_u32(std::uint32_t x0, std::uint32_t x1, std::uint32_t x2, std::uint32_t x3) {
        std::array<std::uint8_t, 16> b{};
        std::uint32_t vals[4] = {x0, x1, x2, x3};
        std::memcpy(b.data(), vals, 16);
        return literal(b);
    }
    void load_vec_literal(unsigned vd, const std::array<std::uint8_t, 16> &bytes) {
        a_.ldr_literal_q(vd, literal(bytes));
    }

    // Add an unsigned constant to X16.
    void add_offset_x16(std::uint32_t off) {
        if (!off) return;
        if (off <= 4095u) {
            a_.add_imm(true, X16, X16, off);
        } else {
            a_.mov_imm64(X17, off);
            a_.add_reg(true, X16, X16, X17);
        }
    }

    void emit_prologue() {
        a_.stp_pre(true, X29, X30, SP, -96);
        a_.stp(true, X19, X20, SP, 16);
        a_.stp(true, X21, X22, SP, 32);
        a_.stp(true, X23, X24, SP, 48);
        a_.stp(true, X25, X26, SP, 64);
        a_.stp(true, X27, X28, SP, 80);
        if (frame_size_) a_.sub_imm(true, SP, SP, static_cast<std::uint32_t>(frame_size_));
        a_.add_imm(true, X19, SP, 0);
        // Zero initialize all locals (wasm semantics).
        a_.dup_v4s(31, 31); // V31 = 0
        for (const LocalInfo &l : locals_) {
            if (l.type == KT::I32) {
                if (l.inReg) a_.mov_imm32(l.reg, 0);
                else a_.str_uoff(false, WZR, X19, static_cast<std::uint32_t>(l.off));
            } else if (l.type == KT::I64) {
                if (l.inReg) a_.mov_imm64(l.reg, 0);
                else a_.str_uoff(true, XZR, X19, static_cast<std::uint32_t>(l.off));
            } else if (l.inReg) a_.mov_v(l.reg, 31);
            else a_.str_q_uoff(31, X19, static_cast<std::uint32_t>(l.off));
        }
        if (locals_.size() < 2 || locals_[0].type != KT::I32 || locals_[1].type != KT::I32)
            throw std::runtime_error("wasm bad signature");
        if (locals_[0].inReg) a_.mov_reg(false, locals_[0].reg, 0);
        else a_.str_uoff(false, W0, X19, static_cast<std::uint32_t>(locals_[0].off));
        if (locals_[1].inReg) a_.mov_reg(false, locals_[1].reg, 1);
        else a_.str_uoff(false, W1, X19, static_cast<std::uint32_t>(locals_[1].off));
        epilogue_ = a_.label();
    }

    void emit_epilogue() {
        a_.bind(epilogue_);
        if (frame_size_) a_.add_imm(true, SP, SP, static_cast<std::uint32_t>(frame_size_));
        a_.ldp(true, X19, X20, SP, 16);
        a_.ldp(true, X21, X22, SP, 32);
        a_.ldp(true, X23, X24, SP, 48);
        a_.ldp(true, X25, X26, SP, 64);
        a_.ldp(true, X27, X28, SP, 80);
        a_.ldp_post(true, X29, X30, SP, 96);
        a_.ret();
    }

    // ---- scalar stack helpers ----
    void push_i32_const(std::int32_t v) {
        const int d = static_cast<int>(stack_.size());
        if (d >= 16) throw std::runtime_error("wasm stack too deep");
        if (d < 8) a_.mov_imm32(sreg(d), static_cast<std::uint32_t>(v));
        else { a_.mov_imm32(W16, static_cast<std::uint32_t>(v)); storeW(d, W16); }
        stack_.push_back(KT::I32);
    }
    void push_i64_const(std::int64_t v) {
        const int d = static_cast<int>(stack_.size());
        if (d >= 16) throw std::runtime_error("wasm stack too deep");
        if (d < 8) a_.mov_imm64(sreg(d), static_cast<std::uint64_t>(v));
        else { a_.mov_imm64(X16, static_cast<std::uint64_t>(v)); storeX(d, X16); }
        stack_.push_back(KT::I64);
    }
    KT peek(int from_top = 0) const {
        if (static_cast<int>(stack_.size()) <= from_top) throw std::runtime_error("wasm stack underflow");
        return stack_[stack_.size() - 1 - from_top];
    }

    // Load the i32 address at `depth` into X16 (zero-extended).
    void address_to_x16(int depth) {
        if (peek_for(depth) != KT::I32) throw std::runtime_error("wasm address not i32");
        loadW(depth, W16);
    }
    KT peek_for(int depth) const {
        if (depth < 0 || depth >= static_cast<int>(stack_.size())) throw std::runtime_error("wasm stack index");
        return stack_[static_cast<std::size_t>(depth)];
    }

    void emit_local_get(std::uint32_t idx) {
        if (idx >= locals_.size()) throw std::runtime_error("wasm bad local");
        const LocalInfo &l = locals_[idx];
        const int d = static_cast<int>(stack_.size());
        if (l.type == KT::I32) {
            if (d >= 16) throw std::runtime_error("wasm stack too deep");
            if (l.inReg) {
                if (d < 8) a_.mov_reg(false, sreg(d), l.reg);
                else { a_.mov_reg(false, W16, l.reg); storeW(d, W16); }
            } else {
                if (d < 8) a_.ldr_uoff(false, sreg(d), X19, static_cast<std::uint32_t>(l.off));
                else { a_.ldr_uoff(false, W16, X19, static_cast<std::uint32_t>(l.off)); storeW(d, W16); }
            }
            stack_.push_back(KT::I32);
        } else if (l.type == KT::I64) {
            if (d >= 16) throw std::runtime_error("wasm stack too deep");
            if (l.inReg) {
                if (d < 8) a_.mov_reg(true, sreg(d), l.reg);
                else { a_.mov_reg(true, X16, l.reg); storeX(d, X16); }
            } else {
                if (d < 8) a_.ldr_uoff(true, sreg(d), X19, static_cast<std::uint32_t>(l.off));
                else { a_.ldr_uoff(true, X16, X19, static_cast<std::uint32_t>(l.off)); storeX(d, X16); }
            }
            stack_.push_back(KT::I64);
        } else {
            if (d >= 8) throw std::runtime_error("wasm vector stack too deep");
            loadLocalV(idx, vReg(d));
            stack_.push_back(KT::V128);
        }
    }
    void emit_local_set(std::uint32_t idx, bool tee) {
        if (idx >= locals_.size()) throw std::runtime_error("wasm bad local");
        const LocalInfo &l = locals_[idx];
        const int d = static_cast<int>(stack_.size()) - 1;
        if (d < 0) throw std::runtime_error("wasm stack underflow");
        const KT t = stack_.back();
        if (t != l.type) throw std::runtime_error("wasm local type mismatch");
        if (l.type == KT::I32) {
            if (l.inReg) {
                if (d < 8) a_.mov_reg(false, l.reg, sreg(d));
                else { loadW(d, W16); a_.mov_reg(false, l.reg, W16); }
            } else if (d < 8) {
                a_.str_uoff(false, sreg(d), X19, static_cast<std::uint32_t>(l.off));
            } else {
                loadW(d, W16);
                a_.str_uoff(false, W16, X19, static_cast<std::uint32_t>(l.off));
            }
        } else if (l.type == KT::I64) {
            if (l.inReg) {
                if (d < 8) a_.mov_reg(true, l.reg, sreg(d));
                else { loadX(d, X16); a_.mov_reg(true, l.reg, X16); }
            } else if (d < 8) {
                a_.str_uoff(true, sreg(d), X19, static_cast<std::uint32_t>(l.off));
            } else {
                loadX(d, X16);
                a_.str_uoff(true, X16, X19, static_cast<std::uint32_t>(l.off));
            }
        } else {
            if (d >= 8) throw std::runtime_error("wasm vector stack too deep");
            storeLocalV(idx, vReg(d));
        }
        if (!tee) stack_.pop_back();
    }

    void emit_binary_i32(std::uint8_t op) {
        const int d = static_cast<int>(stack_.size());
        if (d < 2) throw std::runtime_error("wasm stack underflow");
        loadW(d - 2, W16);
        loadW(d - 1, W17);
        switch (op) {
        case 0x6A: a_.add_reg(false, W16, W16, W17); break;
        case 0x6B: a_.sub_reg(false, W16, W16, W17); break;
        case 0x6C: a_.mul(false, W16, W16, W17); break;
        case 0x71: a_.and_reg(false, W16, W16, W17); break;
        case 0x72: a_.orr_reg(false, W16, W16, W17); break;
        case 0x73: a_.eor_reg(false, W16, W16, W17); break;
        case 0x74: a_.lslv(false, W16, W16, W17); break;
        case 0x76: a_.lsrv(false, W16, W16, W17); break;
        case 0x46: case 0x47: case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
            a_.cmp_reg(false, W16, W17);
            Cond c = EQ;
            switch (op) {
            case 0x46: c = EQ; break;
            case 0x47: c = NE; break;
            case 0x48: c = LT; break;
            case 0x49: c = LO; break;
            case 0x4A: c = GT; break;
            case 0x4B: c = HI; break;
            case 0x4C: c = LE; break;
            case 0x4D: c = LS; break;
            case 0x4E: c = GE; break;
            case 0x4F: c = HS; break;
            }
            a_.cset(false, W16, c);
            break;
        }
        default: throw std::runtime_error("wasm unsupported i32 op");
        }
        stack_.pop_back();
        storeW(d - 2, W16);
    }

    void emit_binary_i64(std::uint8_t op) {
        const int d = static_cast<int>(stack_.size());
        if (d < 2) throw std::runtime_error("wasm stack underflow");
        loadX(d - 2, X16);
        loadX(d - 1, X17);
        switch (op) {
        case 0x7C: a_.add_reg(true, X16, X16, X17); break;
        case 0x7D: a_.sub_reg(true, X16, X16, X17); break;
        case 0x7E: a_.mul(true, X16, X16, X17); break;
        case 0x83: a_.and_reg(true, X16, X16, X17); break;
        case 0x84: a_.orr_reg(true, X16, X16, X17); break;
        case 0x85: a_.eor_reg(true, X16, X16, X17); break;
        case 0x86: a_.lslv(true, X16, X16, X17); break;
        case 0x88: a_.lsrv(true, X16, X16, X17); break;
        default: throw std::runtime_error("wasm unsupported i64 op");
        }
        stack_.pop_back();
        storeX(d - 2, X16);
    }

    void emit_select() {
        const int d = static_cast<int>(stack_.size());
        if (d < 3) throw std::runtime_error("wasm stack underflow");
        const KT tb = peek(1);
        const KT ta = peek(2);
        if (ta != tb) throw std::runtime_error("wasm select type mismatch");
        if (tb == KT::I32) {
            loadW(d - 3, W16);
            loadW(d - 2, W17);
            loadW(d - 1, W18);
            a_.cmp_imm(false, W18, 0);
            a_.csel(false, W16, W16, W17, NE, 0);
            stack_.resize(d - 3);
            stack_.push_back(KT::I32);
            storeW(d - 3, W16);
        } else if (tb == KT::I64) {
            loadX(d - 3, X16);
            loadX(d - 2, X17);
            loadW(d - 1, W18);
            a_.cmp_imm(false, W18, 0);
            a_.csel(true, X16, X16, X17, NE, 0);
            stack_.resize(d - 3);
            stack_.push_back(KT::I64);
            storeX(d - 3, X16);
        } else {
            throw std::runtime_error("wasm select v128 unsupported");
        }
    }

    void emit_load(std::uint8_t op, std::uint32_t offset) {
        const int d = static_cast<int>(stack_.size());
        if (d < 1) throw std::runtime_error("wasm stack underflow load op=" + std::to_string(op));
        if (stack_.back() != KT::I32) throw std::runtime_error("wasm load address");
        address_to_x16(d - 1);
        add_offset_x16(offset);
        switch (op) {
        case 0x28: a_.ldr_uoff(false, W16, X16, 0); storeW(d - 1, W16); break;
        case 0x2C: a_.ldrb_uoff(W16, X16, 0); a_.sxtb32(W16, W16); storeW(d - 1, W16); break;
        case 0x2D: a_.ldrb_uoff(W16, X16, 0); storeW(d - 1, W16); break;
        case 0x2E: a_.ldrh_uoff(W16, X16, 0); a_.sxth32(W16, W16); storeW(d - 1, W16); break;
        case 0x2F: a_.ldrh_uoff(W16, X16, 0); storeW(d - 1, W16); break;
        default: throw std::runtime_error("wasm unsupported load");
        }
    }
    void emit_load64(std::uint32_t offset) {
        const int d = static_cast<int>(stack_.size());
        if (d < 1 || stack_.back() != KT::I32) throw std::runtime_error("wasm load64");
        address_to_x16(d - 1);
        add_offset_x16(offset);
        a_.ldr_uoff(true, X16, X16, 0);
        storeX(d - 1, X16);
    }
    void emit_store(std::uint8_t op, std::uint32_t offset) {
        const int d = static_cast<int>(stack_.size());
        if (d < 2) throw std::runtime_error("wasm stack underflow");
        if (stack_[d - 2] != KT::I32) throw std::runtime_error("wasm store address");
        address_to_x16(d - 2);
        add_offset_x16(offset);
        if (op == 0x36) {
            loadW(d - 1, W17);
            a_.str_uoff(false, W17, X16, 0);
        } else if (op == 0x3A) {
            loadW(d - 1, W17);
            a_.strb_uoff(W17, X16, 0);
        } else if (op == 0x3B) {
            loadW(d - 1, W17);
            a_.strh_uoff(W17, X16, 0);
        } else {
            throw std::runtime_error("wasm unsupported store");
        }
        stack_.resize(d - 2);
    }
    void emit_store64(std::uint32_t offset) {
        const int d = static_cast<int>(stack_.size());
        if (d < 2 || stack_[d - 2] != KT::I32) throw std::runtime_error("wasm store64");
        address_to_x16(d - 2);
        add_offset_x16(offset);
        loadX(d - 1, X17);
        a_.str_uoff(true, X17, X16, 0);
        stack_.resize(d - 2);
    }

    void emit_call(std::uint32_t idx, bool tail) {
        if (idx >= 9) throw std::runtime_error("wasm unknown import");
        static const unsigned kArgs[9] = {1, 1, 1, 2, 4, 1, 0, 0, 2};
        static const bool kResult[9] = {true, true, true, false, false, false, true, true, false};
        const unsigned nargs = kArgs[idx];
        const int d = static_cast<int>(stack_.size());
        if (d < static_cast<int>(nargs)) throw std::runtime_error("wasm call stack underflow");
        const int base = d - static_cast<int>(nargs);
        for (unsigned i = 0; i < nargs; ++i) {
            if (stack_[base + static_cast<int>(i)] != KT::I32) throw std::runtime_error("wasm call arg");
            load_scalar(base + static_cast<int>(i), KT::I32, i);
        }
        void *stub = import_stub(idx);
        if (!stub) throw std::runtime_error("wasm stub allocation");
        a_.mov_imm64(X16, reinterpret_cast<std::uint64_t>(stub));
        a_.blr(X16);
        stack_.resize(base);
        if (tail) {
            a_.b(epilogue_);
            unreachable_ = true;
            return;
        }
        if (kResult[idx]) {
            if (base >= 16) throw std::runtime_error("wasm stack too deep");
            store_scalar(base, KT::I32, 0);
            stack_.push_back(KT::I32);
        }
    }

    Label branch_label(std::uint32_t depth) const {
        if (depth >= ctrl_.size()) throw std::runtime_error("wasm bad branch depth");
        const Ctrl &f = ctrl_[ctrl_.size() - 1 - depth];
        return f.kind == Ctrl::Loop ? f.startLabel : f.endLabel;
    }

    // ---- vector ops ----
    void emit_simd(std::uint32_t sub) {
        const int d = static_cast<int>(stack_.size());
        switch (sub) {
        case 0x00: { // v128.load
            const std::uint32_t align = r_.uleb();
            const std::uint32_t offset = r_.uleb();
            if (unreachable_) return;
            (void)align;
            if (d < 1 || stack_.back() != KT::I32) throw std::runtime_error("v128.load addr");
            if (d - 1 >= 8) throw std::runtime_error("v128 stack depth");
            address_to_x16(d - 1);
            add_offset_x16(offset);
            a_.ldr_q_uoff(vReg(d - 1), X16, 0);
            stack_[d - 1] = KT::V128;
            return;
        }
        case 0x0B: { // v128.store
            const std::uint32_t align = r_.uleb();
            const std::uint32_t offset = r_.uleb();
            if (unreachable_) return;
            (void)align;
            if (d < 2 || stack_[d - 2] != KT::I32 || stack_[d - 1] != KT::V128) throw std::runtime_error("v128.store args");
            address_to_x16(d - 2);
            add_offset_x16(offset);
            a_.str_q_uoff(vReg(d - 1), X16, 0);
            stack_.resize(d - 2);
            return;
        }
        case 0x0C: { // v128.const
            std::array<std::uint8_t, 16> b{};
            for (auto &x : b) x = r_.byte();
            if (unreachable_) return;
            if (d >= 8) throw std::runtime_error("v128 stack depth");
            load_vec_literal(vReg(d), b);
            stack_.push_back(KT::V128);
            return;
        }
        case 0x0D: { // i8x16.shuffle
            std::array<std::uint8_t, 16> lanes{};
            for (auto &x : lanes) x = r_.byte();
            if (unreachable_) return;
            if (d < 2 || stack_[d - 2] != KT::V128 || stack_[d - 1] != KT::V128) throw std::runtime_error("shuffle args");
            const unsigned va = vReg(d - 2), vb = vReg(d - 1);
            // va and vb are consecutive stack registers; a two-register TBL
            // uses {Vn, Vn+1}.
            (void)vb;
            load_vec_literal(tempV(0), lanes);
            a_.tbl2_v16b(tempV(1), va, tempV(0));
            a_.mov_v(va, tempV(1));
            stack_.pop_back();
            return;
        }
        case 0x1B: { // i32x4.extract_lane
            const std::uint8_t lane = r_.byte();
            if (unreachable_) return;
            if (d < 1 || stack_.back() != KT::V128) throw std::runtime_error("extract_lane");
            a_.umov_ws(W16, vReg(d - 1), lane & 3u);
            storeW(d - 1, W16);
            stack_[d - 1] = KT::I32;
            return;
        }
        case 0x11: { // i32x4.splat
            if (unreachable_) return;
            if (d < 1 || stack_.back() != KT::I32) throw std::runtime_error("splat");
            if (d - 1 >= 8) throw std::runtime_error("v128 stack depth");
            loadW(d - 1, W16);
            a_.dup_v4s(vReg(d - 1), W16);
            stack_[d - 1] = KT::V128;
            return;
        }
        case 0xA1: case 0xF8: case 0xFA: { // unary vector ops
            if (unreachable_) return;
            if (d < 1 || stack_.back() != KT::V128) throw std::runtime_error("unary simd type depth=" + std::to_string(d));
            if (d - 1 >= 8) throw std::runtime_error("unary simd depth");
            const unsigned va = vReg(d - 1);
            if (sub == 0xA1) a_.neg_v4s(va, va);
            else if (sub == 0xF8) a_.fcvtzs_v4s(va, va);
            else a_.scvtf_v4s(va, va);
            return;
        }
        default: break;
        }
        if (unreachable_) return;
        // Binary vector ops: operands at d-2 (a) and d-1 (b), result in d-2.
        const bool ternary = sub == 0x52;
        const int need = ternary ? 3 : 2;
        if (d < need) throw std::runtime_error("simd stack underflow sub=" + std::to_string(sub) + " depth=" + std::to_string(d));
        for (int i = 0; i < need; ++i)
            if (stack_[d - 1 - i] != KT::V128) throw std::runtime_error("simd operand type");
        if (d - need < 0 || d - 2 >= 8) throw std::runtime_error("simd stack depth");
        const unsigned va = vReg(d - need), vb = vReg(d - need + 1), vc = ternary ? vReg(d - need + 2) : 0;
        switch (sub) {
        case 0x4E: a_.and_v(va, va, vb); break;
        case 0x4F: a_.bic_v(va, va, vb); break;
        case 0x50: a_.orr_v(va, va, vb); break;
        case 0x52:
            // wasm bitselect(a,b,c) = (a & c) | (b & ~c) == ARM BSL with Vd=c, Vn=a, Vm=b.
            a_.mov_v(tempV(0), vc);
            a_.bsl_v(tempV(0), va, vb);
            a_.mov_v(va, tempV(0));
            break;
        case 0x37: a_.cmeq_v4s(va, va, vb); break;
        case 0x39: a_.cmgt_v4s(va, vb, va); break; // a < b  <=> b > a
        case 0x3B: a_.cmgt_v4s(va, va, vb); break; // a > b
        case 0x3D: a_.cmge_v4s(va, vb, va); break; // a <= b <=> b >= a
        case 0x3F: a_.cmge_v4s(va, va, vb); break; // a >= b
        case 0x43: a_.fcmgt_v4s(va, vb, va); break; // a < b <=> b > a
        case 0x46: a_.fcmge_v4s(va, va, vb); break; // a >= b
        case 0xAE: a_.add_v4s(va, va, vb); break;
        case 0xB6: a_.smin_v4s(va, va, vb); break;
        case 0xE4: a_.fadd_v4s(va, va, vb); break;
        case 0xE5: a_.fsub_v4s(va, va, vb); break;
        case 0xE6: a_.fmul_v4s(va, va, vb); break;
        default: throw std::runtime_error("wasm unsupported simd op");
        }
        if (ternary) {
            stack_.pop_back();
            stack_.pop_back();
        } else {
            stack_.pop_back();
        }
        // result already sits at the right depth (va)
    }

    void emit_drop() {
        if (unreachable_) return;
        if (stack_.empty()) throw std::runtime_error("wasm drop underflow");
        stack_.pop_back();
    }

    bool compile_body() {
        emit_prologue();
        r_ = Reader{wasm_base_, body_begin_, body_end_};
        return compile_ops();
    }

    bool compile_ops() {
        Reader &rd = r_;
        while (rd.p < rd.end && !ended_) {
            const std::uint8_t op = rd.byte();
            const bool reach = !unreachable_;
            switch (op) {
            case 0x00: // unreachable
                unreachable_ = true;
                break;
            case 0x01: // nop
                break;
            case 0x02: { // block
                rd.byte(); // blocktype 0x40
                Ctrl f;
                f.kind = Ctrl::Block;
                f.endLabel = a_.label();
                f.height = stack_.size();
                ctrl_.push_back(f);
                break;
            }
            case 0x03: { // loop
                rd.byte();
                Ctrl f;
                f.kind = Ctrl::Loop;
                f.startLabel = a_.label();
                f.endLabel = a_.label();
                a_.bind(f.startLabel);
                f.height = stack_.size();
                ctrl_.push_back(f);
                break;
            }
            case 0x04: { // if
                rd.byte();
                Ctrl f;
                f.kind = Ctrl::If;
                f.elseLabel = a_.label();
                f.endLabel = a_.label();
                if (reach) {
                    if (stack_.empty() || stack_.back() != KT::I32) throw std::runtime_error("wasm if cond");
                    const int d = static_cast<int>(stack_.size()) - 1;
                    loadW(d, W16);
                    stack_.pop_back();
                    a_.cmp_imm(false, W16, 0);
                    a_.b_cond(EQ, f.elseLabel);
                }
                f.height = stack_.size();
                ctrl_.push_back(f);
                break;
            }
            case 0x05: { // else
                if (ctrl_.empty() || ctrl_.back().kind != Ctrl::If) throw std::runtime_error("wasm else");
                Ctrl &f = ctrl_.back();
                if (reach) a_.b(f.endLabel);
                a_.bind(f.elseLabel);
                f.hasElse = true;
                stack_.resize(f.height);
                unreachable_ = false;
                break;
            }
            case 0x0B: { // end
                if (ctrl_.empty()) {
                    ended_ = true;
                    break;
                }
                Ctrl f = ctrl_.back();
                ctrl_.pop_back();
                if (f.kind == Ctrl::If && !f.hasElse) a_.bind(f.elseLabel);
                a_.bind(f.endLabel);
                stack_.resize(f.height);
                unreachable_ = false;
                break;
            }
            case 0x0C: { // br
                const std::uint32_t depth = rd.uleb();
                if (reach) {
                    a_.b(branch_label(depth));
                    unreachable_ = true;
                    stack_.clear();
                }
                break;
            }
            case 0x0D: { // br_if
                const std::uint32_t depth = rd.uleb();
                if (reach) {
                    if (stack_.empty() || stack_.back() != KT::I32) throw std::runtime_error("br_if cond");
                    const int d = static_cast<int>(stack_.size()) - 1;
                    loadW(d, W16);
                    stack_.pop_back();
                    a_.cmp_imm(false, W16, 0);
                    a_.b_cond(NE, branch_label(depth));
                }
                break;
            }
            case 0x0E: { // br_table
                const std::uint32_t n = rd.uleb();
                std::vector<std::uint32_t> depths(n);
                for (auto &d : depths) d = rd.uleb();
                const std::uint32_t def = rd.uleb();
                if (!reach) break;
                if (stack_.empty() || stack_.back() != KT::I32) throw std::runtime_error("br_table idx");
                const int d = static_cast<int>(stack_.size()) - 1;
                loadW(d, W16);
                stack_.pop_back();
                const Label def_l = branch_label(def);
                asm_label_table(depths, def_l);
                unreachable_ = true;
                stack_.clear();
                break;
            }
            case 0x0F: // return
                if (reach) {
                    a_.b(epilogue_);
                    unreachable_ = true;
                    stack_.clear();
                }
                break;
            case 0x10: { // call
                const std::uint32_t idx = rd.uleb();
                if (reach) emit_call(idx, false);
                break;
            }
            case 0x12: { // return_call
                const std::uint32_t idx = rd.uleb();
                if (reach) emit_call(idx, true);
                break;
            }
            case 0x1A: emit_drop(); break;
            case 0x1B: if (reach) emit_select(); break;
            case 0x20: { const std::uint32_t idx = rd.uleb(); if (reach) emit_local_get(idx); break; }
            case 0x21: { const std::uint32_t idx = rd.uleb(); if (reach) emit_local_set(idx, false); break; }
            case 0x22: { const std::uint32_t idx = rd.uleb(); if (reach) emit_local_set(idx, true); break; }
            case 0x28: case 0x2C: case 0x2D: case 0x2E: case 0x2F: {
                rd.uleb();
                const std::uint32_t offset = rd.uleb();
                if (reach) emit_load(op, offset);
                break;
            }
            case 0x29: {
                rd.uleb();
                const std::uint32_t offset = rd.uleb();
                if (reach) emit_load64(offset);
                break;
            }
            case 0x36: case 0x3A: case 0x3B: {
                rd.uleb();
                const std::uint32_t offset = rd.uleb();
                if (reach) emit_store(op, offset);
                break;
            }
            case 0x37: {
                rd.uleb();
                const std::uint32_t offset = rd.uleb();
                if (reach) emit_store64(offset);
                break;
            }
            case 0x41: {
                const std::int64_t v = rd.sleb();
                if (reach) push_i32_const(static_cast<std::int32_t>(v));
                break;
            }
            case 0x42: {
                const std::int64_t v = rd.sleb();
                if (reach) push_i64_const(v);
                break;
            }
            case 0x46: case 0x47: case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            case 0x6A: case 0x6B: case 0x6C: case 0x71: case 0x72: case 0x73: case 0x74: case 0x76:
                if (reach) emit_binary_i32(op);
                break;
            case 0x7C: case 0x7D: case 0x7E: case 0x83: case 0x84: case 0x85: case 0x86: case 0x88:
                if (reach) emit_binary_i64(op);
                break;
            case 0x9F: { // f64.sqrt
                if (!reach) break;
                const int d = static_cast<int>(stack_.size());
                if (d < 1 || stack_.back() != KT::I64) throw std::runtime_error("f64.sqrt");
                loadX(d - 1, X16);
                a_.fmov_dx(0, 16);
                a_.fsqrt_d(0, 0);
                a_.fmov_xd(16, 0);
                storeX(d - 1, X16);
                break;
            }
            case 0xA3: { // f64.div
                if (!reach) break;
                const int d = static_cast<int>(stack_.size());
                if (d < 2 || stack_[d - 2] != KT::I64 || stack_[d - 1] != KT::I64) throw std::runtime_error("f64.div");
                loadX(d - 2, X16);
                loadX(d - 1, X17);
                a_.fmov_dx(0, 16);
                a_.fmov_dx(1, 17);
                a_.fdiv_d(2, 0, 1);
                a_.fmov_xd(16, 2);
                stack_.pop_back();
                storeX(d - 2, X16);
                break;
            }
            case 0xA7: { // i32.wrap_i64
                if (!reach) break;
                const int d = static_cast<int>(stack_.size());
                if (d < 1 || stack_.back() != KT::I64) throw std::runtime_error("wrap");
                loadW(d - 1, W16);
                stack_[d - 1] = KT::I32;
                storeW(d - 1, W16);
                break;
            }
            case 0xAD: { // i64.extend_i32_u
                if (!reach) break;
                const int d = static_cast<int>(stack_.size());
                if (d < 1 || stack_.back() != KT::I32) throw std::runtime_error("extend_u");
                loadW(d - 1, W16);
                stack_[d - 1] = KT::I64;
                storeX(d - 1, X16);
                break;
            }
            case 0xBD: // i64.reinterpret_f64 / f64 bits already in 64-bit slot
            case 0xBF: { // f64.reinterpret_i64
                if (!reach) break;
                if (stack_.empty() || stack_.back() != KT::I64) throw std::runtime_error("reinterpret");
                break;
            }
            case 0xC1: { // i32.extend16_s
                if (!reach) break;
                const int d = static_cast<int>(stack_.size());
                if (d < 1 || stack_.back() != KT::I32) throw std::runtime_error("extend16");
                loadW(d - 1, W16);
                a_.sxth32(W16, W16);
                storeW(d - 1, W16);
                break;
            }
            case 0xFD: {
                const std::uint32_t sub = rd.uleb();
                emit_simd(sub);
                break;
            }
            case 0x0A: { // signal? wasn't in scan; skip
                rd.byte();
                break;
            }
            default:
                throw std::runtime_error("wasm unsupported opcode " + std::to_string(op));
            }
        }
        if (!ended_) {
            // Some translators emit the final end inside the byte stream; if the
            // stream ends right after instructions, fall through to the epilogue.
        }
        emit_epilogue();
        return true;
    }

    void asm_label_table(const std::vector<std::uint32_t> &depths, Label def_l) {
        const std::uint32_t n = static_cast<std::uint32_t>(depths.size());
        // W16 already holds the index (caller loaded it and popped it).
        a_.mov_reg(false, W18, W16);
        if (n == 0) {
            a_.b(def_l);
            return;
        }
        if (n <= 4095u) {
            a_.cmp_imm(false, W16, n);
        } else {
            a_.mov_imm32(W17, n);
            a_.cmp_reg(false, W16, W17);
        }
        a_.b_cond(HS, def_l);
        Table t;
        t.label = a_.label();
        t.targets.reserve(n);
        for (std::uint32_t depth : depths) t.targets.push_back(branch_label(depth));
        a_.adr_label(X17, t.label);
        a_.ldr_reg_w_uxtw_s2(W16, X17, W18);
        a_.add_reg_ext(true, X17, X17, W16, 6, 0); // sxtw
        a_.br(X17);
        tables_.push_back(std::move(t));
    }

    ProgramFn finish() {
        // Align and emit the literal / jump-table pool after the function code.
        while (a_.size() % 16) a_.nop();
        for (const auto &[label, bytes] : lits_) {
            a_.bind(label);
            for (std::uint8_t b : bytes) a_.bytes.push_back(b);
        }
        for (const Table &t : tables_) {
            // jump table doesn't need 16-byte alignment, only 4.
            while (a_.size() % 4) a_.nop();
            a_.bind(t.label);
            for (Label target : t.targets) a_.emit_rel32(target, t.label);
        }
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

// ---------------------------------------------------------------------------
// Native import implementations. These receive the low 32-bit addresses that
// the wasm translator uses as pointers.
// ---------------------------------------------------------------------------

static vuops::FlagPipe *fl_ptr(std::uint32_t p) {
    return reinterpret_cast<vuops::FlagPipe *>(static_cast<std::uintptr_t>(p));
}
static Vu0Regs *r_ptr(std::uint32_t p) {
    return reinterpret_cast<Vu0Regs *>(static_cast<std::uintptr_t>(p));
}

extern "C" std::uint32_t a64jit_mac(std::uint32_t fl) { return fl_ptr(fl)->mac(); }
extern "C" std::uint32_t a64jit_status(std::uint32_t fl) { return fl_ptr(fl)->status(); }
extern "C" std::uint32_t a64jit_clip(std::uint32_t fl) { return fl_ptr(fl)->clip(); }
extern "C" void a64jit_force_mac(std::uint32_t fl, std::uint32_t r) {
    Vu0Regs &regs = *r_ptr(r);
    fl_ptr(fl)->force_mac(regs.mac, regs.status);
}
extern "C" void a64jit_efu(std::uint32_t r, std::uint32_t index, std::uint32_t fs, std::uint32_t fsf) {
    vuops::efu(*r_ptr(r), index, fs, fsf);
}
extern "C" void a64jit_kick(std::uint32_t address) {
    if (g_dry) {
        if (g_kicks) g_kicks->push_back(address);
        return;
    }
    vu::kick(1, address);
}
extern "C" std::uint32_t a64jit_top() { return vu::top(); }
extern "C" std::uint32_t a64jit_itop() { return vu::itop(); }
extern "C" void a64jit_interpret(std::uint32_t r, std::uint32_t pc) {
    Vu0Regs &regs = *r_ptr(r);
    fl_ptr(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(vu_arena_flags())))->flush_q(regs);
    if (g_dry) {
        g_escape = pc;
        return;
    }
    vu::interpret(1, pc);
}

} // namespace

ProgramFn arm64_compile_wasm(const std::uint8_t *wasm, std::size_t size) {
    static bool once_log = false;
    if (!once_log) {
        once_log = true;
        std::fprintf(stderr, "[vu-jit] arena base %p low=%d\n", static_cast<void *>(vu_arena_base()), vu_arena_is_low() ? 1 : 0);
    }
    if (!vu_arena_is_low()) {
        static bool once = false;
        if (!once) { once = true; std::fprintf(stderr, "[vu-jit] arena is not mapped below 4 GiB; using interpreter\n"); }
        return nullptr;
    }
    if (!g_stubs_ready) {
        g_stub_targets.fn[0] = reinterpret_cast<std::uint64_t>(&a64jit_mac);
        g_stub_targets.fn[1] = reinterpret_cast<std::uint64_t>(&a64jit_status);
        g_stub_targets.fn[2] = reinterpret_cast<std::uint64_t>(&a64jit_clip);
        g_stub_targets.fn[3] = reinterpret_cast<std::uint64_t>(&a64jit_force_mac);
        g_stub_targets.fn[4] = reinterpret_cast<std::uint64_t>(&a64jit_efu);
        g_stub_targets.fn[5] = reinterpret_cast<std::uint64_t>(&a64jit_kick);
        g_stub_targets.fn[6] = reinterpret_cast<std::uint64_t>(&a64jit_top);
        g_stub_targets.fn[7] = reinterpret_cast<std::uint64_t>(&a64jit_itop);
        g_stub_targets.fn[8] = reinterpret_cast<std::uint64_t>(&a64jit_interpret);
    }
    try {
        WasmCompiler c(wasm, size);
        ProgramFn fn = c.compile();
        static bool reported = false;
        if (!fn && !reported) { reported = true; std::fprintf(stderr, "[vu-jit] compiler returned null\n"); }
        return fn;
    } catch (const std::exception &e) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "[vu-jit] native compile failed: %s\n", e.what());
        }
        return nullptr;
    }
}

} // namespace ps2::vu::jit

#else

namespace ps2::vu::jit {
ProgramFn arm64_compile_wasm(const std::uint8_t *, std::size_t) { return nullptr; }
} // namespace ps2::vu::jit

#endif
