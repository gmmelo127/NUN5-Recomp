#include "gif.hpp"
#include "../debug_path.hpp"
#include "../vu_micro.hpp"

#include "gs.hpp"
#include "gsdx_ipc.hpp"
#include "queue.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2::gif {

namespace {

struct Path {
    bool active = false;
    std::uint32_t nloop = 0, loop = 0, nreg = 0, reg = 0, flg = 0;
    std::uint64_t regs = 0;
    bool eop = false;
    bool address_data = false;
    // Kept in the serialized GIF state for compatibility with existing save
    // states (adding/removing it shifts the following sections).
    std::uint64_t tex0 = 0;
};

Path g_paths[4];
std::uint32_t g_stat = 0;
std::uint64_t g_tags[4][4];
const bool g_gif_full_walk = std::getenv("PS2_GIF_FULLWALK") != nullptr;
// Diagnostic flags are resolved once: they used to be function-local statics
// inside walk()'s per-qword loop, which paid a guarded getenv check for every
// GIF word and kept the compiler from hoisting the checks out of the loop.
const char *const g_diag_regs_s = std::getenv("PS2_GIF_REGS");
const unsigned long long g_diag_regs_frame = g_diag_regs_s ? std::strtoull(g_diag_regs_s, nullptr, 0) : ~0ull;
const bool g_diag_boca = std::getenv("PS2_BOCA_TRACE") != nullptr;
const bool g_diag_fmvdbg = std::getenv("PS2_FMV_DBG") != nullptr;
const char *const g_diag_ad_s = std::getenv("PS2_GIF_AD");
const unsigned long long g_diag_ad_frame = g_diag_ad_s ? std::strtoull(g_diag_ad_s, nullptr, 0) : ~0ull;
const bool g_gif_diag = g_diag_regs_s || g_diag_boca || g_diag_fmvdbg || g_diag_ad_s;
const bool g_gif_skip_all = std::getenv("PS2_GIF_SKIP_ALL") != nullptr;
const bool g_gif_wants_only = std::getenv("PS2_GIF_WANTS_ONLY") != nullptr;
const bool g_gif_reg_time = std::getenv("PS2_GIF_REG_TIME") != nullptr;
std::uint64_t g_reg_ns[256];

// Suppression of the game's FMV strip draws/upload packets when the runtime
// reassembles the frame into one texture. The packets are still walked (the
// runtime state and the CPU shadow need them), only the GSdx send is skipped.
bool g_strip_draw = false;
bool g_strip_image = false;
std::uint64_t g_last_tex0 = 0;
std::uint32_t g_last_prim = 0;
std::uint32_t g_last_uv = 0;
std::uint32_t g_strip_bp = 0;
const bool g_reassemble = false; // keep the game strips/state; the synthetic draw covers them

bool g_xyz_on = false;
std::vector<std::uint32_t> g_xyz;   // 4 words per captured XYZ2

template <typename Sink>
void walk(Path &p, const std::uint8_t *data, std::uint32_t qwc, Sink &sink) {
    const bool diag = g_gif_diag;
    const bool xyz = g_xyz_on;
    for (std::uint32_t i = 0; i < qwc; ++i) {
        Reg128 q;
        std::memcpy(&q, data + static_cast<std::size_t>(i) * 16, 16);
        if (!p.active) {
            p.nloop = static_cast<std::uint32_t>(q.d[0]) & 0x7FFFu;
            p.eop = (q.d[0] >> 15) & 1u;
            p.flg = static_cast<std::uint32_t>(q.d[0] >> 58) & 3u;
            p.nreg = static_cast<std::uint32_t>(q.d[0] >> 60) & 0xFu;
            if (!p.nreg) p.nreg = 16;
            p.regs = q.d[1];
            p.loop = 0;
            p.reg = 0;
            if (xyz) g_xyz.push_back(0xFFFFFFFFu);   // new draw-call marker
            sink.tag(p, q);
            p.active = p.nloop != 0;
            continue;
        }
        switch (p.flg) {
        case 0: {
            const std::uint32_t reg = static_cast<std::uint32_t>(p.regs >> (p.reg * 4)) & 0xFu;
            if (diag) {
                if (g_diag_regs_s && ps2::frame_count() == g_diag_regs_frame) {
                    static std::FILE *rfp = nullptr;
                    static bool rfinit = false;
                    if (!rfinit) { rfinit = true; rfp = std::fopen(ps2::debug::path("gif_regs.csv").c_str(), "w"); if (rfp) std::fprintf(rfp, "reg,w0,w1,w2,w3\n"); }
                    if (rfp) std::fprintf(rfp, "%u,%08X,%08X,%08X,%08X,%02X,%02X\n", reg, q.d[0], q.d[1], q.d[2], q.d[3],
                                          static_cast<unsigned>((q.d[1] >> 32) & 0xFFu), static_cast<unsigned>((q.d[1] >> 0) & 0xFFu));
                }
                if (g_diag_boca) {
                    static std::uint32_t last_st = 0;
                    static std::FILE *bfp = nullptr;
                    static bool binit = false;
                    if (!binit) { binit = true; bfp = std::fopen(ps2::debug::path("boca.csv").c_str(), "w"); if (bfp) std::fprintf(bfp, "frame,st,x,y\n"); }
                    if (reg == 0x01) last_st = q.d[0];
                    if (reg == 0x05 && bfp) {
                        const std::int32_t x = static_cast<std::int16_t>(q.d[0] & 0xFFFFu);
                        const std::int32_t y = static_cast<std::int16_t>((q.d[0] >> 16) & 0xFFFFu);
                        if (x >= -24700 && x <= -23700 && y >= 26500 && y <= 27150)
                            std::fprintf(bfp, "%llu,%08X,%d,%d\n",
                                         static_cast<unsigned long long>(ps2::frame_count()), last_st, x, y);
                    }
                }
                if ((reg == 0x06u || reg == 0x07u) && g_diag_fmvdbg) {
                    const std::uint32_t tbw = static_cast<std::uint32_t>(q.d[0] >> 14) & 0x3Fu;
                    const std::uint32_t psm = static_cast<std::uint32_t>(q.d[0] >> 20) & 0x3Fu;
                    const std::uint32_t tw = static_cast<std::uint32_t>(q.d[0] >> 26) & 0xFu;
                    const std::uint32_t th = static_cast<std::uint32_t>(q.d[0] >> 30) & 0xFu;
                    std::fprintf(stderr, "[gifdbg] f%llu flg0 tex%u v %016llX tbw%u psm%u tw%u th%u\n",
                                 static_cast<unsigned long long>(ps2::frame_count()), reg,
                                 static_cast<unsigned long long>(q.d[0]), tbw, psm, tw, th);
                }
                if ((reg == 0x08u || reg == 0x09u) && g_diag_fmvdbg)
                    std::fprintf(stderr, "[gifdbg] f%llu flg0 clamp%u v %016llX\n",
                                 static_cast<unsigned long long>(ps2::frame_count()), reg,
                                 static_cast<unsigned long long>(q.d[0]));
            }
            if (xyz && reg == 0x05) {
                g_xyz.push_back(q.d[0]);
                g_xyz.push_back(q.d[1]);
                g_xyz.push_back(q.d[2]);
                g_xyz.push_back(q.d[3]);
            }
            if (Sink::wants_packed(reg, q))
                sink.packed(reg, q);
            if (++p.reg >= p.nreg) {
                p.reg = 0;
                if (++p.loop >= p.nloop) p.active = false;
            }
            break;
        }
        case 1:
            for (int half = 0; half < 2 && p.active; ++half) {
                const std::uint32_t rr = static_cast<std::uint32_t>(p.regs >> (p.reg * 4)) & 0xFu;
                if (diag) {
                    if (g_diag_ad_s && ps2::frame_count() == g_diag_ad_frame) {
                        static std::FILE *adfp = nullptr;
                        static bool adinit = false;
                        if (!adinit) { adinit = true; adfp = std::fopen(ps2::debug::path("gif_ad.csv").c_str(), "w"); if (adfp) std::fprintf(adfp, "reg,val\n"); }
                        if (adfp) std::fprintf(adfp, "%u,%016llX\n", rr, static_cast<unsigned long long>(q.d[half]));
                    }
                    if (rr >= 0x06u && rr <= 0x09u && g_diag_fmvdbg)
                        std::fprintf(stderr, "[gifdbg] f%llu flg1 reg%u v %08X\n",
                                     static_cast<unsigned long long>(ps2::frame_count()), rr, q.d[half]);
                }
                if (Sink::wants_list(rr))
                    sink.reglist(rr, q.d[half]);
                if (++p.reg >= p.nreg) {
                    p.reg = 0;
                    if (++p.loop >= p.nloop) p.active = false;
                }
            }
            break;
        default: {
            const std::uint32_t run = std::min(qwc - i, p.nloop - p.loop);
            sink.image(data + static_cast<std::size_t>(i) * 16, run);
            p.loop += run;
            i += run - 1;
            if (p.loop >= p.nloop) p.active = false;
            break;
        }
        }
    }
}

struct GsSink {
    int path;
    static bool wants_packed(std::uint32_t, const Reg128 &) { return true; }
    static bool wants_list(std::uint32_t) { return true; }
    void tag(const Path &p, const Reg128 &q) {
        ++g_tags[path][p.flg];
        gs::g_state.q = 1.0f;
        if (((q.d[0] >> 46) & 1u) && p.flg == 0) gs::write(0x00, (q.d[0] >> 47) & 0x7FFu);
    }
    void packed(std::uint32_t reg, const Reg128 &q) { gs::write_packed(reg, q); }
    void reglist(std::uint32_t reg, std::uint64_t value) {
        static const char *const tx = std::getenv("PS2_GIF_TEX");
        static const unsigned long long txf = tx ? std::strtoull(tx, nullptr, 0) : ~0ull;
        if (tx && ps2::frame_count() == txf && (reg == 0x06 || reg == 0x14 || reg == 0x0A)) {
            static std::FILE *f = nullptr;
            static bool init = false;
            if (!init) { init = true; f = std::fopen(ps2::debug::path("gif_tex.csv").c_str(), "w"); if (f) std::fprintf(f, "frame,reg,val\n"); }
            if (f) { std::fprintf(f, "%llu,%02X,%016llX\n", (unsigned long long)ps2::frame_count(), reg,
                                 (unsigned long long)value); std::fflush(f); }
        }
        gs::write(reg, value);
    }
    // Keep the CPU shadow image transfers: the swizzle costs little and it
    // keeps GS->EE readbacks and the software fallback sane.
    void image(const std::uint8_t *data, std::uint32_t qwords) {
        static const char *const im = std::getenv("PS2_GIF_IMG");
        static const unsigned long long imf = im ? std::strtoull(im, nullptr, 0) : ~0ull;
        if (im && ps2::frame_count() == imf) {
            static std::FILE *f = nullptr;
            static bool init = false;
            if (!init) { init = true; f = std::fopen(ps2::debug::path("gif_img.csv").c_str(), "w"); if (f) std::fprintf(f, "frame,qwords,h0,h1\n"); }
            if (f) {
                std::uint32_t h0 = 2166136261u, h1 = 2166136261u;
                const std::uint32_t n = qwords * 16u;
                for (std::uint32_t k = 0; k < n && k < 4096u; ++k) {
                    h0 = (h0 ^ data[k]) * 16777619u;
                    h1 = (h1 + data[k] + k) * 2246822519u;
                }
                std::fprintf(f, "%llu,%u,%08X,%08X\n",
                             (unsigned long long)ps2::frame_count(), qwords, h0, h1);
                std::fflush(f);
            }
        }
        gs::write_image(data, qwords);
    }
};

void scan(Path &p, const std::uint8_t *data, std::uint32_t qwc) {
    std::uint32_t i = 0;
    while (i < qwc) {
        Reg128 q;
        if (!p.active) {
            std::memcpy(&q, data + static_cast<std::size_t>(i) * 16, 16);
            p.nloop = static_cast<std::uint32_t>(q.d[0]) & 0x7FFFu;
            p.flg = static_cast<std::uint32_t>(q.d[0] >> 58) & 3u;
            p.nreg = static_cast<std::uint32_t>(q.d[0] >> 60) & 0xFu;
            if (!p.nreg) p.nreg = 16;
            p.regs = q.d[1];
            p.loop = 0;
            p.reg = 0;
            p.address_data = false;
            if (p.flg == 0)
                for (std::uint32_t r = 0; r < p.nreg; ++r) p.address_data = p.address_data || ((p.regs >> (r * 4)) & 0xFu) == 0xEu;
            p.active = p.nloop != 0;
            ++i;
            continue;
        }
        if (p.flg == 0 && p.address_data) {
            for (; i < qwc && p.active; ++i) {
                const std::uint8_t *at = data + static_cast<std::size_t>(i) * 16;
                if (((p.regs >> (p.reg * 4)) & 0xFu) == 0xEu && at[8] >= 0x50 && at[8] <= 0x62) {
                    std::uint64_t value;
                    std::memcpy(&value, at, 8);
                    if (at[8] >= 0x60) gs::signal(at[8], value);
                    else if (at[8] <= 0x53) gs::note_transfer(at[8], value);
                }
                if (++p.reg >= p.nreg) {
                    p.reg = 0;
                    if (++p.loop >= p.nloop) p.active = false;
                }
            }
            continue;
        }
        const std::uint64_t done = static_cast<std::uint64_t>(p.loop) * p.nreg + p.reg;
        const std::uint64_t left = static_cast<std::uint64_t>(p.nloop) * p.nreg - done;
        std::uint64_t take, used;
        if (p.flg == 0) {
            take = used = std::min<std::uint64_t>(left, qwc - i);
        } else if (p.flg == 1) {
            take = std::min<std::uint64_t>((left + 1) / 2, qwc - i);
            used = std::min<std::uint64_t>(take * 2, left);
        } else {
            take = std::min<std::uint64_t>(p.nloop - p.loop, qwc - i);
            p.loop += static_cast<std::uint32_t>(take);
            if (p.loop >= p.nloop) p.active = false;
            i += static_cast<std::uint32_t>(take);
            continue;
        }
        p.loop = static_cast<std::uint32_t>((done + used) / p.nreg);
        p.reg = static_cast<std::uint32_t>((done + used) % p.nreg);
        if (used == left) p.active = false;
        i += static_cast<std::uint32_t>(take);
    }
}

Path g_scan[4];


}

void xyz_track(bool on) { g_xyz_on = on; if (!on) g_xyz.clear(); }
void xyz_clear() { g_xyz.clear(); }
const std::vector<std::uint32_t> &xyz_list() { return g_xyz; }

void reset() {
    g_stat = 0;
    if (gs::queue::active()) {
        for (Path &p : g_scan) p = Path{};
        gs::queue::post(gs::queue::kGifReset, 0, 0, nullptr, 0);
        return;
    }
    render_reset();
}

void render_reset() {
    for (Path &p : g_paths) p = Path{};
    gs::gsdx_ipc::send_soft_reset();
}

// With the GSdx backend the software renderer state (vertices, primitives,
// texture contexts) is never read; only the image-transfer registers and the
// image payloads are still useful (CPU shadow VRAM for state files and
// readbacks). Parsing the whole stream through GsSink cost a large part of the
// GS thread time, so the fast path keeps the tag/path parser and the A+D image
// setup but drops the per-vertex work.
struct FastSink {
    int path;
    // Registers that only feed the runtime's own vertex queue/raster (inactive
    // while GSdx renders) or that are GIF NOPs. A+D addresses are filtered too.
    // Everything else (PRIM/UV/TEX0/TEX2, transfer regs, FRAME/ZBUF, signals,
    // ...) still updates the shadow used by feed_image()/state/signals.
    static bool skip_reg(std::uint32_t reg) {
        // GIF NOP only; vertex filtering depends on the current PRIM.
        constexpr std::uint64_t kSkip = (1ull << 0x0F);
        return reg < 64u && ((kSkip >> reg) & 1u) != 0u;
    }
    static bool vertex_reg(std::uint32_t reg) {
        constexpr std::uint64_t k = (1ull << 0x01) | (1ull << 0x02) | (1ull << 0x04) |
                                    (1ull << 0x05) | (1ull << 0x0A) | (1ull << 0x0C) |
                                    (1ull << 0x0D);
        return reg < 64u && ((k >> reg) & 1u) != 0u;
    }
    // Decide in walk()'s hot loop. With GSdx the runtime only needs vertices
    // for sprite draws (prim 6), which feed FMV strip detection; triangle and
    // strip vertices are consumed by the backend alone.
    static bool wants(std::uint32_t reg, const Reg128 *q) {
        if (g_gif_full_walk) return true;   // A/B: old behaviour, process everything
        if (g_gif_skip_all) return false;   // diagnostic: no shadow writes
        const std::uint32_t r = (reg == 0xEu && q) ? (static_cast<std::uint32_t>(q->d[1]) & 0xFFu) : reg;
        if (skip_reg(r)) return false;
        if (vertex_reg(r) && (ps2::gs::g_state.prim & 7u) != 6u) return false;
        return true;
    }
    static bool wants_packed(std::uint32_t reg, const Reg128 &q) { return wants(reg, &q); }
    static bool wants_list(std::uint32_t reg) { return wants(reg, nullptr); }
    void tag(const Path &p, const Reg128 &) { ++g_tags[path][p.flg]; }
    void track(std::uint32_t reg, std::uint64_t value, std::uint32_t uv = 0) {
        if (reg == 0x00u) g_last_prim = static_cast<std::uint32_t>(value) & 7u;
        else if (reg == 0x03u) g_last_uv = uv ? uv : (static_cast<std::uint32_t>(value) & 0x1FFFu);
        else if (reg == 0x06u) g_last_tex0 = value;
        if (reg == 0x04u || reg == 0x05u) {
            const std::uint64_t t = g_last_tex0;
            const bool strip = ((t >> 14) & 0x3Fu) == 1u && ((t >> 20) & 0x3Fu) == 0u &&
                               ((t >> 26) & 0xFu) == 6u && ((t >> 30) & 0xFu) == 9u;
            if (g_reassemble && strip && g_last_prim == 6u && (g_last_uv == 8u || g_last_uv == 1032u)) {
                g_strip_draw = true;
                g_strip_bp = static_cast<std::uint32_t>(t & 0x3FFFu);
            }
        }
    }
    __attribute__((noinline)) void packed(std::uint32_t reg, const Reg128 &q) {
        if (g_gif_wants_only) return;
        const auto t0 = g_gif_reg_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const std::uint32_t eff = (reg == 0xEu) ? (static_cast<std::uint32_t>(q.d[1]) & 0xFFu) : reg;
        if (reg == 0xEu) {
            // A+D: the effective register is in the high qword.
            track(eff, q.d[0]);
            gs::write(eff, q.d[0]);
        } else {
            track(reg, q.d[0]);
            gs::write_packed(reg, q);
        }
        if (g_gif_reg_time)
            g_reg_ns[eff & 0xFFu] += static_cast<std::uint64_t>(
                std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count());
    }
    __attribute__((noinline)) void reglist(std::uint32_t reg, std::uint64_t value) {
        if (g_gif_wants_only) return;
        const auto t0 = g_gif_reg_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (reg == 0xEu) {
            gs::write(0xEu, value);
        } else {
            track(reg, value);
            gs::write(reg, value);
        }
        if (g_gif_reg_time)
            g_reg_ns[reg & 0xFFu] += static_cast<std::uint64_t>(
                std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count());
    }
    void image(const std::uint8_t *data, std::uint32_t qwords) {
        gs::write_image(data, qwords);
    }
};

// Diagnostic sink: parses the packet stream but writes nothing, to separate
// the cost of walk() itself from the shadow-state writes.
struct NullSink {
    static bool wants_packed(std::uint32_t, const Reg128 &) { return true; }
    static bool wants_list(std::uint32_t) { return true; }
    void tag(const Path &, const Reg128 &) {}
    void packed(std::uint32_t, const Reg128 &) {}
    void reglist(std::uint32_t, std::uint64_t) {}
    void image(const std::uint8_t *, std::uint32_t) {}
};

void xyz_track_env() {
    static const bool on = std::getenv("PS2_XYZ_TRACK") != nullptr;
    g_xyz_on = on;
}

// Diagnostic split (PS2_LOOP_STATS): time copying to the GSdx ring vs walking
// the packet stream to keep the CPU shadow state.
double g_gif_send_ms = 0, g_gif_walk_ms = 0;

// The Master Mode HUD sheet (512x256 PSMT8 at 0x3E00) is re-uploaded every
// frame with the "Botón START : Abrir menú" prompt baked into it. The menu now
// opens only with Select+Start and has no on-screen button, so blank the two
// text badges in the uploaded sheet. Palette index 57 is the sheet's fully
// transparent background entry.
struct HudPromptPatch {
    std::uint64_t bitblt = 0, trxpos = 0, trxreg = 0;
    std::uint32_t offset = 0;   // pixels already seen in the current image tag
    bool hit = false;
    bool dry = false;           // probe the packet without allocating a copy

    static bool wants_packed(std::uint32_t reg, const Reg128 &q) {
        const std::uint32_t eff = (reg == 0xEu) ? (static_cast<std::uint32_t>(q.d[1]) & 0xFFu) : reg;
        return eff >= 0x50u && eff <= 0x52u;
    }
    static bool wants_list(std::uint32_t reg) { return reg >= 0x50u && reg <= 0x52u; }

    void tag(const Path &p, const Reg128 &) {
        if (p.flg == 2) offset = 0;
    }
    void set(std::uint32_t reg, std::uint64_t value) {
        if (reg == 0x50u) bitblt = value;
        else if (reg == 0x51u) trxpos = value;
        else if (reg == 0x52u) trxreg = value;
    }
    void packed(std::uint32_t reg, const Reg128 &q) {
        if (reg == 0xEu) set(static_cast<std::uint32_t>(q.d[1]) & 0xFFu, q.d[0]);
        else set(reg, q.d[0]);
    }
    void reglist(std::uint32_t reg, std::uint64_t value) { set(reg, value); }

    void image(const std::uint8_t *data, std::uint32_t qwords) {
        const std::uint32_t dbp = static_cast<std::uint32_t>(bitblt >> 32) & 0x3FFFu;
        const std::uint32_t dpsm = static_cast<std::uint32_t>(bitblt >> 56) & 0x3Fu;
        const std::uint32_t w = static_cast<std::uint32_t>(trxreg) & 0xFFFu;
        const std::uint32_t h = static_cast<std::uint32_t>(trxreg >> 32) & 0xFFFu;
        const std::uint32_t sax = static_cast<std::uint32_t>(trxpos >> 32) & 0x7FFu;
        const std::uint32_t say = static_cast<std::uint32_t>(trxpos >> 48) & 0x7FFu;
        const std::uint32_t pixels = qwords * 16u;   // PSMT8: one byte per texel
        if (dbp != 0x3E00u || dpsm != 0x13u || w != 512u || h != 256u || sax != 0u || say != 0u) {
            offset += pixels;
            return;
        }
        constexpr std::uint32_t x0 = 255, x1 = 436, y0 = 15, y1 = 63;
        constexpr std::uint8_t clear = 57;  // palette entry with alpha 0
        std::uint8_t *out = const_cast<std::uint8_t *>(data);
        const std::uint32_t first = offset / 512u;
        const std::uint32_t last = (offset + pixels + 511u) / 512u;
        for (std::uint32_t y = std::max(first, y0); y < std::min(last, y1); ++y) {
            const std::uint32_t at = y * 512u + x0;
            if (at < offset || at + (x1 - x0) > offset + pixels) continue;
            if (!dry) std::memset(out + (at - offset), clear, x1 - x0);
            hit = true;
        }
        offset += pixels;
    }
};

static bool hud_prompt_patch_enabled() {
    static const bool enabled = std::getenv("PS2_KEEP_HUD_PROMPT") == nullptr;
    return enabled;
}

void render(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (path == 1) ps2::vu::begin_packet();
    xyz_track_env();
    static const bool timing = ps2::loop_stats_on();
    static const bool no_walk = std::getenv("PS2_NO_GIF_WALK") != nullptr;
    static const bool null_sink = std::getenv("PS2_NO_GIF_SINK") != nullptr;
    // The hardware backend consumes the packet stream. Only the Master Mode HUD
    // upload is rewritten (large transfers only), everything else is passed
    // through untouched. The walk runs after the send so the reassembly's local
    // copies (made in kick) read the strip that was just uploaded to GSdx.
    const auto t0 = timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::vector<std::uint8_t> patched;
    const std::uint8_t *packet = data;
    if (hud_prompt_patch_enabled() && qwc >= 2048u) {
        // Almost every large packet is vertex/image data unrelated to the HUD
        // sheet; probe first and only allocate/copy the rare packet that hits.
        HudPromptPatch probe;
        probe.dry = true;
        probe.bitblt = gs::g_state.bitbltbuf;
        probe.trxpos = gs::g_state.trxpos;
        probe.trxreg = gs::g_state.trxreg;
        Path pre = g_paths[path];
        const bool xyz_saved = g_xyz_on;
        g_xyz_on = false;   // the pre-pass is not a real draw packet
        walk(pre, data, qwc, probe);
        if (probe.hit) {
            patched.assign(data, data + static_cast<std::size_t>(qwc) * 16u);
            HudPromptPatch patch;
            patch.bitblt = gs::g_state.bitbltbuf;
            patch.trxpos = gs::g_state.trxpos;
            patch.trxreg = gs::g_state.trxreg;
            Path pre2 = g_paths[path];
            walk(pre2, patched.data(), qwc, patch);
            if (patch.hit) packet = patched.data();
        }
        g_xyz_on = xyz_saved;
    }
    gs::gsdx_ipc::send_gif(path, packet, qwc);
    const auto t1 = timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    static const bool count_gif = std::getenv("PS2_GS_DEBUG") != nullptr;
    if (count_gif) gs::backend_gif_bytes(static_cast<std::uint64_t>(qwc) * 16);
    if (!no_walk) {
        if (null_sink) {
            NullSink sink;
            walk(g_paths[path], packet, qwc, sink);
        } else if (gs::gsdx_ipc::active()) {
            FastSink sink{path};
            walk(g_paths[path], packet, qwc, sink);
        } else {
            GsSink sink{path};
            walk(g_paths[path], packet, qwc, sink);
        }
    }
    if (timing) {
        const auto t2 = std::chrono::steady_clock::now();
        g_gif_send_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
        g_gif_walk_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
    }
}

void transfer(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (!gs::queue::active()) {
        render(path, data, qwc);
        return;
    }
    if (gs::queue::role() != gs::queue::Role::Vu) scan(g_scan[path], data, qwc);
    gs::queue::post(gs::queue::kGif, static_cast<std::uint32_t>(path), qwc, data, qwc * 16);
}

void scan_signals(int path, const std::uint8_t *data, std::uint32_t qwc) { scan(g_scan[path], data, qwc); }

bool busy(int path) { return g_paths[path].active; }

void stats() {
    for (int p = 1; p < 4; ++p)
        std::fprintf(stderr, "[gif] path %d tags: packed %llu reglist %llu image %llu\n", p,
                     static_cast<unsigned long long>(g_tags[p][0]), static_cast<unsigned long long>(g_tags[p][1]),
                     static_cast<unsigned long long>(g_tags[p][2] + g_tags[p][3]));
    if (g_gif_send_ms > 0.0 || g_gif_walk_ms > 0.0)
        std::fprintf(stderr, "[gif] time total send %.1f ms walk %.1f ms\n", g_gif_send_ms, g_gif_walk_ms);
    std::uint64_t ns_total = 0;
    for (const std::uint64_t v : g_reg_ns) ns_total += v;
    if (ns_total)
    {
        std::fprintf(stderr, "[gif] reg-time total %.1f ms\n", static_cast<double>(ns_total) / 1e6);
        for (int k = 0; k < 12; ++k)
        {
            int best = -1;
            for (int r = 0; r < 256; ++r)
                if (g_reg_ns[r] && (best < 0 || g_reg_ns[r] > g_reg_ns[best]))
                    best = r;
            if (best < 0)
                break;
            std::fprintf(stderr, "[gif] reg-time %02X %.1f ms\n", best, static_cast<double>(g_reg_ns[best]) / 1e6);
            g_reg_ns[best] = 0;
        }
    }
}

std::uint32_t read(std::uint32_t a) {
    // While PATH3 is masked a real GIF holds the stalled channel 2 transfer in its FIFO, and
    // games wait for FQC to read non-zero before they touch the GS; transfers here are
    // immediate, so report the FIFO full for as long as the mask is up.
    if ((a & 0xF0u) == 0x20u) return g_stat | ((g_stat & 2u) ? 16u << 24 : 0u);
    return 0;
}

void write(std::uint32_t a, std::uint32_t v) {
    if ((a & 0xF0u) == 0x00u && (v & 1u)) reset();
    if ((a & 0xF0u) == 0x10u) g_stat = (g_stat & ~1u) | (v & 1u);
}

void set_path3_masked(bool masked) {
    g_stat = (g_stat & ~2u) | (masked ? 2u : 0u);
    static const bool trace = std::getenv("PS2_TRACE_PATH3") != nullptr;
    if (trace) std::fprintf(stderr, "[gif] path3 %s\n", masked ? "masked" : "unmasked");
}

}

namespace ps2::gif {

// Version 3 states were saved before Path::tex0 was added. The old layout is
// the same struct without the trailing u64, so it is 8 bytes shorter per path
// (64 bytes for g_paths + g_scan). Try the current layout first and fall back
// to the old one when the next section is not "iop".
struct PathOld {
    bool active;
    std::uint32_t nloop, loop, nreg, reg, flg;
    std::uint64_t regs;
    bool eop;
    bool address_data;
};
static_assert(sizeof(PathOld) == 40, "legacy GIF path layout changed");

static void convert_old_paths(Path (&dst)[4], const PathOld (&src)[4]) {
    for (int i = 0; i < 4; ++i) {
        Path p{};
        std::memcpy(&p, &src[i], sizeof(src[i]));
        p.tex0 = 0;
        dst[i] = p;
    }
}

void state(ps2::state::Stream &s) {
    s.tag("gif");
    if (s.saving()) {
        s.pod(g_paths);
        s.pod(g_stat);
        s.pod(g_tags);
        s.pod(g_scan);
        return;
    }

    const std::size_t start = s.tell();
    const auto next_is_iop = [&] {
        const std::size_t p = s.tell();
        char tag[8];
        s.bytes(tag, 8);
        s.seek(p);
        static const char iop[8] = {'i', 'o', 'p', 0, 0, 0, 0, 0};
        return std::memcmp(tag, iop, 8) == 0;
    };

    Path paths[4]{}, scan[4]{};
    std::uint32_t stat = 0;
    std::uint64_t tags[4][4]{};
    s.pod(paths);
    s.pod(stat);
    s.pod(tags);
    s.pod(scan);
    if (next_is_iop()) {
        std::memcpy(g_paths, paths, sizeof(g_paths));
        g_stat = stat;
        std::memcpy(g_tags, tags, sizeof(g_tags));
        std::memcpy(g_scan, scan, sizeof(g_scan));
        return;
    }

    s.seek(start);
    PathOld old_paths[4]{}, old_scan[4]{};
    s.pod(old_paths);
    s.pod(stat);
    s.pod(tags);
    s.pod(old_scan);
    if (std::getenv("PS2_STATE_DEBUG")) {
        const std::size_t p = s.tell();
        unsigned char next[8] = {};
        s.bytes(next, 8);
        s.seek(p);
        std::fprintf(stderr, "[state] gif old: start=%zu end=%zu sizeof(Path)=%zu sizeof(PathOld)=%zu next=%02X%02X%02X%02X%02X%02X%02X%02X\n",
                     start, p, sizeof(Path), sizeof(PathOld), next[0], next[1], next[2], next[3], next[4], next[5], next[6], next[7]);
    }
    if (!next_is_iop()) throw std::runtime_error("state section mismatch at gif");
    convert_old_paths(g_paths, old_paths);
    g_stat = stat;
    std::memcpy(g_tags, tags, sizeof(g_tags));
    convert_old_paths(g_scan, old_scan);
}

}
