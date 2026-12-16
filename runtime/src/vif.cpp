#include "vif.hpp"

#include "debug_path.hpp"
#include "dmac.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vu_micro.hpp"

#include "ps2/state.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <vector>

namespace ps2::vif {

namespace {
bool g_unpack_track = false;
bool g_geom_halfstep = false;
bool g_geom_gate_tick = false;
std::vector<UnpackBlock> g_unpack_prev;
std::vector<UnpackBlock> g_unpack_blocks;
const std::vector<UnpackBlock> *g_sub_cur = nullptr;
const std::vector<UnpackBlock> *g_sub_prev = nullptr;
const std::vector<int> *g_sub_match = nullptr;
std::size_t g_sub_pos = 0;
float g_sub_alpha = 0.5f;
std::vector<std::uint32_t> g_sub_buf;
std::vector<std::size_t> g_nn_best, g_nn_rev;
std::vector<double> g_nn_dist, g_nn_rdist;
std::uint64_t g_sub_calls = 0, g_sub_applied = 0, g_sub_mismatch = 0;
bool g_sub_safe = false;
bool g_sub_interp = false;
bool g_sub_nn = false;
std::uint32_t g_src_tag = 0;
VifRec g_vif_rec[64];
unsigned g_vif_rec_n = 0;

std::vector<GeomUploads> g_geom_seq;
bool g_sub_limits_init = false;
double g_sub_max_angle = 20.0;
double g_sub_max_trans = 200.0;

inline float as_f(std::uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }

// A 4x4 group is treated as an affine matrix when its last column is (0,0,0,1).
inline bool float_word(std::uint32_t w) {
    const float f = as_f(w);
    return std::isfinite(f) && std::fabs(f) <= 1e6f;
}

inline bool matrix_at(const std::uint32_t *m) {
    if (!(m[3] == 0u && m[7] == 0u && m[11] == 0u && m[15] == 0x3F800000u)) return false;
    // reject degenerate "matrices" (vertex data with a 1 every fourth word)
    const double a = as_f(m[0]), b = as_f(m[1]), c = as_f(m[2]);
    const double d = as_f(m[4]), e = as_f(m[5]), f = as_f(m[6]);
    const double g = as_f(m[8]), h = as_f(m[9]), i = as_f(m[10]);
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    return det > 0.2 && det < 5.0;
}

// Block classes: matrix-only (all 16-word groups are affine), float data (all
// words are finite model floats), or other (packed/fixed point/flags).
int classify_block(const UnpackBlock &c) {
    if (c.words >= 16 && c.words % 16 == 0) {
        bool all = true;
        for (std::size_t k = 0; k + 16 <= c.words && all; k += 16)
            if (!matrix_at(&c.data[k])) all = false;
        if (all) return 0;
    }
    bool floats = true;
    for (std::size_t k = 0; k < c.words && floats; ++k)
        if (!float_word(c.data[k])) floats = false;
    return floats ? 1 : 2;
}

}

void unpack_set_safe(bool on) { g_sub_safe = on; }

namespace {

// Rotation angle between two row-major/column-major 3x3 parts (both conventions
// give the same trace of R1^T R2 for orthonormal matrices, which is what the
// game uploads). Falls back to 0 for degenerate input.
double matrix_angle(const std::uint32_t *a, const std::uint32_t *b) {
    // compare the 3x3 part of two 4x4 groups, skipping the translation column
    double r[3][3], q[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            r[i][j] = as_f(a[i * 4 + j]);
            q[i][j] = as_f(b[i * 4 + j]);
        }
    double tr = 0.0;
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) tr += r[k][i] * q[k][i];
    tr = (tr - 1.0) * 0.5;
    if (tr > 1.0) tr = 1.0;
    if (tr < -1.0) tr = -1.0;
    return std::acos(tr) * 180.0 / 3.14159265358979323846;
}

double matrix_translation(const std::uint32_t *a, const std::uint32_t *b) {
    double dx = as_f(a[12]) - as_f(b[12]);
    double dy = as_f(a[13]) - as_f(b[13]);
    double dz = as_f(a[14]) - as_f(b[14]);
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void orthonormalise(std::uint32_t *m) {
    double c[3][3];
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) c[i][j] = as_f(m[i * 4 + j]);
    auto normalize = [](double *v) {
        const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (n > 1e-8) { v[0] /= n; v[1] /= n; v[2] /= n; }
    };
    normalize(c[0]);
    const double d = c[0][0] * c[1][0] + c[0][1] * c[1][1] + c[0][2] * c[1][2];
    for (int i = 0; i < 3; ++i) c[1][i] -= d * c[0][i];
    normalize(c[1]);
    c[2][0] = c[0][1] * c[1][2] - c[0][2] * c[1][1];
    c[2][1] = c[0][2] * c[1][0] - c[0][0] * c[1][2];
    c[2][2] = c[0][0] * c[1][1] - c[0][1] * c[1][0];
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) {
            const float f = static_cast<float>(c[i][j]);
            std::memcpy(&m[i * 4 + j], &f, 4);
        }
    m[3] = 0u; m[7] = 0u; m[11] = 0u;
}

}  // namespace

BlendInfo analyze_unpacks(const std::vector<UnpackBlock> &cur,
                          const std::vector<UnpackBlock> &prev, bool collect_samples) {
    BlendInfo info;
    const std::size_t n = std::min(cur.size(), prev.size());
    for (std::size_t i = 0; i < n; ++i) {
        const UnpackBlock &c = cur[i], &p = prev[i];
        if (c.addr != p.addr || c.words != p.words || c.words < 8 || c.data.size() != c.words ||
            p.data.size() != p.words)
            continue;
        bool same = true;
        for (std::size_t k = 0; k < c.words && same; ++k)
            if (c.data[k] != p.data[k]) same = false;
        if (same) continue;
        ++info.total;
        const int cls = classify_block(c);
        const bool affine = cls == 0;
        if (affine) {
            for (std::size_t k = 0; k + 16 <= c.words; k += 16) {
                const double angle = matrix_angle(&c.data[k], &p.data[k]);
                const double trans = matrix_translation(&c.data[k], &p.data[k]);
                if (angle > info.max_angle_deg) info.max_angle_deg = angle;
                if (trans > info.max_translation) info.max_translation = trans;
            }
        }
        const bool floats = cls == 1;
        if (floats && info.float_samples < 8) {
            const int s = info.float_samples++;
            info.float_addr[s] = c.addr;
            info.float_words[s] = c.words;
            info.float_src[s] = c.src;
            info.float_v0[s] = c.data.empty() ? 0u : c.data[0];
        }
        if (affine) {
            ++info.affine;
            if (info.affine_samples < 8) {
                const int s = info.affine_samples++;
                info.affine_addr[s] = c.addr;
                info.affine_words[s] = c.words;
            }
        }
        else if (floats) ++info.float_data;
        else {
            ++info.other;
            if (info.fmt_samples < 40) {
                const int s = info.fmt_samples++;
                info.fmt_vn[s] = c.vn;
                info.fmt_vl[s] = c.vl;
                info.fmt_addr[s] = c.addr;
                info.fmt_words[s] = c.words;
                info.fmt_masked[s] = c.masked ? 1u : 0u;
                info.fmt_usn[s] = c.usn ? 1u : 0u;
            }
            if (collect_samples && info.other_samples < 4) {
                const int s = info.other_samples++;
                info.other_addr[s] = c.addr;
                info.other_words[s] = c.words;
                for (int k = 0; k < 8; ++k)
                    info.other_data[s][k] = k < static_cast<int>(c.words) ? c.data[k] : 0u;
            }
        }
    }
    return info;
}

void print_blend_info(const BlendInfo &info) {
    std::fprintf(stderr,
                 "[blend] changed %llu: affine %llu, float-data %llu, other %llu | max angle %.2f deg, max translation %.3f\n",
                 (unsigned long long)info.total, (unsigned long long)info.affine,
                 (unsigned long long)info.float_data, (unsigned long long)info.other,
                 info.max_angle_deg, info.max_translation);
    for (int s = 0; s < info.affine_samples; ++s)
        std::fprintf(stderr, "[blend-affine] addr %03X words %u\n", info.affine_addr[s], info.affine_words[s]);
    for (int s = 0; s < info.fmt_samples; ++s)
        std::fprintf(stderr, "[blend-fmt] addr %03X words %u vn %u vl %u usn %u masked %u\n",
                     info.fmt_addr[s], info.fmt_words[s], info.fmt_vn[s], info.fmt_vl[s],
                     info.fmt_usn[s], info.fmt_masked[s]);
    for (int s = 0; s < info.float_samples; ++s)
        std::fprintf(stderr, "[blend-float] addr %03X words %u src %08X v0 %08X\n",
                     info.float_addr[s], info.float_words[s], info.float_src[s], info.float_v0[s]);
    for (int s = 0; s < info.other_samples; ++s) {
        std::fprintf(stderr, "[blend-other] addr %03X words %u:", info.other_addr[s], info.other_words[s]);
        for (int k = 0; k < 8; ++k) std::fprintf(stderr, " %08X", info.other_data[s][k]);
        std::fputc('\n', stderr);
    }
}

void set_source_tag(std::uint32_t tag) { g_src_tag = tag; }

const VifRec *vif_recent(int &n) {
    static VifRec out[64];
    n = static_cast<int>(g_vif_rec_n < 64 ? g_vif_rec_n : 64);
    for (int i = 0; i < n; ++i)
        out[i] = g_vif_rec[(g_vif_rec_n - n + static_cast<unsigned>(i)) & 63u];
    return out;
}
void geom_seq_clear() { g_geom_seq.clear(); }
const std::vector<GeomUploads> &geom_seq() { return g_geom_seq; }

void unpack_set_geom_halfstep(bool on) { g_geom_halfstep = on; }
void unpack_set_geom_gate_tick(bool on) { g_geom_gate_tick = on; }
bool unpack_geom_gate_enabled() { static const bool on = std::getenv("PS2_GEOM_GATE") != nullptr; return on; }
void unpack_track(bool on) {
    g_unpack_track = on;
    if (!on) g_unpack_blocks.clear();
}
void unpack_clear() {
    // Generic porting diagnostic: PS2_VIF_DUMP=frame,path writes the full list
    // of VIF1 UNPACK blocks of that frame (address, size, source/object, layout
    // and first words) so the upload map can be identified without game code.
    static const char *const vd = std::getenv("PS2_VIF_DUMP");
    if (vd) {
        static bool init = false, done = false;
        static unsigned long long want = 0;
        static char path[200] = {};
        if (!init) {
            init = true;
            unsigned long long f = 0;
            if (std::sscanf(vd, "%llu,%199s", &f, path) == 2) want = f;
            else path[0] = 0;
        }
        if (!done && path[0] && ps2::frame_count() == want) {
            done = true;
            if (std::FILE *f = std::fopen(path, "w")) {
                std::fprintf(f, "addr,words,obj,src,cmd,vn,vl,masked,usn,w0,w1,w2,w3\n");
                for (const auto &b : g_unpack_blocks) {
                    std::fprintf(f, "%03X,%u,%08X,%08X,%08X,%u,%u,%d,%d",
                                 b.addr, b.words, b.obj, b.src, b.cmd,
                                 b.vn, b.vl, b.masked ? 1 : 0, b.usn ? 1 : 0);
                    for (int k = 0; k < 4 && k < static_cast<int>(b.words); ++k)
                        std::fprintf(f, ",%08X", b.data[k]);
                    std::fputc('\n', f);
                }
                std::fclose(f);
            }
            std::fprintf(stderr, "[vifdump] frame %llu -> %s\n",
                         static_cast<unsigned long long>(ps2::frame_count()), path);
        }
    }
    if (g_unpack_track) { g_unpack_prev.swap(g_unpack_blocks); g_unpack_blocks.clear(); }
    else g_unpack_blocks.clear();
}
const std::vector<UnpackBlock> &unpack_tick() { return g_unpack_blocks; }
void unpack_substitute(const std::vector<UnpackBlock> *cur,
                       const std::vector<UnpackBlock> *prev, float alpha,
                       const std::vector<int> *match) {
    if (!g_sub_limits_init) {
        g_sub_limits_init = true;
        if (const char *m = std::getenv("PS2_INTERP_MODE"))
            g_sub_interp = std::strcmp(m, "interp") == 0;
        g_sub_nn = std::getenv("PS2_INTERP_NN") != nullptr;
        if (const char *a = std::getenv("PS2_INTERP_MAX_ANGLE")) g_sub_max_angle = std::atof(a);
        if (const char *t = std::getenv("PS2_INTERP_MAX_TRANS")) g_sub_max_trans = std::atof(t);
    }
    g_sub_cur = cur;
    g_sub_prev = prev;
    g_sub_match = match;
    g_sub_alpha = alpha;
    g_sub_pos = 0;
    g_sub_calls = g_sub_applied = g_sub_mismatch = 0;
}
void unpack_substitute_end() {
    g_sub_cur = nullptr;
    g_sub_prev = nullptr;
    g_sub_match = nullptr;
}
std::uint64_t unpack_substitute_stats(std::uint64_t *mismatch) {
    if (mismatch) *mismatch = g_sub_mismatch;
    return g_sub_calls;
}

namespace {

struct Unit {
    std::uint32_t stat = 0, err = 0, mark = 0, cycle = 0, mode = 0, num = 0, mask = 0, code = 0;
    std::uint32_t itops = 0, base = 0, ofst = 0, tops = 0, itop = 0, top = 0;
    std::uint32_t row[4] = {}, col[4] = {};
    bool dbf = false, stalled = false;
    std::vector<std::uint32_t> pending;
};

Unit g_units[2];
Unit g_vu_side;
std::uint64_t g_commands[2][128];
std::uint8_t g_dry_run[16384];

bool on_vu_thread() { return gs::queue::role() == gs::queue::Role::Vu; }
bool shadow(int unit) { return unit == 1 && gs::queue::vu_active() && !on_vu_thread(); }
Unit &state(int unit) { return unit == 1 && on_vu_thread() ? g_vu_side : g_units[unit]; }

std::uint8_t *vu_data(int unit) { return unit ? g_vu1_mem : g_vu0_mem; }
std::uint32_t vu_qwords(int unit) { return unit ? 1024u : 256u; }

std::uint32_t element_bits(std::uint32_t vl) {
    switch (vl) {
    case 0: return 32;
    case 1: return 16;
    case 2: return 8;
    default: return 16;
    }
}

std::uint32_t unpack_words(std::uint32_t cmd, const Unit &u, std::uint32_t num) {
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const std::uint32_t cl = u.cycle & 0xFFu, wl = (u.cycle >> 8) & 0xFFu;
    std::uint32_t data = num;
    if (wl > cl && wl) data = (num / wl) * cl + std::min(num % wl, cl);
    const std::uint32_t bits = (vn == 3 && vl == 3) ? 16u : (vn + 1) * element_bits(vl);
    return (data * bits + 31) / 32;
}

void run_vu(int unit, std::uint32_t address) {
    Unit &u = state(unit);
    if (unit == 1) {
        u.top = u.tops;
        u.itop = u.itops;
        u.dbf = !u.dbf;
        u.tops = u.base + (u.dbf ? u.ofst : 0);
        if (shadow(unit)) return;
        vu::set_tops(u.top, u.itop);
    } else {
        u.itop = u.itops;
        vu::set_tops(0, u.itop);
    }
    vu::run(unit, address);
}

template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
void unpack_fast(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num) {
    // V4-32 with no row skip and no wraparound is a plain 16-byte-element
    // copy: this is what the game uses for most vertex streams. Copying the
    // whole block at once avoids the per-element unpack/store loop.
    if constexpr (Bits == 32 && Components == 4) {
        const std::uint32_t at = addr & mask;
        if (skip == 0 && num && at + num <= mask + 1) {
            std::memcpy(mem + static_cast<std::size_t>(at) * 16, bytes, static_cast<std::size_t>(num) * 16);
            return;
        }
    }
    std::uint32_t cycle = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        std::uint32_t value[4];
        for (std::uint32_t j = 0; j < Components; ++j) {
            const std::size_t at = static_cast<std::size_t>(n) * Components + j;
            if constexpr (Bits == 32) {
                std::memcpy(&value[j], bytes + at * 4, 4);
            } else if constexpr (Bits == 16) {
                std::uint16_t h;
                std::memcpy(&h, bytes + at * 2, 2);
                value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
            } else {
                value[j] = Usn ? bytes[at] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(bytes[at])));
            }
        }
        if constexpr (Components == 1) {
            value[1] = value[2] = value[3] = value[0];
        } else if constexpr (Components == 2) {
            value[2] = value[0];
            value[3] = value[1];
        } else if constexpr (Components == 3) {
            value[3] = 0;
        }
        std::memcpy(mem + (addr & mask) * 16, value, 16);
        ++addr;
        if (++cycle >= wl) {
            addr += skip;
            cycle = 0;
        }
    }
}

using FastUnpack = void (*)(std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t *, std::uint32_t);

template <std::uint32_t Bits>
constexpr FastUnpack fast_pair(std::uint32_t components, bool usn) {
    switch (components) {
    case 1: return usn ? unpack_fast<Bits, 1, true> : unpack_fast<Bits, 1, false>;
    case 2: return usn ? unpack_fast<Bits, 2, true> : unpack_fast<Bits, 2, false>;
    case 3: return usn ? unpack_fast<Bits, 3, true> : unpack_fast<Bits, 3, false>;
    default: return usn ? unpack_fast<Bits, 4, true> : unpack_fast<Bits, 4, false>;
    }
}

constexpr FastUnpack kFastUnpack[4][4][2] = {
    {{fast_pair<32>(1, false), fast_pair<32>(1, true)}, {fast_pair<32>(2, false), fast_pair<32>(2, true)}, {fast_pair<32>(3, false), fast_pair<32>(3, true)}, {fast_pair<32>(4, false), fast_pair<32>(4, true)}},
    {{fast_pair<16>(1, false), fast_pair<16>(1, true)}, {fast_pair<16>(2, false), fast_pair<16>(2, true)}, {fast_pair<16>(3, false), fast_pair<16>(3, true)}, {fast_pair<16>(4, false), fast_pair<16>(4, true)}},
    {{fast_pair<8>(1, false), fast_pair<8>(1, true)}, {fast_pair<8>(2, false), fast_pair<8>(2, true)}, {fast_pair<8>(3, false), fast_pair<8>(3, true)}, {fast_pair<8>(4, false), fast_pair<8>(4, true)}},
    {{fast_pair<16>(1, false), fast_pair<16>(1, true)}, {fast_pair<16>(2, false), fast_pair<16>(2, true)}, {fast_pair<16>(3, false), fast_pair<16>(3, true)}, {fast_pair<16>(4, false), fast_pair<16>(4, true)}},
};

void unpack(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    Unit &u = state(unit);
    const bool dry = shadow(unit);
    if (dry && u.mode != 2) {
        u.num = 0;
        return;
    }
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const std::uint32_t words = unpack_words(cmd, u, (cmd >> 16) & 0xFFu ? (cmd >> 16) & 0xFFu : 256u);
    if (unit == 1 && !dry) vu::note_vif_words(words, cmd);
    const bool masked = (cmd >> 28) & 1u;
    const bool usn = (cmd >> 14) & 1u;
    std::uint32_t num = (cmd >> 16) & 0xFFu;
    if (!num) num = 256;
    std::uint32_t addr = cmd & 0x3FFu;
    if (unit == 1 && ((cmd >> 15) & 1u)) addr += u.tops;
    if (unit == 1) {
        g_vif_rec[g_vif_rec_n & 63u] = VifRec{addr, words, g_src_tag, cmd};
        ++g_vif_rec_n;
    }
    const std::uint32_t cl = u.cycle & 0xFFu, wl = (u.cycle >> 8) & 0xFFu;
    const std::uint32_t components = vn + 1;
    {
        static const char *const be = std::getenv("PS2_VU_BATCH_LOG");
        static const unsigned long long bat = be ? std::strtoull(be, nullptr, 0) : ~0ull;
        if (be && ps2::frame_count() == bat) {
            static std::uint64_t shown = 0;
            if (shown < 400) {
                ++shown;
                std::fprintf(stderr, "[vifctx] cmd %08X words %u vn %u vl %u M %u USN %u masked %u num %u addr %03X CL %u WL %u mode %u mask %08X row %08X %08X %08X %08X col %08X %08X %08X %08X\n",
                             cmd, words, vn, vl, (cmd >> 15) & 1u, usn, masked, num, addr, cl, wl, u.mode,
                             u.mask, u.row[0], u.row[1], u.row[2], u.row[3], u.col[0], u.col[1], u.col[2], u.col[3]);
            }
        }
    }
    {
        // Diagnostic: log UNPACK destinations/sizes for one frame, to map which
        // VU1 region receives what (e.g. the 20-bone palette).
        static const char *const ul = std::getenv("PS2_VIF_UNPACK_LOG");
        static const unsigned long long uf = ul ? std::strtoull(ul, nullptr, 0) : ~0ull;
        if (unit == 1 && ps2::frame_count() == uf) {
            static int shown = 0;
            if (shown++ < 30000)
                std::fprintf(stderr, "[unpack] dest %03X d %03X num %u words %u vn %u vl %u cmd %08X src %08X obj %08X\n",
                             addr, (addr + u.ofst) & (vu_qwords(1) - 1), num, words, vn, vl, cmd, g_src_tag, object_for_addr(g_src_tag));
        }
    }
    {
        static const char *const md = std::getenv("PS2_VIF_MAT");
        static const unsigned long long mf = md ? std::strtoull(md, nullptr, 0) : ~0ull;
        if (md && unit == 1 && ps2::frame_count() >= mf && ps2::frame_count() <= mf + 4 &&
            addr < 0x400 && words >= 8) {
            static int shown = 0; static unsigned long long lastf = ~0ull;
            if (ps2::frame_count() != lastf) { lastf = ps2::frame_count(); shown = 0; }
            if (shown++ < 20000) {
                std::fprintf(stderr, "[vmat] f%llu addr %03X num %u words %u vn %u vl %u src %08X obj %08X:",
                             (unsigned long long)ps2::frame_count(), addr, num, words, vn, vl, g_src_tag,
                             object_for_addr(g_src_tag));
                const std::uint32_t *w = data;
                for (unsigned k = 0; k < words && k < 24; ++k) std::fprintf(stderr, " %08X", w[k]);
                std::fputc('\n', stderr);
            }
        }
    }
    if (unit == 1 && !dry) {
        if (g_sub_cur && g_sub_prev && g_sub_pos < g_sub_cur->size() &&
            g_sub_pos < g_sub_prev->size()) {
            const UnpackBlock &cur = (*g_sub_cur)[g_sub_pos];
            const int mi = (g_sub_match && g_sub_pos < g_sub_match->size()) ? (*g_sub_match)[g_sub_pos]
                                       : (!g_sub_match && g_sub_pos < g_sub_prev->size() ? static_cast<int>(g_sub_pos) : -1);
            const bool have_prev = mi >= 0 && mi < static_cast<int>(g_sub_prev->size());
            static const UnpackBlock kEmpty{};
            const UnpackBlock &prev = have_prev ? (*g_sub_prev)[static_cast<std::size_t>(mi)] : kEmpty;
            ++g_sub_pos;
            ++g_sub_calls;
            const std::uint32_t dest = (addr + u.ofst) & (vu_qwords(1) - 1);
            const bool match = cur.addr == dest && cur.words == words && prev.words == words;
            if (!match) ++g_sub_mismatch;
            if (match && cur.data.size() == words && prev.data.size() == words && words >= 8) {
                bool same = true;
                for (std::size_t i = 0; i < words && same; ++i)
                    if (cur.data[i] != prev.data[i]) same = false;
                if (!same) {
                    // Per-block guards: matrices with a large per-tick delta or a
                    // discontinuity (camera cut, clip change) must not blend.
                    const int cls = classify_block(cur);
                    const bool has_matrix = cls == 0;
                    // Default: only recognised affine-matrix uploads are blended.
                    // Packed/fixed-point vertex data and flags keep the current
                    // tick's value.
                    static const bool blend_floats = std::getenv("PS2_INTERP_BLEND_FLOATS") != nullptr;
                    static const bool blend_all = std::getenv("PS2_INTERP_BLEND_ALL") != nullptr;
                    static const bool blend_fixed = std::getenv("PS2_INTERP_BLEND_FIXED") != nullptr;
                    // V4-32 uploads whose words are not all plausible floats are
                    // 16.16 fixed-point vertices (the transformed geometry).
                    const bool fixed16 = cls == 2 && cur.vn == 3 && cur.vl == 0 && (words % 4) == 0;
                    const bool v316 = cur.vn == 2 && cur.vl == 1 && (words % 3) == 0;
                    if (v316 && !fixed16) {
                        // Chunk-level identity: the upload order is not stable
                        // (visibility culling), so match this block against the
                        // previous tick's V3-16 blocks by a positional signature
                        // (mean of the first vertices) instead of by index.
                        const UnpackBlock *bestp = nullptr;
                        {
                            // Robust signature: centroid of all 16-bit components.
                            auto centroid = [](const std::uint32_t *d, std::uint32_t nw, double out[3]) {
                                double sum[3] = {0, 0, 0};
                                int cnt = 0;
                                std::uint32_t idx = 0;
                                for (std::uint32_t w = 0; w < nw; ++w) {
                                    for (int half = 0; half < 2; ++half) {
                                        const std::int32_t v = static_cast<std::int16_t>((d[w] >> (half * 16)) & 0xFFFFu);
                                        sum[idx % 3] += v;
                                        if (idx % 3 == 2) ++cnt;
                                        ++idx;
                                    }
                                }
                                for (int i = 0; i < 3; ++i) out[i] = cnt ? sum[i] / cnt : 0.0;
                            };
                            double sig[3], dummy[3];
                            centroid(cur.data.data(), words, sig);
                            (void)dummy;
                            if (g_sub_prev) {
                                double bestd = 1e30;
                                for (const auto &p : *g_sub_prev) {
                                    if (p.vn != 2 || p.vl != 1 || p.words != words) continue;
                                    double ps[3];
                                    centroid(p.data.data(), p.words, ps);
                                    const double dx = sig[0] - ps[0], dy = sig[1] - ps[1], dz = sig[2] - ps[2];
                                    const double d = dx * dx + dy * dy + dz * dz;
                                    if (d < bestd) { bestd = d; bestp = &p; }
                                }
                            }
                        }
                        const UnpackBlock &ref = bestp ? *bestp : prev;
                        // V3-16: three signed 16-bit components per element, packed
                        // two per 32-bit word. Blend each half separately.
                        g_sub_buf.resize(words);
                        for (std::size_t w = 0; w < words; ++w) {
                            const std::uint32_t a = cur.data[w], b = prev.data[w];
                            std::uint32_t out = 0;
                            for (int half = 0; half < 2; ++half) {
                                const std::int32_t av = static_cast<std::int16_t>((a >> (half * 16)) & 0xFFFFu);
                                const std::uint32_t rw = (ref.data.size() == words) ? ref.data[w] : b;
                                const std::int32_t bv = static_cast<std::int16_t>((rw >> (half * 16)) & 0xFFFFu);
                                std::int32_t v = (g_sub_interp ? bv : av) +
                                                 static_cast<std::int32_t>(g_sub_alpha * (av - bv));
                                if (v > 32767) v = 32767;
                                if (v < -32768) v = -32768;
                                out |= (static_cast<std::uint32_t>(v) & 0xFFFFu) << (half * 16);
                            }
                            g_sub_buf[w] = out;
                        }
                        data = g_sub_buf.data();
                        ++g_sub_applied;
                    } else if (fixed16 && g_sub_nn) {
                        // The upload is a packet scratch rebuilt every tick; the
                        // vertex order can shift by a few entries. Find the offset
                        // that aligns the two packets (median distance) and blend
                        // only the vertices whose match is close.
                        const std::size_t nv = words / 4;
                        const std::size_t pv = prev.words / 4;
                        auto dpos = [](const std::uint32_t *a, const std::uint32_t *b) {
                            const double dx = static_cast<std::int32_t>(a[0]) / 65536.0 - static_cast<std::int32_t>(b[0]) / 65536.0;
                            const double dy = static_cast<std::int32_t>(a[1]) / 65536.0 - static_cast<std::int32_t>(b[1]) / 65536.0;
                            const double dz = static_cast<std::int32_t>(a[2]) / 65536.0 - static_cast<std::int32_t>(b[2]) / 65536.0;
                            return std::sqrt(dx * dx + dy * dy + dz * dz);
                        };
                        static std::vector<double> dists;
                        int best_off = 0;
                        double best_med = 1e30;
                        const int kMaxOff = 8;
                        for (int off = -kMaxOff; off <= kMaxOff; ++off) {
                            dists.clear();
                            for (std::size_t v = 0; v < nv; ++v) {
                                const long u = static_cast<long>(v) + off;
                                if (u < 0 || u >= static_cast<long>(pv)) continue;
                                dists.push_back(dpos(&cur.data[v * 4], &prev.data[static_cast<std::size_t>(u) * 4]));
                            }
                            if (dists.size() * 2 < nv) continue;
                            std::sort(dists.begin(), dists.end());
                            const double med = dists[dists.size() / 2];
                            if (med < best_med) { best_med = med; best_off = off; }
                        }
                        // Reject blocks whose alignment is not convincing: they
                        // are a different geometry, not the same one moved.
                        const bool block_ok = best_med <= 200.0;
                        g_sub_buf.resize(words);
                        std::size_t blended = 0;
                        for (std::size_t v = 0; v < nv; ++v) {
                            const long u = static_cast<long>(v) + best_off;
                            const std::uint32_t *c = &cur.data[v * 4];
                            std::uint32_t out[4] = {c[0], c[1], c[2], c[3]};
                            if (block_ok && u >= 0 && u < static_cast<long>(pv)) {
                                const std::uint32_t *p = &prev.data[static_cast<std::size_t>(u) * 4];
                                // per-vertex guard: only blend when the match is close
                                if (dpos(c, p) <= 2000.0) {
                                    for (int k = 0; k < 4; ++k) {
                                        const std::uint32_t a = c[k], b = p[k];
                                        if (a == b) { out[k] = a; continue; }
                                        float fa, fb;
                                        std::memcpy(&fa, &a, 4);
                                        std::memcpy(&fb, &b, 4);
                                        if (k == 3) {
                                            if (!std::isfinite(fa) || !std::isfinite(fb) ||
                                                std::fabs(fa) > 1e6f || std::fabs(fb) > 1e6f) continue;
                                            const double val = (g_sub_interp ? fb : fa) + g_sub_alpha * (double(fa) - fb);
                                            const float fv = static_cast<float>(val);
                                            std::memcpy(&out[k], &fv, 4);
                                        } else {
                                            const double ai = static_cast<std::int32_t>(a);
                                            const double bi = static_cast<std::int32_t>(b);
                                            double val = (g_sub_interp ? bi : ai) + g_sub_alpha * (ai - bi);
                                            if (val > 2147483647.0) val = 2147483647.0;
                                            if (val < -2147483648.0) val = -2147483648.0;
                                            const std::int32_t iv = static_cast<std::int32_t>(val);
                                            const std::uint32_t uv = static_cast<std::uint32_t>(iv);
                                            std::memcpy(&out[k], &uv, 4);
                                        }
                                    }
                                    ++blended;
                                }
                            }
                            std::memcpy(&g_sub_buf[v * 4], out, 16);
                        }
                        data = g_sub_buf.data();
                        ++g_sub_applied;
                        static std::uint64_t nn_blocks = 0, nn_ok = 0, nn_verts = 0, nn_b = 0;
                        ++nn_blocks; nn_verts += nv; if (block_ok) { ++nn_ok; nn_b += blended; }
                        static const bool nn_stats = std::getenv("PS2_INTERP_NN_STATS") != nullptr;
                        if (nn_stats && (nn_blocks % 500) == 0)
                            std::fprintf(stderr, "[nn] blocks %llu ok %llu (%.1f%%), vertices %.1f%% blended\n",
                                         (unsigned long long)nn_blocks, (unsigned long long)nn_ok,
                                         100.0 * nn_ok / nn_blocks,
                                         nn_verts ? 100.0 * nn_b / nn_verts : 0.0);
                    } else {
                    bool skip = blend_all ? false
                                          : !(has_matrix || (blend_floats && cls == 1) ||
                                              (blend_fixed && fixed16));
                    double block_angle = 0.0, block_trans = 0.0;
                    if (has_matrix) {
                        for (std::size_t k = 0; k + 16 <= words; k += 16) {
                            const double a = matrix_angle(&cur.data[k], &prev.data[k]);
                            const double t = matrix_translation(&cur.data[k], &prev.data[k]);
                            if (a > block_angle) block_angle = a;
                            if (t > block_trans) block_trans = t;
                        }
                        if (g_sub_safe && (block_angle > g_sub_max_angle || block_trans > g_sub_max_trans))
                            skip = true;
                    }
                    g_sub_buf.resize(words);
                    for (std::size_t i = 0; i < words; ++i) {
                        const std::uint32_t a = cur.data[i], b = prev.data[i];
                        if (a == b || skip) { g_sub_buf[i] = a; continue; }
                        float fa, fb;
                        std::memcpy(&fa, &a, 4);
                        std::memcpy(&fb, &b, 4);
                        if (fixed16) {
                            // 16.16 fixed point: blend in integer space so the
                            // result is an exact fixed-point value (no float
                            // reinterpretation).
                            const std::int64_t ai = static_cast<std::int32_t>(a);
                            const std::int64_t bi = static_cast<std::int32_t>(b);
                            const double base = g_sub_interp ? static_cast<double>(bi) : static_cast<double>(ai);
                            double v = base + g_sub_alpha * (static_cast<double>(ai) - static_cast<double>(bi));
                            if (v > 2147483647.0) v = 2147483647.0;
                            if (v < -2147483648.0) v = -2147483648.0;
                            const std::int32_t iv = static_cast<std::int32_t>(v);
                            const std::uint32_t uv = static_cast<std::uint32_t>(iv);
                            std::memcpy(&g_sub_buf[i], &uv, 4);
                        } else if (std::isfinite(fa) && std::isfinite(fb) &&
                            std::fabs(fa) <= 1e6f && std::fabs(fb) <= 1e6f) {
                            // interp: previous + a*(cur-prev)   (one tick late)
                            // extrap: current  + a*(cur-prev)   (predictive)
                            double v;
                            if (g_sub_interp) v = static_cast<double>(fb) + g_sub_alpha * (static_cast<double>(fa) - fb);
                            else v = static_cast<double>(fa) + g_sub_alpha * (static_cast<double>(fa) - fb);
                            const float fv = static_cast<float>(v);
                            std::memcpy(&g_sub_buf[i], &fv, 4);
                        } else {
                            g_sub_buf[i] = a;
                        }
                    }
                    // Rotation safety: re-orthonormalise blended matrix blocks.
                    if (g_sub_safe && has_matrix && !skip) {
                        for (std::size_t k = 0; k + 16 <= words; k += 16)
                            orthonormalise(&g_sub_buf[k]);
                    }
                    data = g_sub_buf.data();
                    ++g_sub_applied;
                    }
                }
            }
        } else if (g_unpack_track) {
            if (g_geom_gate_tick && unit == 1 && words >= 64 && (words % 4) == 0) {
                const std::uint32_t d = (addr + u.ofst) & (vu_qwords(1) - 1);
                for (const auto &p : g_unpack_prev) {
                    if (p.addr != d || p.words != words || p.data.size() != words) continue;
                    data = p.data.data();
                    break;
                }
            }
            if (g_geom_halfstep && unit == 1 && words >= 64 && (words % 4) == 0) {
                const std::uint32_t d = (addr + u.ofst) & (vu_qwords(1) - 1);
                for (const auto &p : g_unpack_prev) {
                    if (p.addr != d || p.words != words || p.data.size() != words) continue;
                    g_sub_buf.resize(words);
                    for (std::size_t k = 0; k < words; ++k) {
                        const std::int32_t a = static_cast<std::int32_t>(data[k]);
                        const std::int32_t b = static_cast<std::int32_t>(p.data[k]);
                        const std::int32_t v = a + (a - b) / 2;
                        g_sub_buf[k] = static_cast<std::uint32_t>(v);
                    }
                    data = g_sub_buf.data();
                    break;
                }
            }
            static const char *const bt = std::getenv("PS2_BLOCK_TRACE");
            if (bt) {
                // PS2_BLOCK_TRACE=addr,path : per-tick dump of one upload, for
                // classifying which words carry positions and which are control.
                static bool init = false;
                static std::uint32_t want = 0;
                static std::FILE *fp = nullptr;
                static int lines = 0;
                const std::uint32_t d = (addr + u.ofst) & (vu_qwords(1) - 1);
                if (!init) {
                    init = true;
                    unsigned a = 0; char path[200] = {};
                    if (std::sscanf(bt, "%x,%199s", &a, path) == 2) {
                        want = a;
                        fp = std::fopen(path, "w");
                        if (fp) std::fprintf(fp, "frame,words,data\n");
                    }
                }
                if (fp && d == want && lines < 400) {
                    ++lines;
                    std::fprintf(fp, "%llu,%u,%08X,%08X,", (unsigned long long)ps2::frame_count(), words,
                                 g_src_tag, object_for_addr(g_src_tag));
                    for (std::uint32_t k = 0; k < words; ++k) std::fprintf(fp, k ? " %08X" : "%08X", data[k]);
                    std::fputc('\n', fp);
                    std::fflush(fp);
                }
            }
            static const char *const bp = std::getenv("PS2_BLOCK_PRINT");
            if (bp) {
                const std::uint32_t want = static_cast<std::uint32_t>(std::strtoul(bp, nullptr, 16));
                static const std::uint32_t dest_now = 0; (void)dest_now;
                const std::uint32_t d = (addr + u.ofst) & (vu_qwords(1) - 1);
                static int shown = 0;
                if (d == want && shown < 2 && words >= 16) {
                    ++shown;
                    std::fprintf(stderr, "[block] addr %03X words %u vn %u vl %u usn %u masked %u cmd %08X\n",
                                 d, words, vn, vl, usn, masked, cmd);
                    for (std::uint32_t k = 0; k + 4 <= words; k += 4) {
                        const std::uint32_t *w = data + k;
                        const auto f1616 = [](std::uint32_t v) {
                            return static_cast<double>(static_cast<std::int32_t>(v)) / 65536.0; };
                        std::fprintf(stderr, "  [%02u] %08X %08X %08X %08X | %11.4f %11.4f %11.4f | rgba %02X %02X %02X %02X\n",
                                     k / 4, w[0], w[1], w[2], w[3], f1616(w[0]), f1616(w[1]), f1616(w[2]),
                                     (w[3] >> 24) & 0xFF, (w[3] >> 16) & 0xFF, (w[3] >> 8) & 0xFF, w[3] & 0xFF);
                    }
                }
            }
            if (num == 24) {
                GeomUploads gu{};
                gu.addr = (addr + u.ofst) & (vu_qwords(1) - 1);
                gu.words = words;
                gu.vn = vn;
                gu.vl = vl;
                gu.first = 0;
                gu.src = g_src_tag;
                if (const std::uint32_t *dp = data) gu.first = dp[0];
                g_geom_seq.push_back(gu);
            }
            UnpackBlock b;
            b.addr = (addr + u.ofst) & (vu_qwords(1) - 1);
            b.src = g_src_tag;
            b.obj = object_for_addr(g_src_tag);
            b.words = words;
            b.cmd = cmd;
            b.vn = static_cast<std::uint8_t>(vn);
            b.vl = static_cast<std::uint8_t>(vl);
            b.usn = usn;
            b.masked = masked;
            b.data.assign(data, data + words);
            g_unpack_blocks.push_back(std::move(b));
        }
    }
    {
        // PS2_PAL_DUMP=frame : dump every large VU1 UNPACK (the palette
        // uploads) so it can be matched against the VU1 data memory.
        static const char *const pd = std::getenv("PS2_PAL_DUMP");
        static const unsigned long long pf = pd ? std::strtoull(pd, nullptr, 0) : ~0ull;
        if (unit == 1 && pd && !dry && ps2::frame_count() == pf && words >= 64) {
            static int seq = 0;
            const std::string path = ps2::debug::pathf("pal_%llu_%d_%03X_%03X.bin",
                                                       (unsigned long long)ps2::frame_count(), seq++, addr, u.ofst);
            if (std::FILE *fp = std::fopen(path.c_str(), "wb")) {
                std::fwrite(data, 4, words, fp);
                std::fclose(fp);
            }
            std::fprintf(stderr, "[pal] frame %llu addr %03X ofst %03X words %u num %u vn %u vl %u\n",
                         (unsigned long long)ps2::frame_count(), addr, u.ofst, words, num, vn, vl);
        }
    }
    static const bool capture_w = std::getenv("PS2_VU_BATCH_LOG") || std::getenv("PS2_TRI_SEQ");
    const std::uint32_t bits = element_bits(vl);
    std::size_t bit_pos = 0;
    auto read_element = [&]() -> std::uint32_t {
        const std::size_t word = bit_pos / 32, shift = bit_pos % 32;
        std::uint32_t raw = data[word] >> shift;
        if (bits < 32) raw &= (1u << bits) - 1u;
        bit_pos += bits;
        if (bits == 16) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(raw)));
        if (bits == 8) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw)));
        return raw;
    };
    std::uint32_t cycle = 0;
    std::uint8_t *mem = dry ? g_dry_run : vu_data(unit);
    const std::uint32_t wrap = vu_qwords(unit);
    if (!capture_w && unit == 1) {
        // capture hook below only matters when the diagnostic is on
    }
    static const bool slow = std::getenv("PS2_VIF_SLOW") != nullptr;
    if (!slow && !masked && u.mode == 0 && !(wl > cl) && !(vn == 3 && vl == 3) && !(capture_w && unit == 1 && vn == 3)) {
        kFastUnpack[vl][vn][usn ? 1 : 0](mem, wrap - 1, addr, wl, cl - wl, reinterpret_cast<const std::uint8_t *>(data), num);
        u.num = 0;
        return;
    }
    for (std::uint32_t n = 0; n < num; ++n) {
        const bool fill = wl > cl && cycle >= cl;
        std::uint32_t value[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) {
                const std::uint32_t c = read_element() & 0xFFFFu;
                value[0] = (c & 0x1Fu) << 3;
                value[1] = ((c >> 5) & 0x1Fu) << 3;
                value[2] = ((c >> 10) & 0x1Fu) << 3;
                value[3] = ((c >> 15) & 1u) << 7;
            } else {
                for (std::uint32_t j = 0; j < components; ++j) value[j] = read_element();
                if (components == 1) value[1] = value[2] = value[3] = value[0];
                else if (components == 2) { value[2] = value[0]; value[3] = value[1]; }
                if (capture_w && unit == 1 && vn == 3) vu::note_vif_w(addr, ((value[3] >> 15) & 1u) != 0u);
            }
        }
        // wrap is always a power of two (1024 for VU1, 256 for VU0): the
        // modulo compiled to a hardware divide on every unpacked element.
        std::uint8_t *q = mem + (addr & (wrap - 1)) * 16;
        const std::uint32_t mrow = std::min<std::uint32_t>(cycle, 3u);
        for (std::uint32_t j = 0; j < 4; ++j) {
            std::uint32_t m = masked ? (u.mask >> ((mrow * 4 + j) * 2)) & 3u : 0u;
            if (fill && m == 0) m = 1;
            std::uint32_t out;
            if (m == 3) continue;
            if (m == 1) out = u.row[j];
            else if (m == 2) out = u.col[mrow];
            else if (u.mode == 1) out = value[j] + u.row[j];
            else if (u.mode == 2) { out = value[j] + u.row[j]; u.row[j] = out; }
            else out = value[j];
            std::memcpy(q + j * 4, &out, 4);
        }
        ++addr;
        ++cycle;
        if (cl >= wl) {
            if (cycle >= wl) {
                addr += cl - wl;
                cycle = 0;
            }
        } else if (cycle >= wl) {
            cycle = 0;
        }
    }
    u.num = 0;
}

std::uint32_t data_words(int unit, std::uint32_t cmd) {
    const Unit &u = state(unit);
    const std::uint32_t op = (cmd >> 24) & 0x7Fu;
    const std::uint32_t num = (cmd >> 16) & 0xFFu;
    switch (op) {
    case 0x20: return 1;
    case 0x30: case 0x31: return 4;
    case 0x4A: return (num ? num : 256u) * 2u;
    case 0x50: case 0x51: return ((cmd & 0xFFFFu) ? (cmd & 0xFFFFu) : 0x10000u) * 4u;
    default:
        if ((op & 0x60u) == 0x60u) return unpack_words(cmd, u, num ? num : 256u);
        return 0;
    }
}

void execute(int unit, std::uint32_t cmd, const std::uint32_t *data) {
    Unit &u = state(unit);
    const std::uint32_t op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
    u.code = cmd;
    if (!on_vu_thread()) ++g_commands[unit][op];
    switch (op) {
    case 0x00: break;
    case 0x01: u.cycle = imm; break;
    case 0x02: u.ofst = imm & 0x3FFu; u.dbf = false; u.tops = u.base; break;
    case 0x03: u.base = imm & 0x3FFu; break;
    case 0x04: u.itops = imm & 0x3FFu; break;
    case 0x05: u.mode = imm & 3u; break;
    case 0x06: gif::set_path3_masked((imm >> 15) & 1u); break;
    case 0x07: u.mark = imm; break;
    case 0x10: case 0x11: case 0x13: break;
    case 0x14: case 0x15: run_vu(unit, imm * 8u); break;
    case 0x17: run_vu(unit, shadow(unit) ? 0u : vu::tpc(unit)); break;
    case 0x20: u.mask = data[0]; break;
    case 0x30: std::memcpy(u.row, data, 16); break;
    case 0x31: std::memcpy(u.col, data, 16); break;
    case 0x4A: {
        if (shadow(unit)) break;
        std::uint8_t *code = unit ? g_vu1_code : g_vu0_code;
        const std::uint32_t size = unit ? 16384u : 4096u;
        const std::uint32_t count = num ? num : 256u;
        bool changed = false;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t *at = code + ((imm * 8u + i * 8u) & (size - 1));
            if (std::memcmp(at, data + i * 2, 8) == 0) continue;
            std::memcpy(at, data + i * 2, 8);
            changed = true;
        }
        if (changed) vu::code_changed(unit);
        break;
    }
    case 0x50: case 0x51:
        if (shadow(unit)) gif::scan_signals(2, reinterpret_cast<const std::uint8_t *>(data), imm ? imm : 0x10000u);
        else gif::transfer(2, reinterpret_cast<const std::uint8_t *>(data), imm ? imm : 0x10000u);
        break;
    default:
        if ((op & 0x60u) == 0x60u) unpack(unit, cmd, data);
        else std::fprintf(stderr, "[vif%d] unknown command 0x%08X\n", unit, cmd);
        break;
    }
    if ((cmd & 0x80000000u) && !(u.err & 1u)) {
        u.stat |= 0xC00u;
        u.stalled = true;
        if (!on_vu_thread()) hw::intc_raise(4u + static_cast<unsigned>(unit));
    }
}

std::size_t run(int unit, const std::uint32_t *words, std::size_t count) {
    Unit &u = state(unit);
    std::size_t pos = 0;
    while (pos < count && !u.stalled) {
        const std::uint32_t cmd = words[pos];
        const std::size_t start = pos + 1;
        const std::uint32_t need = data_words(unit, cmd);
        if (start + need > count) break;
        execute(unit, cmd, words + start);
        pos = start + need;
    }
    return pos;
}

void process(int unit) {
    Unit &u = state(unit);
    const std::size_t pos = run(unit, u.pending.data(), u.pending.size());
    u.pending.erase(u.pending.begin(), u.pending.begin() + static_cast<std::ptrdiff_t>(pos));
}

}

void reset() {
    for (Unit &u : g_units) u = Unit{};
}

void reset_vu_side() { g_vu_side = Unit{}; }

void stats() {
    for (int u = 0; u < 2; ++u) {
        std::fprintf(stderr, "[vif%d]", u);
        for (int op = 0; op < 128; ++op)
            if (g_commands[u][op]) std::fprintf(stderr, " %02X:%llu", op, static_cast<unsigned long long>(g_commands[u][op]));
        std::fprintf(stderr, "\n");
    }
}

void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc) {
    std::uint32_t src = 0;
    if (data >= g_ram && data < g_ram + kRamSize)
        src = static_cast<std::uint32_t>(data - g_ram);
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1, qwc, src, data, qwc * 16);
    Unit &u = state(unit);
    if (u.pending.empty() && !u.stalled) {
        const auto *words = reinterpret_cast<const std::uint32_t *>(data);
        const std::size_t count = static_cast<std::size_t>(qwc) * 4;
        const std::size_t pos = run(unit, words, count);
        if (pos < count) u.pending.assign(words + pos, words + count);
        return;
    }
    const std::size_t old = u.pending.size();
    u.pending.resize(old + static_cast<std::size_t>(qwc) * 4);
    std::memcpy(u.pending.data() + old, data, static_cast<std::size_t>(qwc) * 16);
    process(unit);
}

bool stalled(int unit) { return state(unit).stalled; }

std::uint32_t read(int unit, std::uint32_t reg) {
    const Unit &u = state(unit);
    switch (reg) {
    case 0x00: return u.stat | (u.dbf ? 0x80u : 0u);
    case 0x20: return u.err;
    case 0x30: return u.mark;
    case 0x40: return u.cycle;
    case 0x50: return u.mode;
    case 0x60: return u.num;
    case 0x70: return u.mask;
    case 0x80: return u.code;
    case 0x90: return u.itops;
    case 0xA0: return u.base;
    case 0xB0: return u.ofst;
    case 0xC0: return u.tops;
    case 0xD0: return u.itop;
    case 0xE0: return u.top;
    default:
        if (reg >= 0x100 && reg < 0x140) return u.row[(reg - 0x100) >> 4];
        if (reg >= 0x140 && reg < 0x180) return u.col[(reg - 0x140) >> 4];
        return 0;
    }
}

void write(int unit, std::uint32_t reg, std::uint32_t value) {
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1Write, reg, value, nullptr, 0);
    Unit &u = state(unit);
    switch (reg) {
    case 0x10:
        if (value & 1u) {
            u = Unit{};
        }
        if (value & 8u) {
            u.stat &= ~0x3F00u;
            if (u.stalled) {
                u.stalled = false;
                process(unit);
                if (!u.stalled && !on_vu_thread()) dmac::resume(unit);
            }
        }
        break;
    case 0x20: u.err = value; break;
    case 0x30: u.mark = value; break;
    default:
        if (reg >= 0x100 && reg < 0x140) u.row[(reg - 0x100) >> 4] = value;
        else if (reg >= 0x140 && reg < 0x180) u.col[(reg - 0x140) >> 4] = value;
        break;
    }
}

}

namespace ps2::vif {

void state(ps2::state::Stream &s) {
    s.tag("vif");
    for (Unit *u : {&g_units[0], &g_units[1], &g_vu_side}) {
        s.pod(u->stat);
        s.pod(u->err);
        s.pod(u->mark);
        s.pod(u->cycle);
        s.pod(u->mode);
        s.pod(u->num);
        s.pod(u->mask);
        s.pod(u->code);
        s.pod(u->itops);
        s.pod(u->base);
        s.pod(u->ofst);
        s.pod(u->tops);
        s.pod(u->itop);
        s.pod(u->top);
        s.pod(u->row);
        s.pod(u->col);
        s.pod(u->dbf);
        s.pod(u->stalled);
        s.vec(u->pending);
    }
}

}
