#include "iop.hpp"
#include "kernel.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2::iop {

alignas(64) std::uint8_t g_ram[kRamSize + 16];
Cpu g_cpu;

namespace {

inline std::int32_t simm(std::uint32_t w) { return static_cast<std::int16_t>(w & 0xFFFFu); }

std::vector<std::uint8_t> g_probes;

bool load_probes() {
    const char *spec = std::getenv("PS2_IOP_PROBE");
    if (!spec) return false;
    g_probes.assign(kRamSize / 32, 0);
    for (const char *p = spec; *p;) {
        char *end = nullptr;
        const std::uint32_t a = static_cast<std::uint32_t>(std::strtoul(p, &end, 16)) & (kRamSize - 1);
        g_probes[a >> 5] |= static_cast<std::uint8_t>(1u << ((a >> 2) & 7u));
        p = *end ? end + 1 : end;
    }
    return true;
}

void probe(const Cpu &c, std::uint32_t pc) {
    const kernel::Thread *t = kernel::current();
    std::fprintf(stderr, "[iop-probe] 0x%08X a0 %08X a1 %08X a2 %08X a3 %08X v0 %08X v1 %08X s0 %08X s1 %08X ra %08X thread %d time %llu\n", pc, c.r[4], c.r[5], c.r[6],
                 c.r[7], c.r[2], c.r[3], c.r[16], c.r[17], c.r[31], t ? t->id : 0, static_cast<unsigned long long>(kernel::now()));
    static const char *reg = std::getenv("PS2_IOP_PROBE_MEM");
    if (reg) {
        const std::uint32_t base = phys(c.r[std::atoi(reg) & 31]);
        if (base + 64 <= kRamSize) {
            std::fprintf(stderr, "[iop-probe]   r%s:", reg);
            for (std::uint32_t i = 0; i < 16; ++i) std::fprintf(stderr, " %08X", ram32(base + i * 4));
            std::fprintf(stderr, "\n");
        }
    }
}

void bad(Cpu &c, std::uint32_t pc, std::uint32_t w) {
    std::fprintf(stderr, "[iop] unknown instruction %08X at 0x%08X (ra 0x%08X)\n", w, pc, c.r[31]);
    kernel::fault("unknown instruction");
}

} // namespace

namespace {
[[gnu::always_inline]] inline std::uint32_t ld32_fast(std::uint32_t a) {
    const std::uint32_t p = a & 0x1FFFFFFFu;
    std::uint32_t v;
    if (p < 0x00800000u) { std::memcpy(&v, g_ram + (p & (kRamSize - 1)), 4); return v; }
    return read32(a);
}
[[gnu::always_inline]] inline void st32_fast(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t p = a & 0x1FFFFFFFu;
    if (p < 0x00800000u) { std::memcpy(g_ram + (p & (kRamSize - 1)), &v, 4); return; }
    write32(a, v);
}
} // namespace

std::uint32_t fetch(std::uint32_t pc) {
    const std::uint32_t p = phys(pc);
    if (p < 0x00800000u) return ram32(p);
    return kernel::fetch_special(pc);
}

template <bool Probe>
static void execute_impl(Cpu &c, std::int64_t &budget) {
    constexpr std::uint32_t kIopMask = kRamSize - 1;
    constexpr std::uint32_t kRamWindow = 0x00800000u;
    std::uint32_t pc = c.pc;
    std::uint32_t npc = c.npc;
    while (budget-- > 0) {
        const std::uint32_t cur_pc = pc;
        if constexpr (Probe) {
            const std::uint32_t a = cur_pc & (kRamSize - 1);
            if (g_probes[a >> 5] & (1u << ((a >> 2) & 7u))) probe(c, cur_pc);
        }
        const std::uint32_t fp = cur_pc & 0x1FFFFFFFu;
        std::uint32_t w;
        if (fp < kRamWindow) {
            std::memcpy(&w, g_ram + (fp & kIopMask), 4);
        } else {
            c.pc = cur_pc; c.npc = npc;
            w = kernel::fetch_special(cur_pc);
            pc = c.pc; npc = c.npc;
        }
        pc = npc;
        npc += 4;
        const std::uint32_t rs = (w >> 21) & 31u, rt = (w >> 16) & 31u, rd = (w >> 11) & 31u, sa = (w >> 6) & 31u;
        std::uint32_t *r = c.r;
        switch (w >> 26) {
        case 0x00:
            switch (w & 63u) {
            case 0x00: r[rd] = r[rt] << sa; break;
            case 0x02: r[rd] = r[rt] >> sa; break;
            case 0x03: r[rd] = static_cast<std::uint32_t>(static_cast<std::int32_t>(r[rt]) >> sa); break;
            case 0x04: r[rd] = r[rt] << (r[rs] & 31u); break;
            case 0x06: r[rd] = r[rt] >> (r[rs] & 31u); break;
            case 0x07: r[rd] = static_cast<std::uint32_t>(static_cast<std::int32_t>(r[rt]) >> (r[rs] & 31u)); break;
            case 0x08: npc = r[rs]; break;
            case 0x09: { const std::uint32_t t = r[rs]; r[rd] = cur_pc + 8; npc = t; break; }
            case 0x0C:
                c.pc = pc; c.npc = npc;
                kernel::syscall(c, cur_pc);
                pc = c.pc; npc = c.npc;
                break;
            case 0x0D:
                std::fprintf(stderr, "[iop] break at 0x%08X\n", cur_pc);
                break;
            case 0x0F: break;
            case 0x10: r[rd] = c.hi; break;
            case 0x11: c.hi = r[rs]; break;
            case 0x12: r[rd] = c.lo; break;
            case 0x13: c.lo = r[rs]; break;
            case 0x18: {
                const std::int64_t p = static_cast<std::int64_t>(static_cast<std::int32_t>(r[rs])) * static_cast<std::int32_t>(r[rt]);
                c.lo = static_cast<std::uint32_t>(p);
                c.hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(p) >> 32);
                break;
            }
            case 0x19: {
                const std::uint64_t p = static_cast<std::uint64_t>(r[rs]) * r[rt];
                c.lo = static_cast<std::uint32_t>(p);
                c.hi = static_cast<std::uint32_t>(p >> 32);
                break;
            }
            case 0x1A: {
                const auto n = static_cast<std::int32_t>(r[rs]), d = static_cast<std::int32_t>(r[rt]);
                if (d == 0) { c.lo = n < 0 ? 1u : 0xFFFFFFFFu; c.hi = static_cast<std::uint32_t>(n); }
                else if (n == INT32_MIN && d == -1) { c.lo = static_cast<std::uint32_t>(INT32_MIN); c.hi = 0; }
                else { c.lo = static_cast<std::uint32_t>(n / d); c.hi = static_cast<std::uint32_t>(n % d); }
                break;
            }
            case 0x1B:
                if (r[rt] == 0) { c.lo = 0xFFFFFFFFu; c.hi = r[rs]; }
                else { c.lo = r[rs] / r[rt]; c.hi = r[rs] % r[rt]; }
                break;
            case 0x20: case 0x21: r[rd] = r[rs] + r[rt]; break;
            case 0x22: case 0x23: r[rd] = r[rs] - r[rt]; break;
            case 0x24: r[rd] = r[rs] & r[rt]; break;
            case 0x25: r[rd] = r[rs] | r[rt]; break;
            case 0x26: r[rd] = r[rs] ^ r[rt]; break;
            case 0x27: r[rd] = ~(r[rs] | r[rt]); break;
            case 0x2A: r[rd] = static_cast<std::int32_t>(r[rs]) < static_cast<std::int32_t>(r[rt]); break;
            case 0x2B: r[rd] = r[rs] < r[rt]; break;
            default:
                c.pc = pc; c.npc = npc;
                bad(c, cur_pc, w);
                return;
            }
            break;
        case 0x01: {
            const bool link = (rt & 0x1Eu) == 0x10u;
            const bool taken = (rt & 1u) ? static_cast<std::int32_t>(r[rs]) >= 0 : static_cast<std::int32_t>(r[rs]) < 0;
            if (link) r[31] = cur_pc + 8;
            if (taken) npc = cur_pc + 4 + (static_cast<std::uint32_t>(simm(w)) << 2);
            break;
        }
        case 0x02: npc = (cur_pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x03: r[31] = cur_pc + 8; npc = (cur_pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x04: if (r[rs] == r[rt]) npc = cur_pc + 4 + (static_cast<std::uint32_t>(simm(w)) << 2); break;
        case 0x05: if (r[rs] != r[rt]) npc = cur_pc + 4 + (static_cast<std::uint32_t>(simm(w)) << 2); break;
        case 0x06: if (static_cast<std::int32_t>(r[rs]) <= 0) npc = cur_pc + 4 + (static_cast<std::uint32_t>(simm(w)) << 2); break;
        case 0x07: if (static_cast<std::int32_t>(r[rs]) > 0) npc = cur_pc + 4 + (static_cast<std::uint32_t>(simm(w)) << 2); break;
        case 0x08: case 0x09: r[rt] = r[rs] + static_cast<std::uint32_t>(simm(w)); break;
        case 0x0A: r[rt] = static_cast<std::int32_t>(r[rs]) < simm(w); break;
        case 0x0B: r[rt] = r[rs] < static_cast<std::uint32_t>(simm(w)); break;
        case 0x0C: r[rt] = r[rs] & (w & 0xFFFFu); break;
        case 0x0D: r[rt] = r[rs] | (w & 0xFFFFu); break;
        case 0x0E: r[rt] = r[rs] ^ (w & 0xFFFFu); break;
        case 0x0F: r[rt] = w << 16; break;
        case 0x10:
            if (rs == 0) r[rt] = rd == 12 ? c.status : rd == 13 ? c.cause : rd == 14 ? c.epc : rd == 15 ? 0x1Fu : 0u;
            else if (rs == 4) {
                if (rd == 12) kernel::set_status(c, r[rt]);
                else if (rd == 13) c.cause = r[rt];
                else if (rd == 14) c.epc = r[rt];
            } else if ((w & 63u) == 0x10) {
                c.status = (c.status & ~0xFu) | ((c.status >> 2) & 0xFu);
            }
            break;
        case 0x20: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) r[rt] = static_cast<std::uint32_t>(static_cast<std::int8_t>(g_ram[p & kIopMask]));
            else {
                c.pc = pc; c.npc = npc;
                r[rt] = static_cast<std::uint32_t>(static_cast<std::int8_t>(read8(a)));
                pc = c.pc; npc = c.npc;
            }
            break;
        }
        case 0x21: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) {
                std::int16_t v;
                std::memcpy(&v, g_ram + (p & kIopMask), 2);
                r[rt] = static_cast<std::uint32_t>(v);
            } else {
                c.pc = pc; c.npc = npc;
                r[rt] = static_cast<std::uint32_t>(static_cast<std::int16_t>(read16(a)));
                pc = c.pc; npc = c.npc;
            }
            break;
        }
        case 0x22: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w)), shift = (a & 3u) * 8u;
            const std::uint32_t addr = a & ~3u, p = addr & 0x1FFFFFFFu;
            std::uint32_t mem;
            if (p < kRamWindow) std::memcpy(&mem, g_ram + (p & kIopMask), 4);
            else { c.pc = pc; c.npc = npc; mem = read32(addr); pc = c.pc; npc = c.npc; }
            r[rt] = (mem << (24u - shift)) | (r[rt] & (0x00FFFFFFu >> shift));
            break;
        }
        case 0x23: r[rt] = ld32_fast(r[rs] + static_cast<std::uint32_t>(simm(w))); break;
        case 0x24: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) r[rt] = g_ram[p & kIopMask];
            else { c.pc = pc; c.npc = npc; r[rt] = read8(a); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x25: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) { std::uint16_t v; std::memcpy(&v, g_ram + (p & kIopMask), 2); r[rt] = v; }
            else { c.pc = pc; c.npc = npc; r[rt] = read16(a); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x26: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w)), shift = (a & 3u) * 8u;
            const std::uint32_t addr = a & ~3u, p = addr & 0x1FFFFFFFu;
            std::uint32_t mem;
            if (p < kRamWindow) std::memcpy(&mem, g_ram + (p & kIopMask), 4);
            else { c.pc = pc; c.npc = npc; mem = read32(addr); pc = c.pc; npc = c.npc; }
            r[rt] = (mem >> shift) | (shift ? (r[rt] & ~(0xFFFFFFFFu >> shift)) : 0u);
            break;
        }
        case 0x28: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) g_ram[p & kIopMask] = static_cast<std::uint8_t>(r[rt]);
            else { c.pc = pc; c.npc = npc; write8(a, static_cast<std::uint8_t>(r[rt])); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x29: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            const std::uint32_t p = a & 0x1FFFFFFFu;
            if (p < kRamWindow) { std::uint16_t v = static_cast<std::uint16_t>(r[rt]); std::memcpy(g_ram + (p & kIopMask), &v, 2); }
            else { c.pc = pc; c.npc = npc; write16(a, static_cast<std::uint16_t>(r[rt])); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x2A: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w)), shift = (3u - (a & 3u)) * 8u;
            const std::uint32_t addr = a & ~3u, p = addr & 0x1FFFFFFFu;
            std::uint32_t mem;
            if (p < kRamWindow) std::memcpy(&mem, g_ram + (p & kIopMask), 4);
            else { c.pc = pc; c.npc = npc; mem = read32(addr); pc = c.pc; npc = c.npc; }
            const std::uint32_t v = (r[rt] >> shift) | (shift ? (mem & ~(0xFFFFFFFFu >> shift)) : 0u);
            if (p < kRamWindow) std::memcpy(g_ram + (p & kIopMask), &v, 4);
            else { c.pc = pc; c.npc = npc; write32(addr, v); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x2B: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w));
            st32_fast(a, r[rt]);
            break;
        }
        case 0x2E: {
            const std::uint32_t a = r[rs] + static_cast<std::uint32_t>(simm(w)), shift = (a & 3u) * 8u;
            const std::uint32_t addr = a & ~3u, p = addr & 0x1FFFFFFFu;
            std::uint32_t mem;
            if (p < kRamWindow) std::memcpy(&mem, g_ram + (p & kIopMask), 4);
            else { c.pc = pc; c.npc = npc; mem = read32(addr); pc = c.pc; npc = c.npc; }
            const std::uint32_t v = (r[rt] << shift) | (shift ? (mem & ((1u << shift) - 1u)) : 0u);
            if (p < kRamWindow) std::memcpy(g_ram + (p & kIopMask), &v, 4);
            else { c.pc = pc; c.npc = npc; write32(addr, v); pc = c.pc; npc = c.npc; }
            break;
        }
        case 0x2F: break;
        case kHleOpcode:
            c.pc = r[31];
            c.npc = c.pc + 4;
            r[0] = 0;
            call_hle(c, w & 0x03FFFFFFu);
            r[0] = 0;
            pc = c.pc; npc = c.npc;
            if (kernel::switch_pending()) { c.pc = pc; c.npc = npc; return; }
            continue;
        default:
            c.pc = pc; c.npc = npc;
            bad(c, cur_pc, w);
            return;
        }
        r[0] = 0;
        if (kernel::switch_pending()) { c.pc = pc; c.npc = npc; return; }
    }
    c.pc = pc; c.npc = npc;
}

void execute(Cpu &c, std::int64_t &budget) {
    static const bool probing = load_probes();
    if (probing) execute_impl<true>(c, budget);
    else execute_impl<false>(c, budget);
}
}
