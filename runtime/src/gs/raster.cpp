#include "raster.hpp"
#include "ps2/system.hpp"
#include "../vu_micro.hpp"
#include "../hw.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps2::gs::raster {

static const char *const g_pixel_env = std::getenv("PS2_PIXEL");
// PS2_PIXEL may list several points separated by ';' or ',' pairs, e.g.
// "203,227;197,286;181,293" (max 8), so one run logs all of them in order.
// PS2_LOG_SEAM=1: record up to 16 pixels where the character body (tbp 15872)
// samples a near-black texel (a texture grid line), and print the final blend
// there. Used to check whether the seam triangles come out black or gray.
bool g_log_seam = std::getenv("PS2_LOG_SEAM") != nullptr;
struct SeamPoint { int x, y; };
SeamPoint g_seam_pts[16];
int g_seam_n = 0;
bool seam_has(int x, int y) {
    for (int i = 0; i < g_seam_n; ++i) if (g_seam_pts[i].x == x && g_seam_pts[i].y == y) return true;
    return false;
}
struct PixPoint { int x, y; };
// PS2_PIXEL="x,y;x,y;..." (up to 512) and/or PS2_PIXEL_FILE=<file> with one
// "x,y" per line. PS2_PIXEL_FRAME=<frame> restricts the log to one frame.
bool pixel_hit(int x, int y) {
    static PixPoint pts[512];
    static int n = -1;
    static const std::uint64_t at = [] {
        const char *f = std::getenv("PS2_PIXEL_FRAME");
        return f ? std::strtoull(f, nullptr, 0) : ~0ull;
    }();
    if (at != ~0ull && ps2::frame_count() != at) return false;
    if (n < 0) {
        n = 0;
        if (g_pixel_env) {
            const char *p = g_pixel_env;
            while (*p && n < 512) {
                int a = 0, b = 0;
                if (std::sscanf(p, "%d,%d", &a, &b) != 2) break;
                pts[n++] = {a, b};
                p = std::strchr(p, ';');
                if (!p) break;
                ++p;
            }
        }
        if (const char *file = std::getenv("PS2_PIXEL_FILE")) {
            if (std::FILE *fp = std::fopen(file, "r")) {
                int a = 0, b = 0;
                while (n < 512 && std::fscanf(fp, "%d,%d", &a, &b) == 2) pts[n++] = {a, b};
                std::fclose(fp);
            }
        }
    }
    for (int i = 0; i < n; ++i)
        if (pts[i].x == x && pts[i].y == y) return true;
    return false;
}
static const bool g_round_sprite = std::getenv("PS2_ROUND_SPRITE") != nullptr;

namespace {

struct Setup {
    bool iip, tme, fge, abe, fst;
    std::uint32_t fbp, fbw, fpsm, fbmsk;
    std::uint32_t zbp, zpsm;
    bool zmsk;
    bool ate, date, datm, zte;
    int atst, afail, ztst;
    std::uint32_t aref;
    int a, b, c, d;
    std::uint32_t fix;
    bool pabe, colclamp, fba;
    std::uint32_t scanmsk;
    int scax0, scax1, scay0, scay1;
    int ofx, ofy;
    std::uint32_t tbp, tbw, tpsm, tw, th, cpsm, csa;
    bool tcc, bilinear;
    int tfx, wms, wmt;
    std::uint32_t minu, maxu, minv, maxv;
    std::uint32_t ta0, ta1;
    bool aem;
    std::uint32_t fogcol;
    const std::uint32_t *clut;
};

struct Attr {
    float r, g, b, a, s, t, q, f;
    double z;
};

int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

std::uint64_t g_px_draw = 0;
// PS2_P044_FRAME=<frame>: per-pixel diagnostics of the untextured self-shadow
// pass (TME=0, ABE, ATE=0, tbp 14272, ZTST=GEQUAL). Writes /tmp/p044_count.ppm
// (how many fragments of that pass were accepted per pixel) and
// /tmp/p044_amax.ppm (max blend alpha seen per pixel). Helps tell "stacked
// layers" (facing/culling problem) from "one fragment with a huge alpha".
std::uint8_t g_p044_count[512 * 512];
std::uint8_t g_p044_amax[512 * 512];
std::uint32_t g_p044_z[512 * 512];
std::uint32_t g_p044_old[512 * 512];
std::uint64_t g_p044_frame = ~0ull;

void p044_write_ppm(const char *path, const std::uint8_t *src) {
    if (std::FILE *f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6\n512 512\n255\n");
        for (int i = 0; i < 512 * 512; ++i) {
            const std::uint8_t v = src[i];
            const std::uint8_t px[3] = {v, v, v};
            std::fwrite(px, 1, 3, f);
        }
        std::fclose(f);
    }
}

void p044_tick(std::uint64_t frame) {
    static const char *const want = std::getenv("PS2_P044_FRAME");
    if (!want) return;
    if (frame == g_p044_frame) return;
    const std::uint64_t target = std::strtoull(want, nullptr, 10);
    if (g_p044_frame == target) {
        p044_write_ppm("/tmp/p044_count.ppm", g_p044_count);
        p044_write_ppm("/tmp/p044_amax.ppm", g_p044_amax);
        std::fprintf(stderr, "[p044] frame %llu dumped -> /tmp/p044_{count,amax}.ppm\n",
                     static_cast<unsigned long long>(target));
        {
            std::uint32_t total = 0, body = 0, bodywin = 0, back = 0, backwin = 0;
            std::uint32_t b1 = 0, b12 = 0, b2 = 0;
            for (int i = 0; i < 512 * 512; ++i) {
                if (!g_p044_count[i]) continue;
                ++total;
                const std::uint32_t z = g_p044_z[i], old = g_p044_old[i];
                if (old > 200000u) {
                    ++body;
                    if (z > old) { ++bodywin; ++b1; }
                    if (old && z > static_cast<std::uint64_t>(old) * 12 / 10) ++b12;
                    if (old && z > static_cast<std::uint64_t>(old) * 2) ++b2;
                } else if (old > 1000u) {
                    ++back;
                    if (z > old) ++backwin;
                }
            }
            std::fprintf(stderr, "[p044] total %u | destino corpo(old>200k): %u, 044 ganha %u (>1.2x %u, >2x %u) | destino fundo: %u, ganha %u\n",
                         total, body, bodywin, b12, b2, back, backwin);
        }
    }
    std::memset(g_p044_count, 0, sizeof g_p044_count);
    std::memset(g_p044_amax, 0, sizeof g_p044_amax);
    g_p044_frame = frame;
}

std::uint32_t expand16(std::uint32_t c, const Setup &s) {
    const std::uint32_t r = (c & 0x1Fu) << 3, g = ((c >> 5) & 0x1Fu) << 3, b = ((c >> 10) & 0x1Fu) << 3;
    std::uint32_t a;
    if (c & 0x8000u) a = s.ta1;
    else a = (s.aem && !(c & 0x7FFFu)) ? 0u : s.ta0;
    return r | (g << 8) | (b << 16) | (a << 24);
}

std::uint32_t fetch(const Setup &s, int x, int y) {
    const auto wrap = [](int v, int size, int mode, std::uint32_t min, std::uint32_t max) {
        switch (mode) {
        case 0: return v & (size - 1);
        case 1: return std::clamp(v, 0, size - 1);
        case 2: return std::clamp(v, static_cast<int>(min), static_cast<int>(max));
        default: return static_cast<int>((static_cast<std::uint32_t>(v) & min) | max);
        }
    };
    x = wrap(x, 1 << s.tw, s.wms, s.minu, s.maxu);
    y = wrap(y, 1 << s.th, s.wmt, s.minv, s.maxv);
    const std::uint32_t raw = read_pixel(s.tpsm, s.tbp, s.tbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
    switch (s.tpsm) {
    case PSMCT32: case PSMZ32: return raw;
    case PSMCT24: case PSMZ24: return (raw & 0xFFFFFFu) | (((s.aem && !(raw & 0xFFFFFFu)) ? 0u : s.ta0) << 24);
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(raw, s);
    case PSMT8: case PSMT8H: {
        const std::uint32_t e = s.clut[raw & 255u];
        return s.cpsm == PSMCT32 || s.cpsm == PSMCT24 ? e : expand16(e, s);
    }
    case PSMT4: case PSMT4HL: case PSMT4HH: {
        const std::uint32_t e = s.clut[((s.csa & 15u) * 16u + (raw & 15u)) & 511u];
        return s.cpsm == PSMCT32 || s.cpsm == PSMCT24 ? e : expand16(e, s);
    }
    default: return raw;
    }
}

std::uint32_t sample(const Setup &s, float u, float v) {
    if (!s.bilinear) return fetch(s, static_cast<int>(std::floor(u)), static_cast<int>(std::floor(v)));
    u -= 0.5f;
    v -= 0.5f;
    const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
    const float fx = u - static_cast<float>(x0), fy = v - static_cast<float>(y0);
    const std::uint32_t c00 = fetch(s, x0, y0), c10 = fetch(s, x0 + 1, y0), c01 = fetch(s, x0, y0 + 1), c11 = fetch(s, x0 + 1, y0 + 1);
    std::uint32_t out = 0;
    for (int ch = 0; ch < 32; ch += 8) {
        const float a = static_cast<float>((c00 >> ch) & 0xFFu), b = static_cast<float>((c10 >> ch) & 0xFFu);
        const float c = static_cast<float>((c01 >> ch) & 0xFFu), d = static_cast<float>((c11 >> ch) & 0xFFu);
        const float top = a + (b - a) * fx, bottom = c + (d - c) * fx;
        out |= static_cast<std::uint32_t>(std::clamp(top + (bottom - top) * fy + 0.5f, 0.0f, 255.0f)) << ch;
    }
    return out;
}

std::uint32_t read_frame(const Setup &s, int x, int y) {
    const std::uint32_t raw = read_pixel(s.fpsm, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
    switch (s.fpsm) {
    case PSMCT24: return raw | 0x80000000u;
    case PSMCT16: case PSMCT16S:
        return ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | ((raw & 0x8000u) ? 0x80000000u : 0u);
    default: return raw;
    }
}

void write_frame(const Setup &s, int x, int y, std::uint32_t c, std::uint32_t mask) {
    switch (s.fpsm) {
    case PSMCT16: case PSMCT16S: {
        const std::uint32_t old = read_pixel(s.fpsm, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
        const auto pack = [](std::uint32_t v) {
            return ((v >> 3) & 0x1Fu) | (((v >> 11) & 0x1Fu) << 5) | (((v >> 19) & 0x1Fu) << 10) | ((v & 0x80000000u) ? 0x8000u : 0u);
        };
        const std::uint32_t m16 = pack(mask) | ((mask & 0x80000000u) ? 0x8000u : 0u);
        write_pixel(s.fpsm, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), (pack(c) & ~m16) | (old & m16));
        break;
    }
    case PSMCT24: {
        const std::uint32_t old = read_pixel(PSMCT32, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
        const std::uint32_t m = mask | 0xFF000000u;
        write_pixel(PSMCT32, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), (c & ~m) | (old & m));
        break;
    }
    default: {
        if (mask) {
            const std::uint32_t old = read_pixel(s.fpsm, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            c = (c & ~mask) | (old & mask);
        }
        write_pixel(s.fpsm, s.fbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), c);
        break;
    }
    }
}

std::uint32_t z_max(std::uint32_t psm) {
    switch (psm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

void plot(const Setup &s, int x, int y, const Attr &at) {
    if (x < s.scax0 || x > s.scax1 || y < s.scay0 || y > s.scay1) return;
    // The ultimate leaves SCANMSK=3 behind and the Collection layer inherits
    // it, which would mask every other line and keep the last 3D frame on the
    // other field. This game never clears the register, so drawing every line
    // is the behaviour that matches the final image.

    const std::uint32_t zmax = z_max(s.zpsm);
    const double zf = std::clamp(at.z, 0.0, static_cast<double>(zmax));
    const std::uint32_t z = static_cast<std::uint32_t>(zf);

    int r = static_cast<int>(at.r), g = static_cast<int>(at.g), b = static_cast<int>(at.b), a = static_cast<int>(at.a);
    if (s.tme) {
        float u, v;
        if (s.fst) {
            u = at.s / 16.0f;
            v = at.t / 16.0f;
        } else {
            const float q = at.q != 0.0f ? at.q : 1.0f;
            u = at.s / q * static_cast<float>(1 << s.tw);
            v = at.t / q * static_cast<float>(1 << s.th);
        }
        // PS2_PIXEL diagnostic: log the exact texture fetch (coordinate, taps,
        // raw nibble for paletted formats, CLUT entry) before modulation.
        const bool pix_trace = pixel_hit(x, y);
        std::uint32_t tap[4] = {};
        int raw_index = -1;
        if (pix_trace) {
            const int x0 = static_cast<int>(std::floor(u - (s.bilinear ? 0.5f : 0.0f)));
            const int y0 = static_cast<int>(std::floor(v - (s.bilinear ? 0.5f : 0.0f)));
            tap[0] = fetch(s, x0, y0); tap[1] = fetch(s, x0 + 1, y0);
            tap[2] = fetch(s, x0, y0 + 1); tap[3] = fetch(s, x0 + 1, y0 + 1);
            if (s.tpsm == 0x14u || s.tpsm == 0x24u || s.tpsm == 0x2Cu) {
                // raw nibble as stored before the CLUT lookup
                const std::uint32_t raw = read_pixel(s.tpsm, s.tbp, s.tbw, static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0));
                raw_index = static_cast<int>(raw & 0xFu);
            }
        }
        const std::uint32_t t = sample(s, u, v);
        const int tr = static_cast<int>(t & 0xFFu), tg = static_cast<int>((t >> 8) & 0xFFu), tb = static_cast<int>((t >> 16) & 0xFFu), ta = static_cast<int>(t >> 24);
        if (g_log_seam && s.tbp == 15872u && tr + tg + tb < 60) {
            if (!seam_has(x, y) && g_seam_n < 16) { g_seam_pts[g_seam_n++] = {x, y}; }
            std::fprintf(stderr, "[seam] P(%d,%d) f%llu fsample %d %d %d a %d\n", x, y,
                         (unsigned long long)ps2::frame_count(), tr, tg, tb, ta);
        }
        if (pix_trace) {
            std::fprintf(stderr, "[pxt] P(%d,%d) tbp %04X psm %02X tw %u th %u u %.3f v %.3f texel(%d,%d) bilin %d tcc %d tfx %d vcolor %d %d %d a0 %d | t0 %08X t1 %08X t2 %08X t3 %08X | fsample RGBA %d %d %d %d nibble %d\n",
                         x, y, s.tbp, s.tpsm, s.tw, s.th, u, v,
                         static_cast<int>(std::floor(u)), static_cast<int>(std::floor(v)),
                         s.bilinear ? 1 : 0, s.tcc ? 1 : 0, s.tfx,
                         static_cast<int>(at.r), static_cast<int>(at.g), static_cast<int>(at.b), static_cast<int>(at.a),
                         tap[0], tap[1], tap[2], tap[3], tr, tg, tb, ta, raw_index);
        }
        switch (s.tfx) {
        case 0:
            r = clamp255((tr * r) >> 7);
            g = clamp255((tg * g) >> 7);
            b = clamp255((tb * b) >> 7);
            a = s.tcc ? clamp255((ta * a) >> 7) : a;
            break;
        case 1:
            r = tr; g = tg; b = tb;
            a = s.tcc ? ta : a;
            break;
        case 2:
            r = clamp255(((tr * r) >> 7) + a);
            g = clamp255(((tg * g) >> 7) + a);
            b = clamp255(((tb * b) >> 7) + a);
            a = s.tcc ? clamp255(ta + a) : a;
            break;
        default:
            r = clamp255(((tr * r) >> 7) + a);
            g = clamp255(((tg * g) >> 7) + a);
            b = clamp255(((tb * b) >> 7) + a);
            a = s.tcc ? ta : a;
            break;
        }
    }
    if (s.fge) {
        const int f = static_cast<int>(at.f);
        const int fr = static_cast<int>(s.fogcol & 0xFFu), fg = static_cast<int>((s.fogcol >> 8) & 0xFFu), fb = static_cast<int>((s.fogcol >> 16) & 0xFFu);
        r = (f * r + (255 - f) * fr) >> 8;
        g = (f * g + (255 - f) * fg) >> 8;
        b = (f * b + (255 - f) * fb) >> 8;
    }

    bool write_fb = true, write_z = !s.zmsk, write_alpha = true;
    if (s.ate) {
        bool pass;
        const std::uint32_t av = static_cast<std::uint32_t>(a);
        switch (s.atst) {
        case 0: pass = false; break;
        case 1: pass = true; break;
        case 2: pass = av < s.aref; break;
        case 3: pass = av <= s.aref; break;
        case 4: pass = av == s.aref; break;
        case 5: pass = av >= s.aref; break;
        case 6: pass = av > s.aref; break;
        default: pass = av != s.aref; break;
        }
        if (!pass) {
            switch (s.afail) {
            case 0: return;
            case 1: write_z = false; break;
            case 2: write_fb = false; break;
            default: write_z = false; write_alpha = false; break;
            }
        }
    }

    std::uint32_t dst = 0;
    bool have_dst = false;
    if (s.date) {
        dst = read_frame(s, x, y);
        have_dst = true;
        const bool bit = (s.fpsm == PSMCT16 || s.fpsm == PSMCT16S) ? (dst & 0x80000000u) != 0 : (dst & 0x80000000u) != 0;
        if (bit != s.datm) return;
    }

    if (pixel_hit(x, y))
        std::fprintf(stderr, "[pxc] P(%d,%d) f%llu d%llu tbp %04X prim %02X ate %d atst %d aref %u abe %d tme %d zte %d ztst %d a %d rgb %d %d %d z %u\n",
                     x, y, (unsigned long long)ps2::frame_count(), (unsigned long long)g_px_draw,
                     s.tbp, (s.iip ? 8u : 0u) | (s.tme ? 0x10u : 0u) | (s.fge ? 0x20u : 0u) | (s.abe ? 0x40u : 0u) | (s.fst ? 0x100u : 0u),
                     s.ate ? 1 : 0, s.atst, s.aref, s.abe ? 1 : 0, s.tme ? 1 : 0,
                     s.zte ? 1 : 0, s.ztst, a, r, g, b, z);
    std::uint32_t z_old_for_log = 0;
    if (s.zte) {
        const std::uint32_t old = read_pixel(s.zpsm, s.zbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) & zmax;
        z_old_for_log = old;
        bool pass;
        switch (s.ztst) {
        case 0: pass = false; break;
        case 1: pass = true; break;
        case 2: pass = z >= old; break;
        default: pass = z > old; break;
        }
        if (!pass) {
            if (pixel_hit(x, y))
                std::fprintf(stderr, "[pxz] P(%d,%d) f%llu d%llu tbp %04X z-test FAIL z %u old %u ztst %d\n",
                             x, y, (unsigned long long)ps2::frame_count(), (unsigned long long)g_px_draw, s.tbp, z, old, s.ztst);
            return;
        }
    }

    if (!s.tme && s.abe && !s.ate && s.tbp == 14272u && s.zte && s.ztst == 2 &&
        x >= 0 && x < 512 && y >= 0 && y < 512) {
        const int at = y * 512 + x;
        if (g_p044_count[at] < 255) ++g_p044_count[at];
        if (a > g_p044_amax[at]) g_p044_amax[at] = static_cast<std::uint8_t>(a);
        g_p044_z[at] = z;
        g_p044_old[at] = z_old_for_log;
    }
    if (pixel_hit(x, y))
        std::fprintf(stderr, "[px] P(%d,%d) tbp %04X psm %02X tw %u th %u tcc %d ate %d atst %d aref %u abe %d pabe %d zte %d scanmsk %u src %d %d %d %d\n",
                     x, y, s.tbp, s.tpsm, s.tw, s.th, s.tcc ? 1 : 0, s.ate ? 1 : 0, s.atst, s.aref, s.abe ? 1 : 0,
                     s.pabe ? 1 : 0, s.zte ? 1 : 0, s.scanmsk, r, g, b, a);
    const int src_r = r, src_g = g, src_b = b;
    if (write_fb) {
        if (s.abe && (!s.pabe || (a & 0x80))) {
            if (!have_dst) dst = read_frame(s, x, y);
            const int cd[3] = {static_cast<int>(dst & 0xFFu), static_cast<int>((dst >> 8) & 0xFFu), static_cast<int>((dst >> 16) & 0xFFu)};
            const int cs[3] = {r, g, b};
            const int ad = static_cast<int>(dst >> 24);
            const int cc = s.c == 0 ? a : s.c == 1 ? ad : static_cast<int>(s.fix);
            int out[3];
            for (int i = 0; i < 3; ++i) {
                const int av = s.a == 0 ? cs[i] : s.a == 1 ? cd[i] : 0;
                const int bv = s.b == 0 ? cs[i] : s.b == 1 ? cd[i] : 0;
                const int dv = s.d == 0 ? cs[i] : s.d == 1 ? cd[i] : 0;
                const int v = (((av - bv) * cc) >> 7) + dv;
                out[i] = s.colclamp ? clamp255(v) : (v & 0xFF);
            }
            r = out[0];
            g = out[1];
            b = out[2];
        } else if (!s.colclamp) {
            r &= 0xFF;
            g &= 0xFF;
            b &= 0xFF;
        }
        if (g_log_seam && seam_has(x, y))
            std::fprintf(stderr, "[seamw] P(%d,%d) f%llu d%llu tbp %04X Cs %d %d %d As %d abe %d Cd %08X -> %d %d %d\n",
                         x, y, (unsigned long long)ps2::frame_count(), (unsigned long long)g_px_draw,
                         s.tbp, src_r, src_g, src_b, a, s.abe ? 1 : 0, dst, r, g, b);
        if (pixel_hit(x, y))
            std::fprintf(stderr, "[pxw] P(%d,%d) f%llu d%llu tbp %04X Cs %d %d %d As %d abe %d abcd %d%d%d%d Cd %08X -> %d %d %d z %u old %u zte %d ztst %d\n",
                         x, y, (unsigned long long)ps2::frame_count(), (unsigned long long)g_px_draw,
                         s.tbp, src_r, src_g, src_b, a, s.abe ? 1 : 0, s.a, s.b, s.c, s.d, dst, r, g, b, z, z_old_for_log, s.zte ? 1 : 0, s.ztst);
        std::uint32_t out_a = static_cast<std::uint32_t>(a & 0xFF);
        if (s.fba) out_a |= 0x80u;
        std::uint32_t mask = s.fbmsk;
        if (!write_alpha) mask |= 0xFF000000u;
        write_frame(s, x, y, static_cast<std::uint32_t>(r) | (static_cast<std::uint32_t>(g) << 8) | (static_cast<std::uint32_t>(b) << 16) | (out_a << 24), mask);
    }
    if (write_z && s.zte) {
        if (s.zpsm == PSMZ24) {
            write_pixel(PSMZ24, s.zbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), z);
        } else {
            write_pixel(s.zpsm, s.zbp, s.fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), z);
        }
    }
}

Setup make_setup(const State &st);

static void dump_sampler_texture(const State &st) {
    static const char *const spec = std::getenv("PS2_DUMP_TEX_SAMPLER");
    static bool done = false;
    if (!spec || done) return;
    // Optional second field filters by the low byte of PRIM (e.g. "15784,7c"
    // dumps the texture as seen by a particle draw, not by the first background
    // draw that happens to use the same dynamic texture page earlier).
    unsigned tbp_arg = 0, prim_arg = 0xFFFFFFFFu;
    if (std::sscanf(spec, "%u,%x", &tbp_arg, &prim_arg) < 1) return;
    const std::uint32_t tbp = tbp_arg;
    const Context &cc = st.ctx[(st.prim >> 9) & 1u];
    if ((cc.tex0 & 0x3FFFu) != tbp) return;
    if (prim_arg != 0xFFFFFFFFu && (st.prim & 0xFFu) != prim_arg) return;
    const Setup s = make_setup(st);
    if (!s.tme) return;
    done = true;
    const int w = 1 << s.tw, h = 1 << s.th;
    char path[256];
    if (prim_arg == 0xFFFFFFFFu)
        std::snprintf(path, sizeof path, "/tmp/sampler_%u.ppm", tbp);
    else
        std::snprintf(path, sizeof path, "/tmp/sampler_%u_%x.ppm", tbp, prim_arg);
    if (std::FILE *f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const std::uint32_t c = fetch(s, x, y);
                const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
                std::fwrite(px, 1, 3, f);
            }
        std::fclose(f);
    }
    // Alpha as a separate grayscale image: the RGB histogram can hide a wrong
    // alpha ramp (opaque quads instead of soft particles).
    {
        char apath[300];
        std::snprintf(apath, sizeof apath, "%s.a.pgm", path);
        if (std::FILE *f = std::fopen(apath, "wb")) {
            std::fprintf(f, "P5\n%d %d\n255\n", w, h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const std::uint32_t c = fetch(s, x, y);
                    const std::uint8_t a = static_cast<std::uint8_t>(c >> 24);
                    std::fwrite(&a, 1, 1, f);
                }
            std::fclose(f);
        }
    }
    std::fprintf(stderr, "[sampler] cpsm %u csa %u clut", s.cpsm, s.csa);
    for (int i = 0; i < 8; ++i) std::fprintf(stderr, " %08X", s.clut[i]);
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[sampler] tbp %u psm %02X tw %d th %d -> %s\n", tbp, s.tpsm, s.tw, s.th, path);
}

Setup make_setup(const State &st) {
    Setup s{};
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    s.iip = attr & 0x8u;
    s.tme = attr & 0x10u;
    s.fge = attr & 0x20u;
    s.abe = attr & 0x40u;
    s.fst = attr & 0x100u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    s.fbp = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    s.fbw = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    s.fpsm = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    s.fbmsk = static_cast<std::uint32_t>(c.frame >> 32);
    s.zbp = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
    s.zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
    s.zmsk = (c.zbuf >> 32) & 1u;
    s.ate = c.test & 1u;
    s.atst = static_cast<int>(c.test >> 1) & 7;
    s.aref = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
    s.afail = static_cast<int>(c.test >> 12) & 3;
    s.date = (c.test >> 14) & 1u;
    s.datm = (c.test >> 15) & 1u;
    s.zte = (c.test >> 16) & 1u;
    s.ztst = static_cast<int>(c.test >> 17) & 3;
    s.a = static_cast<int>(c.alpha) & 3;
    s.b = static_cast<int>(c.alpha >> 2) & 3;
    s.c = static_cast<int>(c.alpha >> 4) & 3;
    s.d = static_cast<int>(c.alpha >> 6) & 3;
    s.fix = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
    s.pabe = st.pabe & 1u;
    s.scanmsk = static_cast<std::uint32_t>(st.scanmsk) & 3u;
    s.colclamp = st.colclamp & 1u;
    s.fba = c.fba & 1u;
    s.scax0 = static_cast<int>(c.scissor & 0x7FFu);
    s.scax1 = static_cast<int>((c.scissor >> 16) & 0x7FFu);
    s.scay0 = static_cast<int>((c.scissor >> 32) & 0x7FFu);
    s.scay1 = static_cast<int>((c.scissor >> 48) & 0x7FFu);
    s.ofx = static_cast<int>(c.xyoffset & 0xFFFFu);
    s.ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    s.tbp = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    s.tbw = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    s.tpsm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    s.tw = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u);
    s.th = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u);
    s.tcc = (c.tex0 >> 34) & 1u;
    s.tfx = static_cast<int>(c.tex0 >> 35) & 3;
    s.cpsm = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
    s.csa = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
    s.bilinear = (c.tex1 >> 5) & 1u;
    if (g_options.filter == 0) s.bilinear = 0;
    else if (g_options.filter == 1) s.bilinear = 1;
    s.wms = static_cast<int>(c.clamp) & 3;
    s.wmt = static_cast<int>(c.clamp >> 2) & 3;
    s.minu = static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu;
    s.maxu = static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu;
    s.minv = static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu;
    s.maxv = static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu;
    s.ta0 = static_cast<std::uint32_t>(st.texa) & 0xFFu;
    s.aem = (st.texa >> 15) & 1u;
    s.ta1 = static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu;
    s.fogcol = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    s.clut = st.clut;
    return s;
}

Attr attr_of(const Setup &s, const Vertex &v) {
    Attr a;
    a.r = v.r;
    a.g = v.g;
    a.b = v.b;
    a.a = v.a;
    if (s.fst) {
        a.s = static_cast<float>(v.u);
        a.t = static_cast<float>(v.v);
        a.q = 1.0f;
    } else {
        a.s = v.s;
        a.t = v.t;
        a.q = v.q;
    }
    a.f = v.f;
    a.z = static_cast<double>(v.z);
    return a;
}

Attr lerp3(const Attr &a, const Attr &b, const Attr &c, float wa, float wb, float wc) {
    Attr r;
    r.r = a.r * wa + b.r * wb + c.r * wc;
    r.g = a.g * wa + b.g * wb + c.g * wc;
    r.b = a.b * wa + b.b * wb + c.b * wc;
    r.a = a.a * wa + b.a * wb + c.a * wc;
    r.s = a.s * wa + b.s * wb + c.s * wc;
    r.t = a.t * wa + b.t * wb + c.t * wc;
    r.q = a.q * wa + b.q * wb + c.q * wc;
    r.f = a.f * wa + b.f * wb + c.f * wc;
    r.z = a.z * wa + b.z * wb + c.z * wc;
    return r;
}

void triangle(const Setup &s, const Vertex *v) {
    const float x0 = (static_cast<float>(v[0].x) - static_cast<float>(s.ofx)) / 16.0f, y0 = (static_cast<float>(v[0].y) - static_cast<float>(s.ofy)) / 16.0f;
    const float x1 = (static_cast<float>(v[1].x) - static_cast<float>(s.ofx)) / 16.0f, y1 = (static_cast<float>(v[1].y) - static_cast<float>(s.ofy)) / 16.0f;
    const float x2 = (static_cast<float>(v[2].x) - static_cast<float>(s.ofx)) / 16.0f, y2 = (static_cast<float>(v[2].y) - static_cast<float>(s.ofy)) / 16.0f;
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (area == 0.0f) return;
    Attr a0 = attr_of(s, v[0]), a1 = attr_of(s, v[1]), a2 = attr_of(s, v[2]);
    if (!s.iip) {
        a0.r = a1.r = a2.r;
        a0.g = a1.g = a2.g;
        a0.b = a1.b = a2.b;
        a0.a = a1.a = a2.a;
    }
    const int minx = std::max(s.scax0, static_cast<int>(std::ceil(std::min({x0, x1, x2}))));
    const int maxx = std::min(s.scax1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))) - 1);
    const int miny = std::max(s.scay0, static_cast<int>(std::ceil(std::min({y0, y1, y2}))));
    const int maxy = std::min(s.scay1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))) - 1);
    if (minx > maxx || miny > maxy) return;
    const float inv = 1.0f / area;
    const float sg = area > 0.0f ? 1.0f : -1.0f;
    const auto edge_in = [](float e, float gx, float gy) { return e > 0.0f || (e == 0.0f && (gx > 0.0f || (gx == 0.0f && gy > 0.0f))); };
    for (int y = miny; y <= maxy; ++y) {
        const float py = static_cast<float>(y);
        for (int x = minx; x <= maxx; ++x) {
            const float px = static_cast<float>(x);
            const float e0 = (x1 - px) * (y2 - py) - (x2 - px) * (y1 - py);
            const float e1 = (x2 - px) * (y0 - py) - (x0 - px) * (y2 - py);
            const float e2 = (x0 - px) * (y1 - py) - (x1 - px) * (y0 - py);
            if (!edge_in(e0 * sg, (y1 - y2) * sg, (x2 - x1) * sg) || !edge_in(e1 * sg, (y2 - y0) * sg, (x0 - x2) * sg) ||
                !edge_in(e2 * sg, (y0 - y1) * sg, (x1 - x0) * sg))
                continue;
            const float w0 = e0 * inv;
            const float w1 = e1 * inv;
            const float w2 = 1.0f - w0 - w1;
            plot(s, x, y, lerp3(a0, a1, a2, w0, w1, w2));
        }
    }
}

void sprite(const Setup &s, const Vertex *v) {
    Vertex pv = v[0], qv = v[1];
    if (s.fst && g_round_sprite) round_sprite_offset(pv, qv, s.ofx, s.ofy, s.bilinear);
    const Vertex &p = pv, &q = qv;
    const float x0 = (static_cast<float>(p.x) - static_cast<float>(s.ofx)) / 16.0f, y0 = (static_cast<float>(p.y) - static_cast<float>(s.ofy)) / 16.0f;
    const float x1 = (static_cast<float>(q.x) - static_cast<float>(s.ofx)) / 16.0f, y1 = (static_cast<float>(q.y) - static_cast<float>(s.ofy)) / 16.0f;
    const Attr a = attr_of(s, p), b = attr_of(s, q);
    const float left = std::min(x0, x1), right = std::max(x0, x1), top = std::min(y0, y1), bottom = std::max(y0, y1);
    const int minx = std::max(s.scax0, static_cast<int>(std::ceil(left)));
    const int maxx = std::min(s.scax1, static_cast<int>(std::ceil(right)) - 1);
    const int miny = std::max(s.scay0, static_cast<int>(std::ceil(top)));
    const int maxy = std::min(s.scay1, static_cast<int>(std::ceil(bottom)) - 1);
    if (minx > maxx || miny > maxy) return;
    const float dx = x1 - x0, dy = y1 - y0;
    Attr at = b;
    for (int y = miny; y <= maxy; ++y) {
        const float ty = dy != 0.0f ? (static_cast<float>(y) - y0) / dy : 0.0f;
        at.t = a.t + (b.t - a.t) * ty;
        for (int x = minx; x <= maxx; ++x) {
            const float tx = dx != 0.0f ? (static_cast<float>(x) - x0) / dx : 0.0f;
            at.s = a.s + (b.s - a.s) * tx;
            at.q = s.fst ? 1.0f : b.q;
            plot(s, x, y, at);
        }
    }
}

void line(const Setup &s, const Vertex *v) {
    const float x0 = (static_cast<float>(v[0].x) - static_cast<float>(s.ofx)) / 16.0f, y0 = (static_cast<float>(v[0].y) - static_cast<float>(s.ofy)) / 16.0f;
    const float x1 = (static_cast<float>(v[1].x) - static_cast<float>(s.ofx)) / 16.0f, y1 = (static_cast<float>(v[1].y) - static_cast<float>(s.ofy)) / 16.0f;
    Attr a = attr_of(s, v[0]), b = attr_of(s, v[1]);
    if (!s.iip) a = Attr{b.r, b.g, b.b, b.a, a.s, a.t, a.q, a.f, a.z};
    const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
    for (int i = 0; i < std::max(steps, 1); ++i) {
        const float t = steps ? static_cast<float>(i) / static_cast<float>(steps) : 0.0f;
        plot(s, static_cast<int>(std::lround(x0 + (x1 - x0) * t)), static_cast<int>(std::lround(y0 + (y1 - y0) * t)),
             lerp3(a, b, b, 1.0f - t, t, 0.0f));
    }
}

}

void reset() {}

void draw(const State &st, const Vertex *v, int count) {
    {
        static std::uint64_t lastf = ~0ull;
        const std::uint64_t f = ps2::frame_count();
        if (f != lastf) { lastf = f; g_px_draw = 0; p044_tick(f); }
        ++g_px_draw;
        // PS2_DRAW_RAW mirror for the software rasterizer, so the raw draw
        // stream and the rendered frame come from the same run/frame.
        static const char *const raw = std::getenv("PS2_DRAW_RAW");
        static const char *const raw_frame = std::getenv("PS2_DRAW_FRAME");
        static const char *const raw_tbp_s = std::getenv("PS2_DRAW_TBP");
        static const std::uint32_t raw_tbp = raw_tbp_s ? static_cast<std::uint32_t>(std::strtoul(raw_tbp_s, nullptr, 0)) : 0xFFFFFFFFu;
        dump_sampler_texture(st);
        {
            static const char *const vd = std::getenv("PS2_DRAW_VU1");
            static const bool v_last = std::getenv("PS2_DRAW_VU1_LAST") != nullptr;
            static const bool v_point = std::getenv("PS2_DRAW_VU1_POINT") != nullptr;
            static const char *const vp = std::getenv("PS2_DRAW_VU1_POINT");
            static bool pinit = false; static double px = 0, py = 0;
            if (vp && !pinit) { pinit = true; std::sscanf(vp, "%lf,%lf", &px, &py); }
            static unsigned long long vplast = ~0ull;
            if (vd && v_point && f != vplast) {
                const Context &cc0 = st.ctx[(st.prim >> 9) & 1u];
                const std::uint32_t ptype = st.prim & 7u;
                static const char *const ve = std::getenv("PS2_DRAW_VU1_ENTRY");
                static const std::uint32_t ventry = ve ? static_cast<std::uint32_t>(std::strtoul(ve, nullptr, 16)) : 0xFFFFFFFFu;
                const std::uint32_t kseq0 = ps2::vu::packet_seq();
                std::uint32_t mtop = 0, maddr = 0, ment = 0;
                ps2::vu::kick_meta(kseq0, mtop, maddr, ment);
                const bool want = (!raw_tbp_s || ((static_cast<std::uint32_t>(cc0.tex0) & 0x3FFFu) == raw_tbp))
                                  && (!ve || ment == ventry);
                (void)ptype;
                if (want) {
                    const double ofx = static_cast<double>(static_cast<std::uint32_t>(cc0.xyoffset & 0xFFFFFFFFu));
                    const double ofy = static_cast<double>(static_cast<std::uint32_t>(cc0.xyoffset >> 32));
                    double minx = 1e9, miny = 1e9, maxx = -1e9, maxy = -1e9;
                    for (int i = 0; i < count; ++i) {
                        const double sx = (static_cast<double>(v[i].x) - ofx) / 16.0;
                        const double sy = (static_cast<double>(v[i].y) - ofy) / 16.0;
                        if (sx < minx) minx = sx;
                        if (sx > maxx) maxx = sx;
                        if (sy < miny) miny = sy;
                        if (sy > maxy) maxy = sy;
                    }
                    if (px >= minx && px <= maxx && py >= miny && py <= maxy) {
                        vplast = f;
                        char vpath[256];
                        std::snprintf(vpath, sizeof vpath, "%s.%llu.bin", vd, (unsigned long long)f);
                        static std::uint8_t ksnap[16384];
                        std::uint32_t ktops = 0, kaddr = 0, kentry = 0;
                        const std::uint32_t kseq = ps2::vu::packet_seq();
                        const bool have = ps2::vu::kick_snapshot(kseq, ksnap, ktops, kaddr, kentry);
                        if (std::FILE *vf = std::fopen(vpath, "wb")) {
                            std::fwrite(have ? ksnap : ps2::g_vu1_mem, 1, 16384, vf);
                            std::fclose(vf);
                        }
                        char rpath[256];
                        std::snprintf(rpath, sizeof rpath, "%s.%llu.reg", vd, (unsigned long long)f);
                        ps2::vu::dump_vu1_regs(rpath);
                        std::fprintf(stderr, "[vpoint] f%llu seq %u kick %04X ent %04X tbp %04X tops %04X snap %d\n",
                                     (unsigned long long)f, kseq, kaddr, kentry,
                                     static_cast<unsigned>(cc0.tex0 & 0x3FFFu), ktops, have ? 1 : 0);
                    }
                }
            }
            static unsigned long long vlast = ~0ull;
            if (vd && !v_point && (v_last || f != vlast)) {
                const Context &cc0 = st.ctx[(st.prim >> 9) & 1u];
                const std::uint32_t ptype = st.prim & 7u;
                const bool want = (!raw_tbp_s || ((static_cast<std::uint32_t>(cc0.tex0) & 0x3FFFu) == raw_tbp)) &&
                                  ptype >= 3u && ptype <= 5u;
                if (want) {
                    vlast = f;
                    char vpath[256];
                    std::snprintf(vpath, sizeof vpath, "%s.%llu.bin", vd, (unsigned long long)f);
                    if (std::FILE *vf = std::fopen(vpath, "wb")) {
                        std::fwrite(ps2::g_vu1_mem, 1, 16384, vf);
                        std::fclose(vf);
                    }
                }
            }
        }
        if (raw && (!raw_frame || f == std::strtoull(raw_frame, nullptr, 10))) {
            const Context &cc = st.ctx[(st.prim >> 9) & 1u];
            if (raw_tbp_s && (static_cast<std::uint32_t>(cc.tex0) & 0x3FFFu) != raw_tbp) goto skip_raw;
            std::fprintf(stderr, "[raw f%llu idx %llu ent %04X] prim %03llX pmc %llu tex0 %016llX tex1 %016llX clamp %016llX test %016llX alpha %016llX frame %016llX fba %llX xyoff %016llX n %d\n",
                         (unsigned long long)f, (unsigned long long)g_px_draw, ps2::vu::last_kick_entry(), (unsigned long long)st.prim,
                         (unsigned long long)(st.prmodecont & 1u), (unsigned long long)cc.tex0,
                         (unsigned long long)cc.tex1, (unsigned long long)cc.clamp,
                         (unsigned long long)cc.test, (unsigned long long)cc.alpha,
                         (unsigned long long)cc.frame, (unsigned long long)(cc.fba & 1u),
                         (unsigned long long)cc.xyoffset, count);
            for (int i = 0; i < count; ++i)
                std::fprintf(stderr, "      v%d x %u y %u z %u r %u g %u b %u a %u q %f s %f t %f u %u v %u f %u\n",
                             i, v[i].x, v[i].y, v[i].z, v[i].r, v[i].g, v[i].b, v[i].a, v[i].q, v[i].s, v[i].t, v[i].u, v[i].v, v[i].f);
            }
        skip_raw:;
    }
    // PS2_SKIP_PRIM/PS2_ONLY_PRIM=<hex> and PS2_SKIP_TBP=<hex[,hex...]>:
    // diagnostics that drop draw classes in the software rasterizer, to
    // identify which pass produces an artifact.
    {
        static const std::uint32_t skip_prim = [] {
            const char *e = std::getenv("PS2_SKIP_PRIM");
            return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16)) : 0xFFFFFFFFu;
        }();
        static const std::uint32_t only_prim = [] {
            const char *e = std::getenv("PS2_ONLY_PRIM");
            return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16)) : 0xFFFFFFFFu;
        }();
        static const std::vector<std::uint32_t> skip_tbp = [] {
            std::vector<std::uint32_t> v;
            const char *e = std::getenv("PS2_SKIP_TBP");
            if (!e) return v;
            char buf[256];
            std::snprintf(buf, sizeof buf, "%s", e);
            for (char *t = std::strtok(buf, ","); t; t = std::strtok(nullptr, ","))
                v.push_back(static_cast<std::uint32_t>(std::strtoul(t, nullptr, 16)));
            return v;
        }();
        const std::uint32_t p = static_cast<std::uint32_t>(st.prim) & 0xFFu;
        if (skip_prim != 0xFFFFFFFFu && p == skip_prim) return;
        if (only_prim != 0xFFFFFFFFu && p != only_prim) return;
        if (!skip_tbp.empty()) {
            const std::uint32_t tbp = static_cast<std::uint32_t>(st.ctx[(st.prim >> 9) & 1u].tex0) & 0x3FFFu;
            for (std::uint32_t t : skip_tbp)
                if (t == tbp) return;
        }
    }
    const Setup s = make_setup(st);
    // PS2_FADE_SCALE mirror for the software rasterizer.
    static const float fade_scale = [] { const char *e = std::getenv("PS2_FADE_SCALE"); return e ? static_cast<float>(std::atof(e)) : 1.0f; }();
    Vertex scaled[3];
    if (fade_scale != 1.0f && (st.prim & 7u) >= 3u && (st.prim & 7u) <= 5u && count > 0 && count <= 3 &&
        (s.tbp == 15872u || s.tbp == 14272u)) {
        for (int i = 0; i < count; ++i) scaled[i] = v[i];
        for (int i = 0; i < count; ++i) {
            const float a = static_cast<float>(scaled[i].a) * fade_scale;
            scaled[i].a = static_cast<std::uint8_t>(a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a + 0.5f);
        }
        v = scaled;
    }
    switch (st.prim & 7u) {
    case 0: {
        const Attr a = attr_of(s, v[0]);
        plot(s, static_cast<int>((static_cast<float>(v[0].x) - static_cast<float>(s.ofx)) / 16.0f),
             static_cast<int>((static_cast<float>(v[0].y) - static_cast<float>(s.ofy)) / 16.0f), a);
        break;
    }
    case 1: case 2: line(s, v); break;
    case 3: case 4: case 5: if (count >= 3) triangle(s, v); break;
    case 6: sprite(s, v); break;
    default: break;
    }
}

}
