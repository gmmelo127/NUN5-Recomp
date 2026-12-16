#include "gs.hpp"
#include "../debug_path.hpp"
#include "../vu_micro.hpp"

#include "gif.hpp"
#include "gsdx_ipc.hpp"
#include "queue.hpp"
#include "raster.hpp"
#include "../hw.hpp"
#ifdef PS2_GPU
#include "gpu/gpu.hpp"
#endif

#include "ps2/state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

namespace ps2::gs {

State g_state;
std::uint32_t g_setup_generation = 0;

void serve_state(const void *payload);

namespace {

alignas(64) std::uint8_t g_memory[kMemorySize];

std::uint64_t g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv;
std::uint64_t g_dispfb[2], g_display[2], g_extbuf, g_extdata, g_extwrite, g_bgcolor;
std::uint64_t g_csr = 0x551B4000ull, g_imr = 0x7F00ull, g_busdir, g_siglblid;
std::uint64_t g_primitives = 0;
// Last frame on which a 64x512 PSMCT32 FMV strip sprite was drawn (see kick()).
std::uint64_t g_fmv_frame = ~0ull;
// Frames during which image transfers are mirrored into the CPU shadow for the
// FMV seam repair. Set when an FMV strip draw is seen (a couple of frames of
// slack for the upload/draw order).
// 0 = not capturing. `~0ull` meant capture-everything: every image upload ran
// the CPU shadow swizzle even with GSdx, which cost ~13 ms/frame in 3D scenes.
std::atomic<std::uint64_t> g_fmv_capture_frame{0};

// GSdx internal upscale for the current frame. During an FMV it drops to 1x:
// above 1x the bilinear tap wraps the strip's last column and draws a vertical
// line at every strip boundary (PCSX2 solves this with a software renderer for
// FMVs; native hardware sampling is the equivalent and only affects the video).
static int desired_upscale() {
    // Diagnostic override for experiments (1-8); not a user setting.
    if (const char *forced = std::getenv("PS2_GS_UPSCALE")) {
        const int v = std::atoi(forced);
        if (v >= 1 && v <= 8) return v;
    }
    // PCSX2 native-scale factors: 2x=720p, 3x=1080p, 4x=1440p, 6x=4K.
    // Use the height that can actually reach the display: on a 1080p phone
    // a 1440p/4K setting still presents at ~1080p, so rendering internally
    // at 4x/6x only burns GPU time (rendering 3x is enough for that output).
    int out_h = g_options.out_height;
#ifdef PS2_GPU
    out_h = gpu::effective_upscale_height();
#endif
    int up = out_h >= 2160 ? 6 : out_h >= 1440 ? 4
             : out_h >= 1080 ? 3 : out_h >= 720 ? 2 : 1;
    // Opt-in fallback: render the FMV at native scale (no strip seams, but the
    // video is softer). Off by default; the sampling fix keeps the upscale.
    static const bool fmv_native = std::getenv("PS2_FMV_NATIVE") != nullptr;
    const std::uint64_t f = ps2::frame_count();
    if (fmv_native && up > 1 && g_fmv_frame != ~0ull && f >= g_fmv_frame && f - g_fmv_frame <= 20)
        up = 1;
    // Adaptive safety valve for weaker GPUs (e.g. entry-level Mali/Adreno):
    // if the GSdx helper cannot finish a capture within the present interval
    // (frame requests are being skipped by backpressure), step the internal
    // upscale down and keep the configured output resolution. Capable devices
    // Capable GPUs have 0% skipped requests and stay at the native factor.
    if (up > 1 && gsdx_ipc::active()) {
        static int cap = 8;
        static int last_target = -1;
        static int last_w = -1, last_h = -1, last_eff_h = -1;
        static bool started = false;
        static int overload_windows = 0;
        static std::chrono::steady_clock::time_point next_sample;
        static std::uint64_t last_req = 0, last_skip = 0;
        const auto now = std::chrono::steady_clock::now();
        if (!started || up != last_target || g_options.out_width != last_w ||
            g_options.out_height != last_h || out_h != last_eff_h) {
            started = true;
            last_target = up;
            last_w = g_options.out_width;
            last_h = g_options.out_height;
            last_eff_h = out_h;
            cap = 8;
            overload_windows = 0;
            next_sample = now + std::chrono::seconds(4);
            const auto p = gsdx_ipc::frame_pressure();
            last_req = p.requests;
            last_skip = p.skipped;
        } else if (now >= next_sample) {
            const auto p = gsdx_ipc::frame_pressure();
            const std::uint64_t dreq = p.requests - last_req;
            const std::uint64_t dskip = p.skipped - last_skip;
            last_req = p.requests;
            last_skip = p.skipped;
            next_sample = now + std::chrono::seconds(1);
            if (dreq >= 5) {
                if (dskip * 5 > dreq) {
                    if (++overload_windows >= 2) {
                        overload_windows = 0;
                        const int cur = std::min(up, cap);
                        if (cur > 1) {
                            cap = cur - 1;
                            std::fprintf(stderr, "[gsdx] adaptive upscale %d -> %d (skipped %llu/%llu requests)\n",
                                         cur, cap, (unsigned long long)dskip, (unsigned long long)dreq);
                            next_sample = now + std::chrono::seconds(2);
                            const auto np = gsdx_ipc::frame_pressure();
                            last_req = np.requests;
                            last_skip = np.skipped;
                        }
                    }
                } else {
                    overload_windows = 0;
                }
            }
        }
        up = std::min(up, cap);
    }
    return up;
}
std::atomic<std::uint64_t> g_backend_gif_bytes{0};
std::uint64_t g_backend_gif_bytes_seen = 0;

#ifdef PS2_GPU
bool gpu_on() { return gpu::mode() != gpu::Mode::off; }
// With GSdx the backend renders and owns local memory; the runtime must not
// also rasterize, swizzle every upload into the CPU shadow, or copy VRAM->VRAM.
// The shadow is still written while the FMV seam repair needs it (capture) and
// savestates pull the real VRAM from GSdx (fetch_vram).
bool cpu_raster() { return !gsdx_ipc::active() && gpu::mode() != gpu::Mode::primary; }
#else
bool gpu_on() { return false; }
bool cpu_raster() { return !gsdx_ipc::active(); }
#endif

bool trace_display() {
    static const bool enabled = std::getenv("PS2_TRACE_DISPLAY") != nullptr;
    return enabled;
}
std::uint64_t g_writes[128];
std::uint64_t g_gs_readbacks = 0; // TRXDIR=1 (GS -> EE) transfers

// Re-sends every privileged GS register the renderer owns. Used after loading
// a save state: the state restores the recomp globals directly, bypassing
// write_privileged() and therefore the backend mirror.
void backend_sync_privileged() {
    if (!gsdx_ipc::active()) return;
    const std::uint32_t addresses[] = {0x0000, 0x0010, 0x0020, 0x0030, 0x0040, 0x0050, 0x0060, 0x0070,
                                       0x0080, 0x0090, 0x00A0, 0x00B0, 0x00C0, 0x00D0, 0x00E0, 0x1000,
                                       0x1010, 0x1040, 0x1080};
    const std::uint64_t values[] = {g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv,
                                    g_dispfb[0], g_display[0], g_dispfb[1], g_display[1], g_extbuf, g_extdata,
                                    g_extwrite, g_bgcolor, g_csr, g_imr, g_busdir, g_siglblid};
    static_assert(sizeof(addresses) / sizeof(addresses[0]) == sizeof(values) / sizeof(values[0]));
    for (std::size_t i = 0; i < sizeof(addresses) / sizeof(addresses[0]); ++i)
        gsdx_ipc::send_priv(addresses[i], values[i]);
}

// Environment switches are fixed for the life of the process. Read them once:
// gs::kick() runs for every primitive and std::getenv() is far too expensive
// to sit in that path (it takes a lock and scans the environment on Windows).
const char *const g_env_dump_tex_at = std::getenv("PS2_DUMP_TEX_AT");
const char *const g_env_skip_tex = std::getenv("PS2_SKIP_TEX");
const char *const g_env_skip_test = std::getenv("PS2_SKIP_TEST");
const char *const g_env_skip_texf = std::getenv("PS2_SKIP_TEXF");
const char *const g_env_trace_clut = std::getenv("PS2_TRACE_CLUT");
const bool g_env_tex0_trace = std::getenv("PS2_TEX0_TRACE") != nullptr;
const bool g_env_alpha_trace = std::getenv("PS2_ALPHA_TRACE") != nullptr;
const char *const g_env_deint = std::getenv("PS2_DEINT");
const bool g_env_no_deinterlace = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
const char *const g_env_gs_compare = std::getenv("PS2_GS_COMPARE");
std::vector<std::uint32_t> g_gpu_frame;
bool g_odd_field = false;
// PS2_INT_PCSX2=1: opt-in. Use PCSX2's reading of SMODE2.INT (INT=1 means
// interlaced there, the opposite of our default) and present a single field
// (FFMD=0) taken from the field just rendered. Off by default; no effect when
// unset.
static const bool g_int_pcsx2 = std::getenv("PS2_INT_PCSX2") != nullptr;

struct Transfer {
    bool active = false;
    std::uint32_t x = 0, y = 0;
    std::uint32_t pending_bits = 0, pending = 0;
} g_transfer;

std::uint32_t g_off32[32][64], g_offz32[32][64];
std::uint32_t g_off16[64][64], g_off16s[64][64], g_offz16[64][64], g_offz16s[64][64];
std::uint32_t g_off8[64][128], g_off4[128][128];

const int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const int kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
const int kColumn32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
const int kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const int kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
const int kBlockZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
const int kBlockZ16S[8][4] = {{24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3}, {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
const int kColumn16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
const int kColumnWord[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};

void build_tables() {
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 7;
            g_off32[y][x] = static_cast<std::uint32_t>(kBlock32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
            g_offz32[y][x] = static_cast<std::uint32_t>(kBlockZ32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 15;
            const int inner = column * 64 + kColumn16[cy][cx] * 2;
            g_off16[y][x] = static_cast<std::uint32_t>(kBlock16[y / 8][x / 16] * 256 + inner);
            g_off16s[y][x] = static_cast<std::uint32_t>(kBlock16S[y / 8][x / 16] * 256 + inner);
            g_offz16[y][x] = static_cast<std::uint32_t>(kBlockZ16[y / 8][x / 16] * 256 + inner);
            g_offz16s[y][x] = static_cast<std::uint32_t>(kBlockZ16S[y / 8][x / 16] * 256 + inner);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock32[(y / 16) & 3][(x / 16) & 7];
            int wx = x % 16, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            const std::uint32_t byte = static_cast<std::uint32_t>(((wx & 8) >> 2) + ((wy & 2) >> 1));
            table ^= static_cast<std::uint32_t>((y / 4) & 1);
            g_off8[y][x] = static_cast<std::uint32_t>(block * 256 + column * 64 + kColumnWord[table][wy & 1][wx & 7] * 4) + byte;
        }
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock16[(y / 16) & 7][(x / 32) & 3];
            int wx = x % 32, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            const std::uint32_t shift = static_cast<std::uint32_t>((wx & 0x18) + ((wy & 2) << 1));
            const std::uint32_t nibble = shift / 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            table ^= static_cast<std::uint32_t>(column & 1);
            g_off4[y][x] = static_cast<std::uint32_t>((column * 64 + block * 256 + kColumnWord[table][wy & 1][wx & 7] * 4) * 2) + nibble;
        }
}

std::uint32_t wrap(std::uint32_t a) { return a & (kMemorySize - 1); }

template <typename T>
T get(std::uint32_t a) {
    T v;
    std::memcpy(&v, g_memory + wrap(a), sizeof v);
    return v;
}

template <typename T>
void put(std::uint32_t a, T v) { std::memcpy(g_memory + wrap(a), &v, sizeof v); }

std::uint32_t page_address(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t pw, std::uint32_t ph) {
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    return bp * 256 + ((x / pw) + (y / ph) * per_row) * 8192;
}

void raise(std::uint32_t bit) {
    g_csr |= bit;
    if (!(g_imr & (bit << 8))) hw::intc_raise(0);
}

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    case PSMT8H: return 8;
    case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

struct DownloadKey {
    std::uint64_t buf, pos, reg;
    std::uint32_t offset, qwords;
    bool operator==(const DownloadKey &) const = default;
};

struct CachedDownload {
    DownloadKey key;
    std::vector<std::uint8_t> data;
    std::uint64_t used;
};

std::mutex g_cache_mutex;
std::vector<CachedDownload> g_download_cache;
std::uint64_t g_cache_clock = 0;
DownloadKey g_shadow{};

void remember(const DownloadKey &key, const std::uint8_t *data, std::size_t bytes) {
    std::lock_guard lock(g_cache_mutex);
    auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
    if (it == g_download_cache.end()) {
        if (g_download_cache.size() >= 16)
            g_download_cache.erase(std::min_element(g_download_cache.begin(), g_download_cache.end(),
                                                    [](const CachedDownload &a, const CachedDownload &b) { return a.used < b.used; }));
        it = g_download_cache.insert(g_download_cache.end(), CachedDownload{key, {}, 0});
    }
    it->data.assign(data, data + bytes);
    it->used = ++g_cache_clock;
}

void forget(const DownloadKey &key) {
    std::lock_guard lock(g_cache_mutex);
    std::erase_if(g_download_cache, [&](const CachedDownload &c) { return c.key == key; });
}

#ifdef PS2_GPU
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_seen_ranges;
std::uint32_t g_transfer_serial = 0, g_stale_first = 0, g_stale_bytes = 0;
bool g_transfer_stale = false;

void download_source(const State &s) {
    const std::uint32_t sbp = static_cast<std::uint32_t>(s.bitbltbuf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(s.bitbltbuf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(s.bitbltbuf >> 24) & 0x3Fu;
    const std::uint32_t x = static_cast<std::uint32_t>(s.trxpos) & 0x7FFu, y = static_cast<std::uint32_t>(s.trxpos >> 16) & 0x7FFu;
    const std::uint32_t w = static_cast<std::uint32_t>(s.trxreg) & 0xFFFu, h = static_cast<std::uint32_t>(s.trxreg >> 32) & 0xFFFu;
    const bool half = bits_per_pixel(spsm) == 16;
    const std::uint32_t pw = spsm == PSMT8 || spsm == PSMT4 ? 128 : 64, ph = spsm == PSMT4 ? 128 : spsm == PSMT8 || half ? 64 : 32;
    const std::uint32_t first = page_address(sbp, sbw, x, y, pw, ph);
    const std::uint32_t end = page_address(sbp, sbw, x + w - 1, y + h - 1, pw, ph) + 8192;
    ++g_transfer_serial;
    g_transfer_stale = false;
    if (!w || !h || x + w > 2048 || y + h > 2048 || end > kMemorySize) {
        gpu::download(g_memory);
        return;
    }
    const std::pair<std::uint32_t, std::uint32_t> range{first, end - first};
    if (queue::active() && std::find(g_seen_ranges.begin(), g_seen_ranges.end(), range) != g_seen_ranges.end()) {
        gpu::download_async(g_memory, first, end - first, g_transfer_serial);
        g_transfer_stale = true;
        g_stale_first = first;
        g_stale_bytes = end - first;
        return;
    }
    gpu::download(g_memory, first, end - first);
    g_seen_ranges.push_back(range);
    if (g_seen_ranges.size() > 8) g_seen_ranges.erase(g_seen_ranges.begin());
}
#endif

void exact_download() {
#ifdef PS2_GPU
    if (!g_transfer_stale) return;
    g_transfer_stale = false;
    if (!gpu::finish_download(g_transfer_serial)) gpu::download(g_memory, g_stale_first, g_stale_bytes);
#endif
}

void transfer_pixel(std::uint32_t value) {
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    const std::uint32_t dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    const std::uint32_t dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    const std::uint32_t rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    // Invalid PSM values can appear at the FMV/scene transition; ignore them.
    if (dpsm >= 0x40 || !g_transfer.active || !rrw) return;
    write_pixel(dpsm, dbp, dbw, (dsax + g_transfer.x) & 0x7FFu, (dsay + g_transfer.y) & 0x7FFu, value);
    if (++g_transfer.x >= rrw) {
        g_transfer.x = 0;
        if (++g_transfer.y >= rrh) g_transfer.active = false;
    }
}

std::uint8_t g_carry[4];
std::size_t g_carried = 0;

void feed_image(const std::uint8_t *data, std::size_t bytes) {
#ifdef PS2_GPU
    if (gpu_on() && (g_state.trxdir & 3u) == 0) gpu::image_data(data, bytes);
#endif
    // PS2_XFER_LOG: report host->local transfers into the CLUT page 0x160, to
    // find out what overwrites the particle palette.
    static const bool xfer_log = std::getenv("PS2_XFER_LOG") != nullptr;
    if (xfer_log && (g_state.trxdir & 3u) == 0) {
        const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
        const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
        if (dbp == 0x160u) {
            std::uint32_t w0 = 0, w1 = 0;
            if (bytes >= 4) std::memcpy(&w0, data, 4);
            if (bytes >= 8) std::memcpy(&w1, data + 4, 4);
            std::fprintf(stderr, "[xfer] f%llu dbp %04X dbw %u dpsm %02X dsax %u dsay %u rrw %u rrh %u bytes %zu w0 %08X w1 %08X\n",
                         static_cast<unsigned long long>(ps2::frame_count()), dbp,
                         static_cast<unsigned>(buf >> 48) & 0x3Fu, static_cast<unsigned>(buf >> 56) & 0x3Fu,
                         static_cast<unsigned>(pos >> 32) & 0x7FFu, static_cast<unsigned>(pos >> 48) & 0x7FFu,
                         static_cast<unsigned>(reg) & 0xFFFu, static_cast<unsigned>(reg >> 32) & 0xFFFu,
                         bytes, w0, w1);
        }
    }
    // With GSdx the runtime no longer rasterizes, but the FMV seam repair needs
    // the uploaded strip in the CPU shadow. Keep the shadow write when the
    // hardware backend is active (only the transferred region is touched).
    static const bool needs_shadow = std::getenv("PS2_FMV_SEAM_BAND") != nullptr ||
                                     (std::getenv("PS2_NO_FMV_REASSEMBLE") == nullptr &&
                                      std::getenv("PS2_NO_FMV_COMPOSITE") == nullptr);
    const bool capture = needs_shadow && gsdx_ipc::active() &&
        ps2::frame_count() <= g_fmv_capture_frame.load(std::memory_order_relaxed);
    if (!cpu_raster() && !capture) return;
    if (!g_transfer.active || (g_state.trxdir & 3u) != 0) return;
    const std::uint32_t psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    const std::uint32_t bits = bits_per_pixel(psm);
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && g_transfer.active; ++i) {
            g_carry[g_carried++] = data[i];
            if (g_carried == 3) {
                transfer_pixel(g_carry[0] | (g_carry[1] << 8) | (g_carry[2] << 16));
                g_carried = 0;
            }
        }
        return;
    }
    if (bits == 32 && (psm == PSMCT32 || psm == PSMZ32)) {
        // Fast path for the common 32-bit host->local transfer. The FMV strips
        // arrive as 16x16 PSMCT32 tiles; hoisting page_address out of the inner
        // loop removes a division per pixel. The address math is identical to
        // write_pixel(PSMCT32/PSMZ32), so the shadow stays bit-exact.
        const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
        const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
        const std::uint32_t dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
        const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
        const std::uint32_t dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
        const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
        const std::uint32_t rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
        if (!g_transfer.active || !rrw) return;
        const std::uint32_t(*offs)[64] = (psm == PSMZ32) ? g_offz32 : g_off32;
        std::size_t i = 0;
        const std::size_t pixels = bytes / 4;
        while (i < pixels && g_transfer.active) {
            const std::uint32_t x = (dsax + g_transfer.x) & 0x7FFu;
            const std::uint32_t y = (dsay + g_transfer.y) & 0x7FFu;
            const std::uint32_t chunk = std::min<std::uint32_t>(
                static_cast<std::uint32_t>(pixels - i), rrw - g_transfer.x);
            const std::uint32_t *off = offs[y & 31];
            if (((x & 63u) + chunk) <= 64u) {
                const std::uint32_t page = page_address(dbp, dbw, x, y, 64, 32);
                constexpr std::uint32_t mask = kMemorySize - 1u;
                const std::uint8_t *src = data + i * 4;
                for (std::uint32_t k = 0; k < chunk; ++k) {
                    std::uint32_t v;
                    std::memcpy(&v, src + k * 4, 4);
                    std::memcpy(g_memory + ((page + off[(x + k) & 63u]) & mask), &v, 4);
                }
            } else {
                for (std::uint32_t k = 0; k < chunk; ++k) {
                    const std::uint32_t xx = x + k;
                    std::uint32_t v;
                    std::memcpy(&v, data + (i + k) * 4, 4);
                    put<std::uint32_t>(page_address(dbp, dbw, xx, y, 64, 32) + off[xx & 63u], v);
                }
            }
            i += chunk;
            g_transfer.x += chunk;
            if (g_transfer.x >= rrw) {
                g_transfer.x = 0;
                if (++g_transfer.y >= rrh) g_transfer.active = false;
            }
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active; bit += bits) {
        std::uint32_t v = 0;
        if (bits == 4) v = (data[bit / 8] >> (bit & 4)) & 15u;
        else std::memcpy(&v, data + bit / 8, bits / 8);
        transfer_pixel(v);
    }
}

void local_copy() {
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t dir = static_cast<std::uint32_t>(pos >> 59) & 3u;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    // Ignore the bogus local-to-local move the game issues at the FMV/scene
    // transition; it would corrupt the CPU shadow and the GSdx texture cache.
    if (!rrw || !rrh || rrw > 2048 || rrh > 2048 ||
        spsm >= 0x40 || dpsm >= 0x40 ||
        ssax + rrw > 2048 || ssay + rrh > 2048 ||
        dsax + rrw > 2048 || dsay + rrh > 2048)
        return;
    static const bool xfer_log2 = std::getenv("PS2_XFER_LOG") != nullptr;
    if (xfer_log2 && (dbp == 0x160u || sbp == 0x160u))
        std::fprintf(stderr, "[xferl] f%llu sbp %04X dbp %04X spsm %02X dpsm %02X ssax %u ssay %u dsax %u dsay %u rrw %u rrh %u dir %u\n",
                     static_cast<unsigned long long>(ps2::frame_count()), sbp, dbp, spsm, dpsm, ssax, ssay, dsax, dsay, rrw, rrh, dir);
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(rrw) * rrh);
    for (std::uint32_t y = 0; y < rrh; ++y)
        for (std::uint32_t x = 0; x < rrw; ++x)
            pixels[y * rrw + x] = read_pixel(spsm, sbp, sbw, (ssax + x) & 0x7FFu, (ssay + y) & 0x7FFu);
    for (std::uint32_t y = 0; y < rrh; ++y) {
        const std::uint32_t sy = (dir & 2u) ? rrh - 1 - y : y;
        for (std::uint32_t x = 0; x < rrw; ++x) {
            const std::uint32_t sx = (dir & 1u) ? rrw - 1 - x : x;
            write_pixel(dpsm, dbp, dbw, (dsax + x) & 0x7FFu, (dsay + y) & 0x7FFu, pixels[sy * rrw + sx]);
        }
    }
}

void load_clut(std::uint64_t tex0) {
    const std::uint32_t cld = static_cast<std::uint32_t>(tex0 >> 61) & 7u;
    static std::uint32_t cbp0 = ~0u, cbp1 = ~0u;
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu;
    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp0 == cbp) return; cbp0 = cbp; break;
    case 5: if (cbp1 == cbp) return; cbp1 = cbp; break;
    default: return;
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t csa = static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu;
    const std::uint32_t tbp = static_cast<std::uint32_t>(tex0) & 0x3FFFu;
    const char *traceptr = g_env_trace_clut;
    const bool trace = traceptr && std::strtoul(traceptr, nullptr, 16) == tbp;
#ifdef PS2_GPU
    if (gpu_on()) gpu::load_clut(tex0, g_state.texclut);
#endif
    if (trace) std::fprintf(stderr, "[clut] tbp %04X cbp %04X psm %02X cpsm %u csm %u csa %u cld %u cpu %d\n",
                            tbp, cbp, psm, cpsm, csm, csa, cld, cpu_raster() ? 1 : 0);
    if (!cpu_raster()) return;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const std::uint32_t entries = eight ? 256u : 16u;
    const std::uint32_t texclut = static_cast<std::uint32_t>(g_state.texclut);
    for (std::uint32_t i = 0; i < entries; ++i) {
        std::uint32_t x, y;
        if (csm) {
            const std::uint32_t cbw = texclut & 0x3Fu, cou = (texclut >> 6) & 0x3Fu, cov = (texclut >> 12) & 0x3FFu;
            x = cou * 16 + i;
            y = cov;
            const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, cbw, x, y);
            const std::uint32_t slot = (csa * 16 + i) & 511u;
            g_state.clut[slot] = c;
            continue;
        }
        if (eight) {
            const std::uint32_t j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = j & 15u;
            y = j >> 4;
        } else {
            x = i & 7u;
            y = i >> 3;
        }
        const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, 1, x, y);
        const std::uint32_t slot = eight ? i : ((csa & 15u) * 16u + i) & 255u;
        g_state.clut[slot] = c;
    }
    // PS2_CLUT_POKE=<cbp_hex>,<e0>,<e1>,...: diagnostic that replaces the
    // palette at one CLUT block, to prove which palette a draw really uses.
    {
        static const char *const poke = std::getenv("PS2_CLUT_POKE");
        static std::uint32_t poke_cbp = ~0u, poke_e[16] = {};
        static bool poke_init = false;
        if (poke && !poke_init) {
            poke_init = true;
            char buf[512];
            std::snprintf(buf, sizeof buf, "%s", poke);
            char *save = nullptr;
            char *t = strtok_r(buf, ",", &save);
            if (t) poke_cbp = static_cast<std::uint32_t>(std::strtoul(t, nullptr, 16));
            for (int i = 0; i < 16 && (t = strtok_r(nullptr, ",", &save)); ++i)
                poke_e[i] = static_cast<std::uint32_t>(std::strtoul(t, nullptr, 16));
        }
        if (poke && poke_cbp == cbp) {
            for (std::uint32_t i = 0; i < 16; ++i)
                g_state.clut[eight ? i : ((csa & 15u) * 16u + i) & 255u] = poke_e[i];
        }
    }
    if (trace) {
        std::fprintf(stderr, "[clut] data:");
        for (std::uint32_t i = 0; i < entries; ++i) std::fprintf(stderr, " %08X", g_state.clut[eight ? i : ((csa & 15u) * 16u + i) & 255u]);
        std::fprintf(stderr, "\n");
    }
}

}

std::uint8_t *memory() { return g_memory; }

void swizzle_tables(std::vector<std::uint32_t> &out) {
    out.clear();
    for (auto &row : g_off32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off8) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off4) out.insert(out.end(), std::begin(row), std::end(row));
}

std::uint32_t address32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    return wrap(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
}

std::uint32_t read_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    switch (psm) {
    case PSMCT32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    case PSMCT24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMZ32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]);
    case PSMZ24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMCT16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63]);
    case PSMCT16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63]);
    case PSMZ16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63]);
    case PSMZ16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63]);
    case PSMT8: return get<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127]);
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint8_t b = get<std::uint8_t>(page_address(bp, bw, x, y, 128, 128) + n / 2);
        return (n & 1u) ? b >> 4 : b & 15u;
    }
    case PSMT8H: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24;
    case PSMT4HL: return (get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24) & 15u;
    case PSMT4HH: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 28;
    default: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    }
}

// Decode a texel the way the rasterizer does: PSMT4/PSMT8 return an index
// from read_pixel, so the current CLUT (loaded from TEX0) must be applied
// before writing a PPM. CT16 is expanded to RGB; CT32/24 pass through.
// Read a CLUT entry directly from VRAM using TEX0/TEXCLUT. This matches
// load_clut() but does not depend on CLD/early-out state, so texture dumps at
// any point decode PSMT4/PSMT8 correctly.
std::uint32_t clut_color(const Context &c, std::uint32_t index, bool eight) {
    const std::uint32_t cbp = static_cast<std::uint32_t>((c.tex0 >> 37) & 0x3FFFu);
    const std::uint32_t cpsm = static_cast<std::uint32_t>((c.tex0 >> 51) & 0xFu);
    const std::uint32_t csm = static_cast<std::uint32_t>((c.tex0 >> 55) & 1u);
    const std::uint32_t csa = static_cast<std::uint32_t>((c.tex0 >> 56) & 0x1Fu);
    const std::uint32_t texclut = static_cast<std::uint32_t>(g_state.texclut);
    std::uint32_t x, y, bw = 1;
    if (csm) {
        bw = texclut & 0x3Fu;
        x = ((texclut >> 6) & 0x3Fu) * 16u + index;
        y = (texclut >> 12) & 0x3FFu;
    } else if (eight) {
        const std::uint32_t j = (index & ~0x18u) | ((index & 0x08u) << 1) | ((index & 0x10u) >> 1);
        x = j & 15u;
        y = j >> 4;
    } else {
        x = index & 7u;
        y = index >> 3;
    }
    (void)csa;
    return read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, bw, x, y);
}

std::uint32_t texel_rgb(const Context &c, std::uint32_t psm, std::uint32_t bp,
                        std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    const std::uint32_t v = read_pixel(psm, bp, bw, x, y);
    switch (psm) {
    case PSMT4:
    case PSMT4HL:
    case PSMT4HH:
        return clut_color(c, v & 15u, false);
    case PSMT8:
    case PSMT8H:
        return clut_color(c, v & 255u, true);
    case PSMCT16:
    case PSMCT16S: {
        const std::uint32_t r = ((v & 31u) * 255u) / 31u;
        const std::uint32_t g = (((v >> 5) & 31u) * 255u) / 31u;
        const std::uint32_t b = (((v >> 10) & 31u) * 255u) / 31u;
        const std::uint32_t a = (v & 0x8000u) ? 0xFFu : 0xFFu;  // CT16 alpha bit
        return r | (g << 8) | (b << 16) | (a << 24);
    }
    case PSMCT24:
    case PSMZ24:
        return (v & 0xFFFFFFu) | 0xFF000000u;
    default:
        return v;
    }
}

// Write a texture as PPM (RGB) or PAM (RGBA). PAM keeps the alpha channel, so
// black glyphs/transparent backgrounds can be edited in an image editor.
void write_texture_dump(const Context &c, const char *path, std::uint32_t psm,
                        std::uint32_t tbp, std::uint32_t bw, unsigned w, unsigned h,
                        bool rgba) {
    std::FILE *f = std::fopen(path, "wb");
    if (!f) return;
    if (rgba) {
        std::fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\n"
                        "TUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
    } else {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    }
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const std::uint32_t px = texel_rgb(c, psm, tbp, bw, x, y);
            const std::uint8_t rgb[4] = {static_cast<std::uint8_t>(px),
                                         static_cast<std::uint8_t>(px >> 8),
                                         static_cast<std::uint8_t>(px >> 16),
                                         static_cast<std::uint8_t>(px >> 24)};
            std::fwrite(rgb, 1, rgba ? 4 : 3, f);
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[texdump] %s tbp %04X psm %02X bw %u %ux%u%s\n", path, tbp, psm, bw, w, h,
                 rgba ? " rgba" : "");
}

std::string rgba_path(std::string path) {
    const auto dot = path.find_last_of('.');
    if (dot != std::string::npos) path.resize(dot);
    return path + ".pam";
}

void write_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t value) {
    switch (psm) {
    case PSMCT32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    case PSMZ32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63], value); break;
    case PSMCT24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMZ24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMCT16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMCT16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMT8: put<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127], static_cast<std::uint8_t>(value)); break;
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint32_t a = page_address(bp, bw, x, y, 128, 128) + n / 2;
        std::uint8_t b = get<std::uint8_t>(a);
        b = (n & 1u) ? static_cast<std::uint8_t>((b & 0x0Fu) | ((value & 15u) << 4)) : static_cast<std::uint8_t>((b & 0xF0u) | (value & 15u));
        put<std::uint8_t>(a, b);
        break;
    }
    case PSMT8H: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x00FFFFFFu) | (value << 24));
        break;
    }
    case PSMT4HL: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xF0FFFFFFu) | ((value & 15u) << 24));
        break;
    }
    case PSMT4HH: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x0FFFFFFFu) | ((value & 15u) << 28));
        break;
    }
    default: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    }
}

// ---------------------------------------------------------------------------
// FMV seam repair (native edge band, 3x frame preserved)
//
// The player uploads each 512x448 frame as eight 64x512 PSMCT32 strips to the
// same TBP0 and draws them one at a time. At >1x the last column of each strip
// is clamped and the two sides of the strip boundary no longer blend, leaving a
// visible 1-8px step/line. The strips are not available at the same time, so
// the sampler cannot blend across the boundary.
//
// We save 8 native columns on each side of every seam while the strip is still
// in VRAM, then replace a feathered band around each seam with the native
// gradient (sampled from those columns). The rest of the frame keeps the
// configured 3x/4x/6x render; the cost is ~0.5-1 ms per FMV frame.
//
// Opt-out: PS2_NO_FMV_COMPOSITE=1.
// Debug:   PS2_FMV_COMPOSITE_DBG=1.
constexpr int kFmvW = 512;
constexpr int kFmvH = 448;
constexpr int kFmvEdge = 8;
std::mutex g_fmv_mutex;
std::uint32_t g_fmv_seam[8][kFmvEdge * 2][kFmvH];
std::uint32_t g_fmv_strip_mask = 0;
bool g_fmv_ready = false;
std::uint64_t g_fmv_image_frame = ~0ull;
// Opt-in GSdx suppression of the game's strip uploads/draws while the
// reassembled texture is drawn on top.
std::atomic<bool> g_fmv_suppress_on{false};
std::atomic<std::uint64_t> g_fmv_last_seen_frame{~0ull};

constexpr std::uint32_t kFmvScratchBpDefault = 0x2000;
std::atomic<bool> g_fmv_scratch_dead{false};
// The synthetic 512x512 texture owns 0x1000 VRAM blocks. The game changes its
// framebuffer/Z-buffer addresses between scenes, so a fixed 0x2000 eventually
// overlaps an active buffer; we then used to drop suppression and the game's
// strips reappeared with vertical lines. Keep a movable scratch instead.
std::atomic<std::uint32_t> g_fmv_scratch_bp{kFmvScratchBpDefault};
std::uint32_t fmv_scratch_override() {
    static const std::uint32_t bp = [] {
        if (const char *sc = std::getenv("PS2_GS_FMV_SCRATCH"))
            return static_cast<std::uint32_t>(std::strtoul(sc, nullptr, 16));
        return 0xFFFFFFFFu;
    }();
    return bp;
}
std::uint32_t fmv_scratch_bp() {
    const std::uint32_t fixed = fmv_scratch_override();
    return fixed != 0xFFFFFFFFu ? fixed : g_fmv_scratch_bp.load(std::memory_order_relaxed);
}

// The synthetic FMV texture is written into the game's VRAM. The game keeps
// small, persistent data there too (palettes/CLUTs, e.g. the particle smoke
// palette), and does not re-upload it after a movie. Save the region the
// synthetic texture will overwrite and put it back when the movie ends, so an
// FMV cannot leave a palette permanently replaced by movie pixels.
// Opt-out: PS2_NO_FMV_SCRATCH_RESTORE=1.
std::mutex g_fmv_save_mutex;
std::vector<std::uint8_t> g_fmv_saved;
std::uint32_t g_fmv_saved_bp = 0xFFFFFFFFu;
constexpr std::uint32_t kFmvScratchBytes = 512u * 512u * 4u;

static void fmv_save_scratch(std::uint32_t bp) {
    static const bool enable = std::getenv("PS2_NO_FMV_SCRATCH_RESTORE") == nullptr;
    if (!enable) return;
    std::lock_guard lock(g_fmv_save_mutex);
    if (g_fmv_saved_bp == bp) return;
    const std::size_t off = static_cast<std::size_t>(bp & 0x3FFFu) * 256u;
    if (off + kFmvScratchBytes > kMemorySize) { g_fmv_saved_bp = 0xFFFFFFFFu; g_fmv_saved.clear(); return; }
    g_fmv_saved.resize(kFmvScratchBytes);
    if (gsdx_ipc::active()) {
        std::vector<std::uint8_t> all;
        if (!gsdx_ipc::fetch_vram(all) || all.size() != kMemorySize) {
            g_fmv_saved_bp = 0xFFFFFFFFu; g_fmv_saved.clear(); return;
        }
        std::memcpy(g_fmv_saved.data(), all.data() + off, kFmvScratchBytes);
    } else {
        std::memcpy(g_fmv_saved.data(), g_memory + off, kFmvScratchBytes);
    }
    g_fmv_saved_bp = bp;
    if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
        std::fprintf(stderr, "[fmvsave] f%llu scratch %04X saved (%u bytes)\n",
                     static_cast<unsigned long long>(ps2::frame_count()), bp, kFmvScratchBytes);
}

static void fmv_restore_scratch() {
    std::lock_guard lock(g_fmv_save_mutex);
    if (g_fmv_saved_bp == 0xFFFFFFFFu || g_fmv_saved.size() != kFmvScratchBytes) return;
    const std::size_t off = static_cast<std::size_t>(g_fmv_saved_bp & 0x3FFFu) * 256u;
    if (gsdx_ipc::active()) {
        std::vector<std::uint8_t> all;
        if (gsdx_ipc::fetch_vram(all) && all.size() == kMemorySize) {
            std::memcpy(all.data() + off, g_fmv_saved.data(), kFmvScratchBytes);
            gsdx_ipc::send_vram(all.data(), static_cast<std::uint32_t>(all.size()));
        }
    } else {
        std::memcpy(g_memory + off, g_fmv_saved.data(), kFmvScratchBytes);
    }
    if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
        std::fprintf(stderr, "[fmvrestore] f%llu scratch %04X restored\n",
                     static_cast<unsigned long long>(ps2::frame_count()), g_fmv_saved_bp);
    g_fmv_saved_bp = 0xFFFFFFFFu;
    g_fmv_saved.clear();
}
std::uint64_t g_fmv_tex0 = 0;
std::uint32_t g_fmv_prim = 0;
std::uint64_t g_fmv_rgbaq = 0;
struct FmvVert { std::uint32_t uv; std::uint32_t xyz; };
FmvVert g_fmv_verts[8][2];
std::vector<std::uint32_t> g_fmv_raster; // 512x448 raster-order pixels for the upload
// PS2_FMV_TIME diagnostic: per-frame cost of the reassembly/upload.
struct FmvTime {
    bool enabled = std::getenv("PS2_FMV_TIME") != nullptr;
    std::uint32_t frames = 0;
    double read_ms = 0, send_ms = 0, read_max = 0, send_max = 0, frame_read = 0;
};
FmvTime g_fmv_time;

static void fmv_put64(std::vector<std::uint8_t> &v, std::uint64_t x) {
    const std::uint8_t *p = reinterpret_cast<const std::uint8_t *>(&x);
    v.insert(v.end(), p, p + 8);
}
static void fmv_tag(std::vector<std::uint8_t> &v, std::uint64_t w0, std::uint64_t w1) {
    fmv_put64(v, w0);
    fmv_put64(v, w1);
}

// Copy one 64x448 strip from the game's TBP0 into the 512-wide combined
// texture in GSdx VRAM (local-to-local move). This uses the GS's own memory
// layout, so no host image data/order is involved.
static void fmv_send_local_copy(int n, std::uint32_t sbp, std::uint32_t dbp) {
    std::vector<std::uint8_t> pkt;
    pkt.reserve(128);
    const std::uint64_t bitblt = (static_cast<std::uint64_t>(sbp) & 0x3FFFu) |
                                 (1ull << 16) | (0ull << 24) |
                                 ((static_cast<std::uint64_t>(dbp) & 0x3FFFu) << 32) |
                                 (8ull << 48) | (0ull << 56);
    const std::uint64_t trxpos = (static_cast<std::uint64_t>(n * 64) & 0x7FFu) << 32;
    const std::uint64_t trxreg = 64ull | (448ull << 32);
    fmv_tag(pkt, 4ull | (1ull << 15) | (0ull << 58) | (1ull << 60), 0x0Eull);
    fmv_put64(pkt, bitblt);  fmv_put64(pkt, 0x50);
    fmv_put64(pkt, trxpos);  fmv_put64(pkt, 0x51);
    fmv_put64(pkt, trxreg);  fmv_put64(pkt, 0x52);
    fmv_put64(pkt, 2);       fmv_put64(pkt, 0x53);
    gsdx_ipc::send_gif_atomic(1, pkt.data(), static_cast<std::uint32_t>(pkt.size() / 16u));
}

// Draw the eight strip sub-rects from the combined texture. The bilinear tap at
// each boundary reads the neighbouring strip from the same texture, so the
// seam disappears at the configured 3x/4x/6x internal resolution.
static void fmv_send_combined(std::uint32_t scratch_bp) {
    // Keep a copy of the game data this synthetic texture is about to cover.
    fmv_save_scratch(scratch_bp);
    // Direct local-memory upload: skips the 917 KB GIF packet stream (which the
    // GS had to parse and swizzle packet by packet every video frame).
    gsdx_ipc::send_image(scratch_bp, 8, kFmvW, kFmvH,
                         reinterpret_cast<const std::uint8_t *>(g_fmv_raster.data()),
                         static_cast<std::uint32_t>(g_fmv_raster.size() * sizeof(std::uint32_t)));
    const std::uint64_t tex0 = (g_fmv_tex0 & ~(0x3FFFull | (0x3Full << 14) | (0xFull << 26) | (0xFull << 30))) |
                               (scratch_bp & 0x3FFFu) | (8ull << 14) | (9ull << 26) | (9ull << 30);
    const std::uint64_t prim = g_fmv_prim ? g_fmv_prim : 0x116ull;
    std::vector<std::uint8_t> draw;
    draw.reserve(512);
    // Four registers (TEX0, PRIM, RGBAQ, NOP) keeps the tag data 16-byte
    // aligned; a 3-register list makes the GS parser skip the next tag.
    fmv_tag(draw, 1ull | (1ull << 15) | (1ull << 58) | (4ull << 60), 0x06ull | (0x00ull << 4) | (0x01ull << 8) | (0x0Full << 12));
    fmv_put64(draw, tex0);
    fmv_put64(draw, prim);
    fmv_put64(draw, g_fmv_rgbaq);
    fmv_put64(draw, 0);
    fmv_tag(draw, 8ull | (1ull << 15) | (1ull << 58) | (4ull << 60), 0x03ull | (0x05ull << 4) | (0x03ull << 8) | (0x05ull << 12));
    for (int n = 0; n < 8; n++) {
        for (int k = 0; k < 2; k++) {
            const std::uint32_t u = (g_fmv_verts[n][k].uv & 0xFFFFu) + static_cast<std::uint32_t>(n * 1024);
            const std::uint32_t v = (g_fmv_verts[n][k].uv >> 16) & 0xFFFFu;
            fmv_put64(draw, (u & 0x3FFFu) | ((v & 0x3FFFu) << 16));
            fmv_put64(draw, g_fmv_verts[n][k].xyz);
        }
    }
    gsdx_ipc::send_gif_atomic(1, draw.data(), static_cast<std::uint32_t>(draw.size() / 16u));
    gsdx_ipc::flush();
    if (std::getenv("PS2_FMV_COMPOSITE_DBG")) {
        static bool dumped = false;
        if (!dumped) {
            dumped = true;
            std::vector<std::uint8_t> vram;
            if (gsdx_ipc::fetch_vram(vram) && vram.size() == kMemorySize) {
                std::vector<std::uint8_t> save(g_memory, g_memory + kMemorySize);
                std::memcpy(g_memory, vram.data(), kMemorySize);
                if (std::FILE *f = std::fopen(ps2::debug::path("scratch_gsdx.ppm").c_str(), "wb")) {
                    std::fprintf(f, "P6\n%d %d\n255\n", kFmvW, kFmvH);
                    for (int yy = 0; yy < kFmvH; yy++)
                        for (int xx = 0; xx < kFmvW; xx++) {
                            const std::uint32_t c = read_pixel(PSMCT32, scratch_bp, 8, static_cast<std::uint32_t>(xx), static_cast<std::uint32_t>(yy));
                            const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
                            std::fwrite(px, 1, 3, f);
                        }
                    std::fclose(f);
                }
                std::memcpy(g_memory, save.data(), kMemorySize);
            }
        }
    }
}

void fmv_store_strip(const State &s) {
    if (!gsdx_ipc::active()) return;
    if (s.count < 2) return;
    const Context &c = s.ctx[(s.prim >> 9) & 1u];
    const std::uint64_t t0 = c.tex0;
    if (((t0 >> 14) & 0x3Fu) != 1u || ((t0 >> 20) & 0x3Fu) != 0u ||
        ((t0 >> 26) & 0xFu) != 6u || ((t0 >> 30) & 0xFu) != 9u)
        return;
    const std::uint32_t tbp = static_cast<std::uint32_t>(t0 & 0x3FFFu);
    if (tbp == 0) return;
    const Vertex &a = s.queue[0], &b = s.queue[1];
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu);
    const int x0 = (static_cast<int>(std::min(a.x, b.x)) - ofx) / 16;
    const int n = (x0 + 32) / 64;
    if (n < 0 || n > 7) return;
    if (std::abs(static_cast<int>(b.x) - static_cast<int>(a.x)) != 1024) return;

    static const bool reassemble = std::getenv("PS2_NO_FMV_REASSEMBLE") == nullptr &&
                                   std::getenv("PS2_NO_FMV_COMPOSITE") == nullptr;
    static const bool band = std::getenv("PS2_FMV_SEAM_BAND") != nullptr;
    if (!reassemble && !band) return;
    const std::uint32_t scratch_bp = fmv_scratch_bp();
    if (reassemble && g_fmv_scratch_dead.load(std::memory_order_relaxed)) return;
    if (reassemble) {
        // The synthetic texture is 512x512 in the texture cache (TEX0 TH=9),
        // so it owns 0x1000 VRAM blocks. Never upload/draw it on top of the
        // game's active framebuffer or Z-buffer: at the FMV end the game can
        // move a 640-wide buffer into 0x1C00/0x2000, which overlaps the
        // scratch and used to cause the dark frame / native-resolution
        // fallback at the transition. When that happens, keep the game's own
        // strips and turn the suppression off.
        const std::uint32_t fbp = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) << 5;
        const std::uint32_t fbw = (static_cast<std::uint32_t>(c.frame) >> 16) & 0x3Fu;
        const std::uint32_t zbp = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) << 5;
        const std::uint32_t zbw = (static_cast<std::uint32_t>(c.zbuf) >> 16) & 0x3Fu;
        constexpr std::uint32_t kScratchBlocks = 512u * 512u * 4u / 256u;
        constexpr std::uint32_t kStripBlocks = 64u * 512u * 4u / 256u;
        const std::uint32_t fb_blocks = std::max(1u, fbw) * 512u;
        const std::uint32_t zb_blocks = std::max(1u, zbw) * 512u;
        const auto overlaps = [](std::uint32_t a, std::uint32_t alen, std::uint32_t b, std::uint32_t blen) {
            return a < b + blen && b < a + alen;
        };
        // Keep the synthetic texture off the framebuffer, the FMV strip source
        // and the active display buffer. The Z-buffer is intentionally not
        // checked: the FMV covers the screen and the game clears/redraws depth
        // afterwards, so overwriting it does not show up as lines.
        const auto blocked = [&](std::uint32_t bp) {
            if (overlaps(bp, kScratchBlocks, fbp, fb_blocks)) return true;
            if (overlaps(bp, kScratchBlocks, tbp, kStripBlocks)) return true;
            const DisplayRegs dr = display_regs();
            const int circuit = (dr.pmode & 2u) ? 1 : (dr.pmode & 1u) ? 0 : -1;
            if (circuit >= 0) {
                const std::uint32_t dfbp = (static_cast<std::uint32_t>(dr.dispfb[circuit]) & 0x1FFu) << 5;
                const std::uint32_t dfbw = (static_cast<std::uint32_t>(dr.dispfb[circuit]) >> 9) & 0x3Fu;
                if (overlaps(bp, kScratchBlocks, dfbp, std::max(1u, dfbw) * 512u)) return true;
            }
            return false;
        };
        const bool scratch_fixed = fmv_scratch_override() != 0xFFFFFFFFu;
        if (!scratch_fixed && blocked(scratch_bp)) {
            std::uint32_t chosen = 0;
            for (const std::uint32_t candidate : {0x2000u, 0x1000u, 0x0000u}) {
                if (!blocked(candidate)) { chosen = candidate; break; }
            }
            if (chosen && chosen != scratch_bp) {
                g_fmv_scratch_bp.store(chosen, std::memory_order_relaxed);
                if (g_fmv_suppress_on.exchange(false, std::memory_order_relaxed))
                    gsdx_ipc::set_fmv_suppression(false, 0);
                // Purge the old synthetic texture; the next strips rebuild the
                // frame in the new scratch.
                gsdx_ipc::fmv_end();
                fmv_restore_scratch();
                std::lock_guard lock(g_fmv_mutex);
                g_fmv_strip_mask = 0;
                g_fmv_ready = false;
                if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
                    std::fprintf(stderr, "[fmvscratch] f%llu %04X -> %04X (frame %04X/%u zbuf %04X/%u)\n",
                                 static_cast<unsigned long long>(ps2::frame_count()), scratch_bp, chosen,
                                 fbp, fbw, zbp, zbw);
                return;
            }
            if (!chosen) {
                if (g_fmv_suppress_on.exchange(false, std::memory_order_relaxed))
                    gsdx_ipc::set_fmv_suppression(false, 0);
                fmv_restore_scratch();
                if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
                    std::fprintf(stderr, "[fmvscratch] f%llu no free scratch (frame %04X/%u zbuf %04X/%u); game strips\n",
                                 static_cast<unsigned long long>(ps2::frame_count()), fbp, fbw, zbp, zbw);
                return;
            }
        }
    }
    std::lock_guard lock(g_fmv_mutex);
    if (n == 0) g_fmv_strip_mask = 0;
    g_fmv_last_seen_frame.store(ps2::frame_count(), std::memory_order_relaxed);
    static const bool allow_suppress = std::getenv("PS2_NO_FMV_SUPPRESS") == nullptr;
    if (reassemble && allow_suppress && !g_fmv_suppress_on.load(std::memory_order_relaxed)) {
        gsdx_ipc::set_fmv_suppression(true, tbp);
        g_fmv_suppress_on.store(true, std::memory_order_relaxed);
    }
    if (reassemble) {
        g_fmv_tex0 = t0;
        g_fmv_prim = static_cast<std::uint32_t>(s.prim);
        g_fmv_rgbaq = s.rgbaq;
        if (std::getenv("PS2_FMV_DBG")) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[fmvdbg] prim=%08X rgbaq=%016llX t0=%016llX\n",
                             g_fmv_prim, static_cast<unsigned long long>(g_fmv_rgbaq),
                             static_cast<unsigned long long>(t0));
            }
        }
        const Vertex &a = s.queue[0], &b = s.queue[1];
        g_fmv_verts[n][0].uv = (a.u & 0x3FFFu) | ((a.v & 0x3FFFu) << 16);
        g_fmv_verts[n][0].xyz = (a.x & 0xFFFFu) | ((a.y & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(a.z) << 32);
        g_fmv_verts[n][1].uv = (b.u & 0x3FFFu) | ((b.v & 0x3FFFu) << 16);
        g_fmv_verts[n][1].xyz = (b.x & 0xFFFFu) | ((b.y & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(b.z) << 32);
        if (g_fmv_raster.size() != static_cast<std::size_t>(kFmvW) * kFmvH)
            g_fmv_raster.assign(static_cast<std::size_t>(kFmvW) * kFmvH, 0xFF000000u);
        const auto rt0 = std::chrono::steady_clock::now();
        // PSMCT32, TBW=1: page_address depends only on y (x < 64), so hoist it
        // and copy straight from the shadow instead of calling read_pixel for
        // every pixel (the FMV strip path runs 8 times per video frame).
        constexpr std::uint32_t mask = kMemorySize - 1u;
        const std::uint32_t base_page = tbp * 256u;
        for (int y = 0; y < kFmvH; y++) {
            const std::uint32_t page = (base_page + (static_cast<std::uint32_t>(y) >> 5) * 8192u) & mask;
            const std::uint32_t *off = g_off32[y & 31];
            std::uint32_t *dst = g_fmv_raster.data() + static_cast<std::size_t>(y) * kFmvW + n * 64;
            for (int x = 0; x < 64; x++) {
                std::uint32_t v;
                std::memcpy(&v, g_memory + ((page + off[x]) & mask), 4);
                dst[x] = v | 0xFF000000u;
            }
        }
        if (g_fmv_time.enabled) {
            const double rd = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rt0).count();
            g_fmv_time.read_ms += rd;
            g_fmv_time.frame_read += rd;
        }
    }
    if (!reassemble) for (int c = 0; c < kFmvEdge; c++) {
        for (int y = 0; y < kFmvH; y++) {
            const std::uint32_t first = read_pixel(PSMCT32, tbp, 1, static_cast<std::uint32_t>(c), static_cast<std::uint32_t>(y)) | 0xFF000000u;
            const std::uint32_t last = read_pixel(PSMCT32, tbp, 1, static_cast<std::uint32_t>(56 + c), static_cast<std::uint32_t>(y)) | 0xFF000000u;
            if (n >= 1) g_fmv_seam[n][kFmvEdge + c][y] = first;
            if (n <= 6) g_fmv_seam[n + 1][c][y] = last;
        }
    }
    g_fmv_strip_mask |= 1u << n;
    if (g_fmv_strip_mask == 0xFFu) {
        g_fmv_image_frame = ps2::frame_count();
        g_fmv_ready = true;
        if (reassemble) {
            static const bool hash_on = std::getenv("PS2_FMV_HASH") != nullptr;
            if (hash_on) {
                std::uint64_t h = 1469598103934665603ull;
                for (std::size_t i = 0; i < g_fmv_raster.size(); i += 97)
                    h = (h ^ g_fmv_raster[i]) * 1099511628211ull;
                static std::uint64_t prev = 0, same = 0, total = 0;
                ++total;
                if (h == prev) ++same;
                prev = h;
                if (total % 60 == 0)
                    std::fprintf(stderr, "[fmvhash] %llu/%llu identical\n",
                                 static_cast<unsigned long long>(same), static_cast<unsigned long long>(total));
            }
            const auto st0 = std::chrono::steady_clock::now();
            fmv_send_combined(scratch_bp);
            if (g_fmv_time.enabled) {
                const double send = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st0).count();
                g_fmv_time.send_ms += send;
                g_fmv_time.send_max = std::max(g_fmv_time.send_max, send);
                g_fmv_time.read_max = std::max(g_fmv_time.read_max, g_fmv_time.frame_read);
                g_fmv_time.frame_read = 0;
                if (++g_fmv_time.frames >= 30) {
                    std::fprintf(stderr, "[fmvtime] read %.2f ms (max %.2f) send %.2f ms (max %.2f) over %u frames\n",
                                 g_fmv_time.read_ms / g_fmv_time.frames, g_fmv_time.read_max,
                                 g_fmv_time.send_ms / g_fmv_time.frames, g_fmv_time.send_max,
                                 g_fmv_time.frames);
                    g_fmv_time.frames = 0;
                    g_fmv_time.read_ms = g_fmv_time.send_ms = 0;
                    g_fmv_time.read_max = g_fmv_time.send_max = 0;
                }
            }
        }
        if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
            std::fprintf(stderr, "[fmvcomp] frame %llu complete%s\n",
                         static_cast<unsigned long long>(g_fmv_image_frame), reassemble ? " reassembled" : "");
    }
}

void fmv_new_movie() {
    g_fmv_scratch_dead.store(false, std::memory_order_relaxed);
    if (g_fmv_suppress_on.exchange(false, std::memory_order_relaxed))
        gsdx_ipc::set_fmv_suppression(false, 0);
    gsdx_ipc::fmv_end();
    fmv_restore_scratch();
    g_fmv_last_seen_frame.store(~0ull, std::memory_order_relaxed);
    std::lock_guard lock(g_fmv_mutex);
    g_fmv_strip_mask = 0;
    g_fmv_ready = false;
}

static void fmv_repair_seams(std::vector<std::uint32_t> &rgba, std::uint32_t w, std::uint32_t h) {
    static const bool disabled = std::getenv("PS2_NO_FMV_COMPOSITE") != nullptr;
    static const bool band = std::getenv("PS2_FMV_SEAM_BAND") != nullptr;
    if (disabled || !band || !w || !h || w > 4096 || h > 4096) return;
    if (rgba.size() != static_cast<std::size_t>(w) * h) return;
    const bool dbg = std::getenv("PS2_FMV_COMPOSITE_DBG") != nullptr;
    const auto t0 = std::chrono::steady_clock::now();

    std::vector<std::uint32_t> img;
    {
        std::lock_guard lock(g_fmv_mutex);
        if (!g_fmv_ready || g_fmv_raster.size() != static_cast<std::size_t>(kFmvW) * kFmvH) return;
        const std::uint64_t f = ps2::frame_count();
        if (g_fmv_image_frame == ~0ull || f < g_fmv_image_frame || f - g_fmv_image_frame > 2) return;
        img = g_fmv_raster;
    }

    std::vector<int> sy(h), sy1(h), fy(h);
    for (std::uint32_t y = 0; y < h; y++) {
        const float s = (static_cast<float>(y) + 0.5f) * static_cast<float>(kFmvH) / static_cast<float>(h) - 0.5f;
        int i = static_cast<int>(std::floor(s));
        float fr = s - static_cast<float>(i);
        if (i < 0) { i = 0; fr = 0.0f; }
        if (i >= kFmvH - 1) { i = kFmvH - 1; fr = 0.0f; }
        sy[y] = i;
        sy1[y] = std::min(i + 1, kFmvH - 1);
        fy[y] = static_cast<int>(fr * 256.0f + 0.5f);
    }
    const auto mix = [](std::uint32_t a, std::uint32_t b, int f) {
        const std::uint32_t r = ((a & 0xFFu) * (256 - f) + (b & 0xFFu) * f) >> 8;
        const std::uint32_t g = (((a >> 8) & 0xFFu) * (256 - f) + ((b >> 8) & 0xFFu) * f) >> 8;
        const std::uint32_t bl = (((a >> 16) & 0xFFu) * (256 - f) + ((b >> 16) & 0xFFu) * f) >> 8;
        return r | (g << 8) | (bl << 16) | 0xFF000000u;
    };

    const int radius = std::max(6, static_cast<int>((static_cast<std::uint64_t>(8) * w) / kFmvW));
    const int core = std::max(2, radius / 3);
    std::uint32_t patched = 0;
    for (int n = 1; n < 8; n++) {
        const int xb = static_cast<int>((static_cast<std::uint64_t>(n) * w) / 8u);
        for (int x = xb - radius; x <= xb + radius; x++) {
            if (x < 0 || x >= static_cast<int>(w)) continue;
            const int dx = std::abs(x - xb);
            int alpha = 256;
            if (dx > core) {
                if (dx >= radius) continue;
                alpha = ((radius - dx) * 256) / std::max(1, radius - core);
            }
            const float sxf = (static_cast<float>(x) + 0.5f) * static_cast<float>(kFmvW) / static_cast<float>(w) - 0.5f;
            int ix = static_cast<int>(std::floor(sxf));
            float fx = sxf - static_cast<float>(ix);
            if (ix < 0) { ix = 0; fx = 0.0f; }
            if (ix >= kFmvW - 1) { ix = kFmvW - 1; fx = 0.0f; }
            const int ix1 = std::min(ix + 1, kFmvW - 1);
            const int fxi = static_cast<int>(fx * 256.0f + 0.5f);
            for (std::uint32_t y = 0; y < h; y++) {
                const int y0 = sy[y], y1 = sy1[y], fyy = fy[y];
                const std::uint32_t top = mix(img[static_cast<std::size_t>(y0) * kFmvW + ix], img[static_cast<std::size_t>(y0) * kFmvW + ix1], fxi);
                const std::uint32_t bot = mix(img[static_cast<std::size_t>(y1) * kFmvW + ix], img[static_cast<std::size_t>(y1) * kFmvW + ix1], fxi);
                const std::uint32_t native = mix(top, bot, fyy);
                const std::size_t o = static_cast<std::size_t>(y) * w + x;
                rgba[o] = (alpha >= 256) ? native : mix(rgba[o], native, alpha);
            }
            patched++;
        }
    }
    if (dbg) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "[fmvcomp] seam band %ux%u %u cols core=%d radius=%d %.2f ms\n",
                     w, h, patched, core, radius, ms);
    }
}

void init() {
    static bool built = false;
    if (built) return;
    build_tables();
    built = true;
#ifndef __EMSCRIPTEN__
    if (gsdx_ipc::wanted()) {
        gsdx_ipc::Config cfg;
        cfg.out_width = g_options.out_width;
        cfg.out_height = g_options.out_height;
        cfg.widescreen = g_options.widescreen;
        cfg.filter = g_options.filter < 0 ? 2 : g_options.filter == 0 ? 0 : 1;
        cfg.aniso = g_options.aniso;
        gsdx_ipc::start(cfg);
    }
#endif
#ifdef PS2_GPU
    const char *backend = std::getenv("PS2_GS");
    const gpu::Mode wanted = !backend || std::strcmp(backend, "gpu") == 0 ? gpu::Mode::primary : std::strcmp(backend, "both") == 0 ? gpu::Mode::mirror : gpu::Mode::off;
    if (wanted != gpu::Mode::off && !gpu::init(wanted)) std::fprintf(stderr, "[gs] WebGPU unavailable, using the software renderer\n");
#endif
}

void render_reset() {
    gsdx_ipc::send_reset();
    g_fmv_capture_frame.store(0, std::memory_order_relaxed);
#ifdef PS2_GPU
    g_seen_ranges.clear();
    g_transfer_stale = false;
#endif
    init();
    std::memset(&g_state, 0, sizeof g_state);
    std::memset(g_memory, 0, sizeof g_memory);
    ++g_setup_generation;
    g_transfer = Transfer{};
    g_primitives = 0;
    raster::reset();
}

void reset() {
    if (g_fmv_suppress_on.load(std::memory_order_relaxed)) {
        gsdx_ipc::set_fmv_suppression(false, 0);
        g_fmv_suppress_on.store(false, std::memory_order_relaxed);
    }
    fmv_restore_scratch();
    g_fmv_last_seen_frame.store(~0ull, std::memory_order_relaxed);
    g_shadow = DownloadKey{};
    {
        std::lock_guard lock(g_cache_mutex);
        g_download_cache.clear();
    }
    g_csr = 0x551B4000ull;
    g_imr = 0x7F00ull;
    if (queue::active()) queue::post(queue::kReset, 0, 0, nullptr, 0);
    else render_reset();
}

// Set by write_packed when the vertex was sent with ADC=1 (no drawing kick).
bool g_kick_adc = false;
std::uint32_t g_last_w16 = 0;
// Number of triangles formed since the current PRIM was written (strip parity).
std::uint32_t g_prim_kicks = 0;

// PS2_TRI_SEQ=x,y,frame: dump the vertex sequence (screen position, z, ADC) of
// every draw batch that has a vertex at that screen position.
struct SeqVertex { float x, y; std::uint32_t z; bool adc; std::uint32_t w16; };
SeqVertex g_seq[64];
int g_seq_n = 0;
bool g_seq_hit = false;
int g_seq_px = -1, g_seq_py = -1;
std::uint64_t g_seq_frame = ~0ull;
bool g_seq_init = false;
std::uint32_t g_seq_entry = 0;
std::uint64_t g_seq_key = 0;

void seq_flush() {
    if (g_seq_hit) {
        ps2::vu::print_batch_w();
        const Context &c = g_state.ctx[(g_state.prim >> 9) & 1u];
        int adc1 = 0;
        for (int i = 0; i < g_seq_n; ++i) adc1 += g_seq[i].adc ? 1 : 0;
        std::fprintf(stderr, "[triseq] f%llu tbp %04X tme %d test %04llX aref %u n %d adc1 %d prim_entry %04X kick_entry %04X kick_key %016llX kick %04X\n",
                     static_cast<unsigned long long>(ps2::frame_count()),
                     static_cast<unsigned>(c.tex0) & 0x3FFFu, static_cast<unsigned>((g_state.prim >> 4) & 1u),
                     static_cast<unsigned long long>(c.test) & 0xFFFFu, static_cast<unsigned>((c.test >> 4) & 0xFFu),
                     g_seq_n, adc1, g_seq_entry, ps2::vu::last_kick_entry(),
                     static_cast<unsigned long long>(ps2::vu::last_kick_key()), ps2::vu::last_kick());
        for (int i = 0; i < g_seq_n; ++i)
            std::fprintf(stderr, "[triseq]   %2d  %8.2f %8.2f  z %u  adc %d  w16 %04X\n",
                         i, g_seq[i].x, g_seq[i].y, g_seq[i].z, g_seq[i].adc ? 1 : 0, g_seq[i].w16);
    }
    g_seq_n = 0;
    g_seq_hit = false;
}

void kick(bool draw) {
    State &s = g_state;
    const std::uint32_t prim = static_cast<std::uint32_t>(s.prim) & 7u;
    // FMV detection: the player draws each video frame as 64x512 PSMCT32 sprites
    // (tbw=1). Mark the frame so the GSdx upscale can drop to 1x while the video
    // plays: the bilinear tap wraps the strip's last column above 1x and shows a
    // vertical seam every strip boundary (PCSX2 fixes this by rendering FMVs in
    // software; native-scale hardware sampling is the equivalent here).
    if (prim == 6u) {
        const std::uint64_t t0 = s.ctx[(s.prim >> 9) & 1u].tex0;
        if (((t0 >> 14) & 0x3Fu) == 1u && ((t0 >> 20) & 0x3Fu) == 0u &&
            ((t0 >> 26) & 0xFu) == 6u && ((t0 >> 30) & 0xFu) == 9u)
        {
            g_fmv_frame = ps2::frame_count();
            g_fmv_capture_frame.store(ps2::frame_count() + 2, std::memory_order_relaxed);
        }
    }
    const int needed = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : prim == 7 ? 1 : 3;
    if (s.count < needed) return;
    if (prim == 6u) fmv_store_strip(s);
    // PS2_TRI_PROBE="x,y;x,y;..." (max 8) + PS2_TRI_PROBE_FRAME=<frame>:
    // reconstruct the triangle (even when ADC suppresses the kick) and report
    // every window that covers a probe pixel. `real` follows the body rule:
    // w16 - 0x7FFF = in + i6, with in==0 meaning a real vertex.
    static const char *const probe = std::getenv("PS2_TRI_PROBE");
    if (probe && (prim == 3u || prim == 4u || prim == 5u) && s.count >= 3) {
        struct Pt { int x, y; };
        static Pt pts[8];
        static int np = -1;
        static std::uint64_t pf = ~0ull;
        if (np < 0) {
            np = 0;
            if (const char *fr = std::getenv("PS2_TRI_PROBE_FRAME")) pf = std::strtoull(fr, nullptr, 0);
            const char *p = probe;
            while (*p && np < 8) {
                int a = 0, b = 0;
                if (std::sscanf(p, "%d,%d", &a, &b) != 2) break;
                pts[np++] = {a, b};
                p = std::strchr(p, ';');
                if (!p) break;
                ++p;
            }
        }
        if (np > 0 && (pf == ~0ull || ps2::frame_count() == pf)) {
            const Context &c = s.ctx[(s.prim >> 9) & 1u];
            const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
            const Vertex &a = s.queue[0], &b = s.queue[1], &d = s.queue[2];
            const double x0 = (static_cast<double>(a.x) - ofx) / 16.0, y0 = (static_cast<double>(a.y) - ofy) / 16.0;
            const double x1 = (static_cast<double>(b.x) - ofx) / 16.0, y1 = (static_cast<double>(b.y) - ofy) / 16.0;
            const double x2 = (static_cast<double>(d.x) - ofx) / 16.0, y2 = (static_cast<double>(d.y) - ofy) / 16.0;
            const double area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
            const unsigned w16v = g_last_w16 & 0xFFFFu;
            const int delta = static_cast<int>((w16v - 0x7FFFu) & 0xFFFFu);
            int in = -2, i6 = -1, real = 0;
            if (w16v == 0x800Fu || w16v == 0x808Fu || w16v == 0x80AFu) {
                // in=0 with an anomalous i9 mask (not a strip start).
                in = 0; i6 = (w16v == 0x80AFu) ? 32 : 0; real = 1;
            } else if (w16v == 0xFFFFu) {
                in = -1; // batch start, cannot close a triangle
            } else if (delta <= 2) {
                in = delta; i6 = 0; real = (in == 0);
            } else if (delta >= 0x20 && delta <= 0x22) {
                in = delta - 0x20; i6 = 32; real = (in == 0);
            }
            const int idx = prim == 4u ? static_cast<int>(g_prim_kicks) : 0;
            const double narea = (prim == 4u && (idx & 1)) ? -area : area;
            for (int pi = 0; pi < np; ++pi) {
                const int px = pts[pi].x, py = pts[pi].y;
                const auto edge = [px, py](double ax, double ay, double bx, double by) { return (bx - ax) * (py - ay) - (by - ay) * (px - ax); };
                const double e0 = edge(x0, y0, x1, y1), e1 = edge(x1, y1, x2, y2), e2 = edge(x2, y2, x0, y0);
                const bool inside = (e0 >= -1.0 && e1 >= -1.0 && e2 >= -1.0) || (e0 <= 1.0 && e1 <= 1.0 && e2 <= 1.0);
                if (!inside) continue;
                std::fprintf(stderr, "[triprobe] f%llu P(%d,%d) prim %u tbp %04X tme %d test %04llX aref %u draw %d adc %d idx %d in %d i6 %d real %d w16 %04X area %.2f narea %.2f | v0 %.2f,%.2f | v1 %.2f,%.2f | v2 %.2f,%.2f\n",
                             static_cast<unsigned long long>(ps2::frame_count()), px, py, prim,
                             static_cast<unsigned>(c.tex0) & 0x3FFFu, static_cast<unsigned>((s.prim >> 4) & 1u),
                             static_cast<unsigned long long>(c.test) & 0xFFFFu, static_cast<unsigned>((c.test >> 4) & 0xFFu),
                             draw ? 1 : 0, g_kick_adc ? 1 : 0, idx, in, i6, real, w16v,
                             area, narea, x0, y0, x1, y1, x2, y2);
            }
        }
    }
    if (draw) {
        if (const char *dir = std::getenv("PS2_DUMP_TEX_ALL")) {
            const Context &c = s.ctx[(s.prim >> 9) & 1u];
            const unsigned tbp = static_cast<unsigned>(c.tex0 & 0x3FFFu);
            const unsigned psm = static_cast<unsigned>((c.tex0 >> 20) & 0x3Fu);
            const unsigned tw = static_cast<unsigned>((c.tex0 >> 26) & 0xFu);
            const unsigned th = static_cast<unsigned>((c.tex0 >> 30) & 0xFu);
            const unsigned bw = static_cast<unsigned>((c.tex0 >> 14) & 0x3Fu);
            if (tbp || psm) {
                static std::set<std::uint64_t> seen;
                const std::uint64_t key = (static_cast<std::uint64_t>(tbp) << 32) |
                                          (static_cast<std::uint64_t>(psm) << 24) |
                                          (static_cast<std::uint64_t>(bw) << 16) |
                                          (static_cast<std::uint64_t>(tw) << 8) | th;
                if (seen.insert(key).second && seen.size() <= 512) {
                    const unsigned w = std::min(1u << tw, 1024u), h = std::min(1u << th, 1024u);
                    const bool rgba = std::getenv("PS2_DUMP_TEX_RGBA") != nullptr;
                    char path[512];
                    std::snprintf(path, sizeof path, "%s/tbp_%04X_psm_%02X_bw%u_%ux%u.%s",
                                  dir, tbp, psm, bw, w, h, rgba ? "pam" : "ppm");
                    write_texture_dump(c, path, psm, tbp, bw, w, h, rgba);
                    std::fprintf(stderr, "[texdump-all] %s\n", path);
                }
            }
        }
        {
            static bool dumped = false;
            const char *spec = g_env_dump_tex_at;
            if (spec && !dumped) {
                unsigned tbp = 0;
                char path[256] = {};
                if (std::sscanf(spec, "%x,%255s", &tbp, path) == 2) {
                    const Context &c = s.ctx[(s.prim >> 9) & 1u];
                    if ((c.tex0 & 0x3FFFu) == tbp) {
                        dumped = true;
                        const unsigned psm = static_cast<unsigned>(c.tex0 >> 20) & 0x3Fu;
                        const unsigned tw = static_cast<unsigned>(c.tex0 >> 26) & 0xFu, th = static_cast<unsigned>(c.tex0 >> 30) & 0xFu;
                        const unsigned bw = static_cast<unsigned>(c.tex0 >> 14) & 0x3Fu;
                        const unsigned w = std::min(1u << tw, 1024u), h = std::min(1u << th, 1024u);
                        const bool rgba = std::getenv("PS2_DUMP_TEX_RGBA") != nullptr;
                        std::string out = rgba ? rgba_path(path) : std::string(path);
                        write_texture_dump(c, out.c_str(), psm, tbp, bw, w, h, rgba);
                    }
                }
            }
        }
        const char *skip = g_env_skip_tex;
        const bool skipped = skip && s.ctx[(s.prim >> 9) & 1u].tex0 != 0 &&
                             (s.ctx[(s.prim >> 9) & 1u].tex0 & 0x3FFFu) == std::strtoull(skip, nullptr, 16);
        const char *skipt = g_env_skip_test;
        const bool skippedt = skipt && s.ctx[(s.prim >> 9) & 1u].test == std::strtoull(skipt, nullptr, 16);
        const char *skipf = g_env_skip_texf;
        const bool skippedf = skipf && s.ctx[(s.prim >> 9) & 1u].tex0 == std::strtoull(skipf, nullptr, 16);
        // PS2_CLUT_RELOAD: re-read the CLUT from VRAM before each palette draw.
        // The GS CLD=1 mode means "reload on every primitive"; this build was
        // instead snapshotting the palette when TEX0 was written.
        static const bool clut_reload = std::getenv("PS2_CLUT_RELOAD") != nullptr;
        if (clut_reload) {
            const std::uint64_t tex0 = s.ctx[(s.prim >> 9) & 1u].tex0;
            if (((tex0 >> 61) & 7u) == 1u) load_clut(tex0);
        }
        if (cpu_raster() && !skipped && !skippedt && !skippedf) raster::draw(s, s.queue, needed);
#ifdef PS2_GPU
        if (gpu_on() && !gsdx_ipc::active() && !skipped && !skippedt && !skippedf) gpu::draw(s, s.queue, needed);
#endif
        ++g_primitives;
    }
    switch (prim) {
    case 2:
        s.queue[0] = s.queue[1];
        s.count = 1;
        break;
    case 4:
        s.queue[0] = s.queue[1];
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    case 5:
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    default:
        s.count = 0;
        break;
    }
    if (prim == 3u || prim == 4u || prim == 5u) ++g_prim_kicks;
}

void vertex(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint8_t f, bool draw) {
    State &s = g_state;
    // Nothing in the runtime consumes triangle/strip vertices when GSdx renders
    // and the internal GPU is not in primary mode. Sprite draws (prim 6) are the
    // exception: kick()/fmv_store_strip() build the FMV strip reassembly from
    // them. Skipping the rest removes ~47k vertex()/kick() calls per frame.
    if (gsdx_ipc::active() && (s.prim & 7u) != 6u) return;
    if (s.count >= 3) s.count = 2;
    Vertex &v = s.queue[s.count++];
    v.x = x;
    v.y = y;
    v.z = z;
    v.f = f;
    v.r = static_cast<std::uint8_t>(s.rgbaq);
    v.g = static_cast<std::uint8_t>(s.rgbaq >> 8);
    v.b = static_cast<std::uint8_t>(s.rgbaq >> 16);
    v.a = static_cast<std::uint8_t>(s.rgbaq >> 24);
    std::uint32_t qbits = static_cast<std::uint32_t>(s.rgbaq >> 32), sbits = static_cast<std::uint32_t>(s.st), tbits = static_cast<std::uint32_t>(s.st >> 32);
    std::memcpy(&v.q, &qbits, 4);
    std::memcpy(&v.s, &sbits, 4);
    std::memcpy(&v.t, &tbits, 4);
    v.u = static_cast<std::uint32_t>(s.uv) & 0x3FFFu;
    v.v = static_cast<std::uint32_t>(s.uv >> 16) & 0x3FFFu;
    {
        static const char *const seq = std::getenv("PS2_TRI_SEQ");
        if (seq) {
            if (!g_seq_init) {
                g_seq_init = true;
                unsigned long long f = 0;
                if (std::sscanf(seq, "%d,%d,%llu", &g_seq_px, &g_seq_py, &f) >= 2) g_seq_frame = f ? f : ~0ull;
            }
            if (g_seq_frame == ~0ull || ps2::frame_count() == g_seq_frame) {
                const Context &c = s.ctx[(s.prim >> 9) & 1u];
                const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
                const float sx = (static_cast<float>(x) - ofx) / 16.0f, sy = (static_cast<float>(y) - ofy) / 16.0f;
                if (g_seq_n >= 0 && g_seq_n < 64) g_seq[g_seq_n++] = {sx, sy, z, g_kick_adc, g_last_w16};
                if (std::fabs(sx - g_seq_px) <= 0.75f && std::fabs(sy - g_seq_py) <= 0.75f) g_seq_hit = true;
            }
        }
    }
    kick(draw);
}

// PS2_ADC_LOG=<frame>: count how the vertices arrive. The GS can only cull a
// triangle through the ADC bit carried by the PACKED XYZ2/XYZF2 packet (bit 15
// of the fourth word); the 64-bit REGLIST form has no ADC bit at all.
std::uint64_t g_vtx_reglist = 0, g_vtx_packed = 0, g_adc_kick = 0, g_adc_skip = 0;
std::uint64_t g_adc_frame = ~0ull;
void adc_tick() {
    const std::uint64_t f = ps2::frame_count();
    if (f != g_adc_frame) {
        g_adc_frame = f;
        g_vtx_reglist = g_vtx_packed = g_adc_kick = g_adc_skip = 0;
    }
}

void write(std::uint32_t reg, std::uint64_t value) {
    State &s = g_state;
    // Diagnostic: log setup-register changes (skip the per-vertex registers)
    // with the emulated frame, to catch what changes when a visual artifact
    // appears. Opt-in: PS2_GS_REGDBG=1.
    static const bool regdbg = std::getenv("PS2_GS_REGDBG") != nullptr;
    if (regdbg && reg < 64u) {
        constexpr std::uint64_t kVertex = (1ull << 0x01) | (1ull << 0x02) | (1ull << 0x04) |
                                          (1ull << 0x05) | (1ull << 0x0A) | (1ull << 0x0C) | (1ull << 0x0D);
        if (!((kVertex >> reg) & 1u)) {
            static std::uint64_t last[64] = {};
            static bool init[64] = {};
            if (!init[reg] || last[reg] != value) {
                init[reg] = true;
                last[reg] = value;
                std::fprintf(stderr, "[reg] f%llu %02X=%016llX\n",
                             static_cast<unsigned long long>(ps2::frame_count()), reg,
                             static_cast<unsigned long long>(value));
            }
        }
    }
    ++g_writes[reg & 127u];
    constexpr std::uint64_t kVertexRegs = (1ull << 0x01) | (1ull << 0x02) | (1ull << 0x03) | (1ull << 0x04) | (1ull << 0x05) | (1ull << 0x0A) | (1ull << 0x0C) | (1ull << 0x0D);
    if (reg >= 64 || !((kVertexRegs >> reg) & 1u)) ++g_setup_generation;
    static const char *seq = std::getenv("PS2_TRACE_GSSEQ");
    if (seq) {
        static std::uint64_t n = 0, start = std::strtoull(seq, nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(value));
    }
    switch (reg) {
    case 0x00:
        seq_flush();
        s.prim = value;
        s.count = 0;
        g_prim_kicks = 0;
        g_seq_entry = ps2::vu::current_entry();
        g_seq_key = ps2::vu::current_key();
        break;
    case 0x01: s.rgbaq = value; break;
    case 0x02: s.st = value; break;
    case 0x03: s.uv = value; break;
    case 0x04: adc_tick(); ++g_vtx_reglist;
        vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), true); break;
    case 0x05: adc_tick(); ++g_vtx_reglist;
        vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), true); break;
    case 0x06: case 0x07:
        if (g_env_tex0_trace) std::fprintf(stderr, "[tex0 f%llu] reg %02X val %016llX\n",
            (unsigned long long)ps2::frame_count(), reg, (unsigned long long)value);
        s.ctx[reg - 6].tex0 = value;
        load_clut(value);
        break;
    case 0x08: case 0x09: s.ctx[reg - 8].clamp = value; break;
    case 0x0A: s.fog = value; break;
    case 0x0C: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), false); break;
    case 0x0D: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), false); break;
    case 0x14: case 0x15: s.ctx[reg - 0x14].tex1 = value; break;
    case 0x16: case 0x17: {
        Context &c = s.ctx[reg - 0x16];
        // TEX2 carries only PSM (20-25) and CBP/CPSM/CSM/CSA/CLD (37-63).
        // Bits 32-36 are not part of TEX2 and must keep TH (32-33), TCC (34) and TFX (35-36).
        if (g_env_tex0_trace) std::fprintf(stderr, "[tex2 f%llu] reg %02X val %016llX cur %016llX\n",
            (unsigned long long)ps2::frame_count(), reg, (unsigned long long)value, (unsigned long long)c.tex0);
        const std::uint64_t mask = 0xFFFFFE00'03F00000ull;
        c.tex0 = (c.tex0 & ~mask) | (value & mask);
        load_clut(c.tex0);
        break;
    }
    case 0x18: case 0x19: s.ctx[reg - 0x18].xyoffset = value; break;
    case 0x1A: s.prmodecont = value; break;
    case 0x1B: s.prmode = value; break;
    case 0x1C: s.texclut = value; break;
    case 0x22:
        if (std::getenv("PS2_GS_SCANMSK_LOG"))
            std::fprintf(stderr, "[scanmsk-r] f%llu val=%016llX\n",
                         static_cast<unsigned long long>(ps2::frame_count()),
                         static_cast<unsigned long long>(value));
        s.scanmsk = value;
        break;
    case 0x34: case 0x35: s.ctx[reg - 0x34].miptbp1 = value; break;
    case 0x36: case 0x37: s.ctx[reg - 0x36].miptbp2 = value; break;
    case 0x3B: s.texa = value; break;
    case 0x3D: s.fogcol = value; break;
    case 0x3F:
#ifdef PS2_GPU
        if (gpu_on()) gpu::texflush();
#endif
        break;
    case 0x40: case 0x41: s.ctx[reg - 0x40].scissor = value; break;
    case 0x42: case 0x43:
        if (g_env_alpha_trace) std::fprintf(stderr, "[alpha f%llu] reg %02X val %016llX\n",
            (unsigned long long)ps2::frame_count(), reg, (unsigned long long)value);
        s.ctx[reg - 0x42].alpha = value; break;
    case 0x44: s.dimx = value; break;
    case 0x45: s.dthe = value; break;
    case 0x46: s.colclamp = value; break;
    case 0x47: case 0x48: s.ctx[reg - 0x47].test = value; break;
    case 0x49: s.pabe = value; break;
    case 0x4A: case 0x4B: s.ctx[reg - 0x4A].fba = value; break;
    case 0x4C: case 0x4D: s.ctx[reg - 0x4C].frame = value; break;
    case 0x4E: case 0x4F: s.ctx[reg - 0x4E].zbuf = value; break;
    case 0x50: s.bitbltbuf = value; break;
    case 0x51: s.trxpos = value; break;
    case 0x52: s.trxreg = value; break;
    case 0x53:
        if (trace_display()) {
            std::fprintf(stderr, "[gs] trx dir %llu buf 0x%016llX pos 0x%016llX reg 0x%016llX\n", static_cast<unsigned long long>(value & 3u),
                         static_cast<unsigned long long>(s.bitbltbuf), static_cast<unsigned long long>(s.trxpos), static_cast<unsigned long long>(s.trxreg));
        }
        if ((value & 3u) == 2u) {
            const std::uint32_t dbp = static_cast<std::uint32_t>(s.bitbltbuf >> 32) & 0x3FFFu;
            if (dbp == fmv_scratch_bp() && g_fmv_suppress_on.load(std::memory_order_relaxed)) {
                g_fmv_scratch_dead.store(true, std::memory_order_relaxed);
                gsdx_ipc::set_fmv_suppression(false, 0);
                g_fmv_suppress_on.store(false, std::memory_order_relaxed);
                fmv_restore_scratch();
                if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
                    std::fprintf(stderr, "[fmvend] local move to scratch %04X; reassembly stopped\n", dbp);
            }
        }
        s.trxdir = value;
        g_transfer = Transfer{};
        g_carried = 0;
#ifdef PS2_GPU
        if (gpu_on()) {
            if ((value & 3u) == 0) gpu::image_begin(s);
            else if ((value & 3u) == 2) gpu::local_copy(s);
            else if ((value & 3u) == 1 && !cpu_raster()) download_source(s);
        }
#endif
        if ((value & 3u) == 0) g_transfer.active = true;
        else if ((value & 3u) == 2) { if (cpu_raster()) local_copy(); }
        else if ((value & 3u) == 1) {
            // GS->EE readback. With GSdx the CPU shadow is not kept in sync
            // during normal play (see cpu_raster), so pull the real local
            // memory before render_read_image() serves the transfer. Rare
            // enough that the 4 MB transfer does not affect frame time.
            if (gsdx_ipc::active() && !cpu_raster()) {
                std::vector<std::uint8_t> vram;
                if (gsdx_ipc::fetch_vram(vram) && vram.size() == kMemorySize)
                    std::memcpy(g_memory, vram.data(), kMemorySize);
            }
            g_transfer.active = true;
            ++g_gs_readbacks;
        }
        break;
    case 0x54:
        feed_image(reinterpret_cast<const std::uint8_t *>(&value), 8);
        break;
    case 0x60: case 0x61: case 0x62:
        if (!queue::active()) signal(reg, value);
        break;
    default:
        break;
    }
}

void signal(std::uint32_t reg, std::uint64_t value) {
    const std::uint32_t mask = static_cast<std::uint32_t>(value >> 32), id = static_cast<std::uint32_t>(value);
    switch (reg) {
    case 0x60:
        g_siglblid = (g_siglblid & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        raise(1);
        break;
    case 0x61: raise(2); break;
    case 0x62: {
        const std::uint64_t label = (g_siglblid >> 32 & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        g_siglblid = (g_siglblid & 0xFFFFFFFFull) | (label << 32);
        break;
    }
    default: break;
    }
}

void write_packed(std::uint32_t reg, const Reg128 &q) {
    State &s = g_state;
    static const char *const seq = std::getenv("PS2_TRACE_GSSEQ");
    if (seq) [[unlikely]] {
        static std::uint64_t n = 0, start = std::strtoull(seq, nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(q.d[0]));
    }
    switch (reg) {
    case 0x0: write(0x00, q.d[0] & 0x7FFu); break;
    case 0x1: {
        std::uint32_t qbits;
        std::memcpy(&qbits, &s.q, 4);
        s.rgbaq = (q.w[0] & 0xFFu) | ((q.w[1] & 0xFFu) << 8) | ((q.w[2] & 0xFFu) << 16) | ((q.w[3] & 0xFFu) << 24) |
                  (static_cast<std::uint64_t>(qbits) << 32);
        break;
    }
    case 0x2:
        s.st = q.d[0];
        std::memcpy(&s.q, &q.w[2], 4);
        break;
    case 0x3: s.uv = (q.w[0] & 0x3FFFu) | ((q.w[1] & 0x3FFFu) << 16); break;
    case 0x4: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                                (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                                (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56);
        adc_tick(); ++g_vtx_packed;
        const bool adc = ((q.d[1] >> 47) & 1u) != 0u;
        if (adc) ++g_adc_skip; else ++g_adc_kick;
        g_kick_adc = adc;
        g_last_w16 = q.w[3] & 0xFFFFu;
        {
            static const char *const fd = std::getenv("PS2_ADC_DRAW_TBP");
            const unsigned tbp = static_cast<unsigned>(s.ctx[(s.prim >> 9) & 1u].tex0) & 0x3FFFu;
            const bool force = adc && fd && static_cast<unsigned>(std::strtoul(fd, nullptr, 16)) == tbp;
            write((adc && !force) ? 0x0C : 0x04, v);
        }
        g_kick_adc = false;
        break;
    }
    case 0x5: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32);
        adc_tick(); ++g_vtx_packed;
        const bool adc = ((q.d[1] >> 47) & 1u) != 0u;
        if (adc) ++g_adc_skip; else ++g_adc_kick;
        g_kick_adc = adc;
        g_last_w16 = q.w[3] & 0xFFFFu;
        write(adc ? 0x0D : 0x05, v);
        g_kick_adc = false;
        break;
    }
    case 0xA: s.fog = static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56; break;
    case 0xC: write(0x0C, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                              (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                              (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56)); break;
    case 0xD: write(0x0D, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32)); break;
    case 0xE: write(static_cast<std::uint32_t>(q.d[1] & 0xFFu), q.d[0]); break;
    case 0xF: break;
    default: write(reg, q.d[0]); break;
    }
}

void write_image(const std::uint8_t *data, std::uint32_t qwords) { feed_image(data, static_cast<std::size_t>(qwords) * 16); }

std::atomic<std::uint32_t> g_downloads{0};

void read_image(std::uint8_t *data, std::uint32_t qwords) {
    if (!queue::active()) {
        render_read_image(data, qwords);
        return;
    }
    DownloadKey key = g_shadow;
    key.qwords = qwords;
    g_shadow.offset += qwords * 16;
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    {
        std::lock_guard lock(g_cache_mutex);
        const auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
        if (it != g_download_cache.end() && it->data.size() == bytes) {
            std::memcpy(data, it->data.data(), bytes);
            it->used = ++g_cache_clock;
            queue::post(queue::kDownloadAsync, qwords, 0, &key, sizeof key);
            return;
        }
    }
    const std::uint32_t seen = g_downloads.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(data);
    queue::post(queue::kDownload, qwords, 0, &target, sizeof target);
    while (g_downloads.load() == seen) queue::wait(g_downloads, seen);
    remember(key, data, bytes);
}

void note_transfer(std::uint32_t reg, std::uint64_t value) {
    switch (reg) {
    case 0x50: g_shadow.buf = value; break;
    case 0x51: g_shadow.pos = value; break;
    case 0x52: g_shadow.reg = value; break;
    default: g_shadow.offset = 0; break;
    }
}

void render_read_image(std::uint8_t *data, std::uint32_t qwords) {
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    std::memset(data, 0, bytes);
    if (!g_transfer.active || (g_state.trxdir & 3u) != 1) return;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    const std::uint32_t bits = bits_per_pixel(spsm);
    auto next = [&]() {
        const std::uint32_t v = read_pixel(spsm, sbp, sbw, (ssax + g_transfer.x) & 0x7FFu, (ssay + g_transfer.y) & 0x7FFu);
        if (++g_transfer.x >= rrw) {
            g_transfer.x = 0;
            if (++g_transfer.y >= rrh) g_transfer.active = false;
        }
        return v;
    };
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && (g_transfer.active || g_carried); ++i) {
            if (!g_carried) {
                const std::uint32_t v = next();
                g_carry[0] = static_cast<std::uint8_t>(v);
                g_carry[1] = static_cast<std::uint8_t>(v >> 8);
                g_carry[2] = static_cast<std::uint8_t>(v >> 16);
                g_carried = 3;
            }
            data[i] = g_carry[3 - g_carried--];
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active; bit += bits) {
        const std::uint32_t v = next();
        if (bits == 4) data[bit / 8] |= static_cast<std::uint8_t>((v & 15u) << (bit & 4));
        else std::memcpy(data + bit / 8, &v, bits / 8);
    }
}

std::uint64_t read_privileged(std::uint32_t address) {
    switch (address & 0x1FFFu) {
    case 0x1000: return g_csr | (g_odd_field && !g_options.progressive ? 0x2000u : 0u);
    case 0x1010: return g_imr;
    case 0x1040: return g_busdir;
    case 0x1080: return g_siglblid;
    default: return 0;
    }
}

void write_privileged(std::uint32_t address, std::uint64_t value) {
    if (std::getenv("PS2_GS_PRIVDBG"))
        std::fprintf(stderr, "[priv] f%llu %04X=%016llX\n",
                     static_cast<unsigned long long>(ps2::frame_count()), address & 0x1FFFu,
                     static_cast<unsigned long long>(value));
    gsdx_ipc::send_priv(address, value);
    switch (address & 0x1FF0u) {
    case 0x0000:
        if (trace_display() && value != g_pmode) std::fprintf(stderr, "[gs] pmode 0x%llX\n", static_cast<unsigned long long>(value));
        g_pmode = value;
        break;
    case 0x0010: g_smode1 = value; break;
    case 0x0020: g_smode2 = g_options.progressive ? (value & ~1ull) : value; break;
    case 0x0030: g_srfsh = value; break;
    case 0x0040: g_synch1 = value; break;
    case 0x0050: g_synch2 = value; break;
    case 0x0060: g_syncv = value; break;
    case 0x0070:
        if (trace_display() && value != g_dispfb[0]) std::fprintf(stderr, "[gs] dispfb1 0x%llX\n", static_cast<unsigned long long>(value));
        g_dispfb[0] = value;
        break;
    case 0x0080: g_display[0] = value; break;
    case 0x0090:
        if (trace_display() && value != g_dispfb[1]) std::fprintf(stderr, "[gs] dispfb2 0x%llX\n", static_cast<unsigned long long>(value));
        g_dispfb[1] = value;
        break;
    case 0x00A0: g_display[1] = value; break;
    case 0x00B0: g_extbuf = value; break;
    case 0x00C0: g_extdata = value; break;
    case 0x00D0: g_extwrite = value; break;
    case 0x00E0: g_bgcolor = value; break;
    case 0x1000:
        g_csr &= ~(value & 0x1Fu);
        if (value & 0x200u) {
            g_csr = 0x551B4000ull;
            if (queue::active()) queue::post(queue::kVertexReset, 0, 0, nullptr, 0);
            else g_state.count = 0;
        }
        break;
    case 0x1010:
        g_imr = value;
        if (g_csr & ~(g_imr >> 8) & 0x1Fu) hw::intc_raise(0);
        break;
    case 0x1040: g_busdir = value; break;
    case 0x1080: g_siglblid = value; break;
    default: break;
    }
}

void vblank(bool start) {
    if (start) {
        // PS2_FMV_RESTORE_AT=<frame>: force the scratch restore once, to test
        // the save/restore path without waiting for a movie to end.
        static const unsigned long long restore_at = [] {
            const char *e = std::getenv("PS2_FMV_RESTORE_AT");
            return e ? std::strtoull(e, nullptr, 0) : ~0ull;
        }();
        if (ps2::frame_count() == restore_at) fmv_restore_scratch();
        g_odd_field = !g_odd_field;
        raise(8);
        // The FMV strip cadence can skip a few frames; after five frames
        // without a strip the game's own rendering is back, so drop the
        // suppression.
        if (g_fmv_suppress_on.load(std::memory_order_relaxed) &&
            ps2::frame_count() > g_fmv_last_seen_frame.load(std::memory_order_relaxed) + 4) {
            if (std::getenv("PS2_FMV_COMPOSITE_DBG"))
                std::fprintf(stderr, "[fmvend] f%llu frame0=%016llX frame1=%016llX zb0=%016llX zb1=%016llX\n",
                             static_cast<unsigned long long>(ps2::frame_count()),
                             static_cast<unsigned long long>(g_state.ctx[0].frame),
                             static_cast<unsigned long long>(g_state.ctx[1].frame),
                             static_cast<unsigned long long>(g_state.ctx[0].zbuf),
                             static_cast<unsigned long long>(g_state.ctx[1].zbuf));
            gsdx_ipc::set_fmv_suppression(false, 0);
            g_fmv_suppress_on.store(false, std::memory_order_relaxed);
            fmv_restore_scratch();
        }
        if (queue::active()) queue::post(queue::kVblank, 0, 0, nullptr, 0);
#ifdef PS2_GPU
        else if (gpu_on()) gpu::flush();
#endif
    }
}

bool interlaced_odd_field() { return g_odd_field; }

void detach_window() {
#ifdef PS2_GPU
    if (gpu::mode() == gpu::Mode::primary) gpu::detach_surface();
#endif
}

bool attach_window(int kind, void *display, std::uint64_t window, void *surface, const char *selector, std::uint32_t width, std::uint32_t height) {
#ifdef PS2_GPU
    if (gpu::mode() != gpu::Mode::primary) return false;
    const gpu::SurfaceTarget target{static_cast<gpu::SurfaceTarget::Kind>(kind), display, window, surface, selector, width, height};
    return gpu::attach_surface(target);
#else
    (void)kind, (void)display, (void)window, (void)surface, (void)selector, (void)width, (void)height;
    return false;
#endif
}

void resize_window(std::uint32_t width, std::uint32_t height) {
#ifdef PS2_GPU
    gpu::resize_surface(width, height);
#else
    (void)width, (void)height;
#endif
}

double gpu_busy_ms() {
#ifdef PS2_GPU
    return gpu::busy_ms();
#else
    return 0.0;
#endif
}

bool gpu_update_overlay() {
#ifdef PS2_GPU
    if (!gpu_on()) return false;
    std::lock_guard<std::recursive_mutex> queue_lock(gpu::queue_mutex());
    return gpu::update_overlay();
#else
    return false;
#endif
}

std::recursive_mutex &gpu_state_mutex() {
#ifdef PS2_GPU
    return gpu::state_mutex();
#else
    static std::recursive_mutex dummy;
    return dummy;
#endif
}

bool gpu_threaded_present() {
#ifdef PS2_GPU
    return gpu::gs_threaded();
#else
    return false;
#endif
}

bool gpu_present_surface_wait(int timeout_ms) {
#ifdef PS2_GPU
    return gpu::present_surface_wait(timeout_ms);
#else
    (void)timeout_ms;
    return false;
#endif
}

bool gpu_present_surface_repeat() {
#ifdef PS2_GPU
    return gpu::present_surface_repeat();
#else
    return false;
#endif
}

std::uint64_t gpu_present_backlog() {
#ifdef PS2_GPU
    return gpu::present_backlog();
#else
    return 0;
#endif
}

void backend_gif_bytes(std::uint64_t bytes) { g_backend_gif_bytes.fetch_add(bytes, std::memory_order_relaxed); }

void gpu_present_stats(double &acq, double &submit_ms, double &surf) {
    acq = submit_ms = surf = 0.0;
#ifdef PS2_GPU
    gpu::present_stats(acq, submit_ms, surf);
#endif
}

DisplayRegs display_regs() {
    return DisplayRegs{g_pmode, g_smode2, {g_dispfb[0], g_dispfb[1]}, {g_display[0], g_display[1]},
                       g_odd_field ? 1u : 0u};
}

void restore_display(const DisplayRegs &r) {
    g_pmode = r.pmode;
    g_smode2 = r.smode2;
    g_dispfb[0] = r.dispfb[0];
    g_dispfb[1] = r.dispfb[1];
    g_display[0] = r.display[0];
    g_display[1] = r.display[1];
}

static bool gsdx_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height,
                       std::uint32_t field);

// Per-frame maintenance/diagnostics, shared by both presentation paths:
//   windowed -> present_frame() -> present(), headless/dump -> display().
// It used to live only in display(), so it never ran in the window while GSdx
// presented through present().
static void frame_maintenance() {
    // Fallback: a full backend reset (cache + state machine) periodically. Off
    // by default; the targeted state-machine reset below is the default.
    if (const char *re = std::getenv("PS2_GS_RESET_EVERY")) {
        static const unsigned long long every = std::strtoull(re, nullptr, 0);
        static unsigned long long last = ~0ull;
        const unsigned long long f = ps2::frame_count();
        if (every && (f / every) != (last / every)) {
            last = f;
            if (!g_fmv_suppress_on.load(std::memory_order_relaxed)) {
                std::fprintf(stderr, "[gsdx] periodic reset at frame %llu\n", static_cast<unsigned long long>(f));
                gsdx_ipc::send_reset();
            }
        }
    }
    // Diagnostic fallback only. Zeroing the whole GS state machine removed the
    // old post-cutscene stripes because it happened to clear SCANMSK, but the
    // real cause is that register (the backend ignores it by default, see
    // GIFRegHandlerSCANMSK). Nothing runs by default;
    // PS2_GS_STATERESET_EVERY=<N> enables the periodic reset explicitly.
    {
        const char *se = std::getenv("PS2_GS_STATERESET_EVERY");
        static const unsigned long long every = se ? std::strtoull(se, nullptr, 0) : 0ull;
        static unsigned long long last = ~0ull;
        const unsigned long long f = ps2::frame_count();
        if (every && (f / every) != (last / every)) {
            last = f;
            const bool fmv_recent = g_fmv_frame != ~0ull && f >= g_fmv_frame && (f - g_fmv_frame) <= 10;
            if (!g_fmv_suppress_on.load(std::memory_order_relaxed) && !fmv_recent)
                gsdx_ipc::state_reset();
        }
    }
    // Diagnostic: drop only the backend's current display texture at an absolute
    // frame (no cache/register reset), to see if it is the stale component.
    if (const char *ca = std::getenv("PS2_GS_CLEAR_AT")) {
        static const unsigned long long at = std::strtoull(ca, nullptr, 0);
        static bool done = false;
        if (!done && ps2::frame_count() >= at) {
            done = true;
            std::fprintf(stderr, "[gsdx] clear current at frame %llu\n",
                         static_cast<unsigned long long>(ps2::frame_count()));
            gsdx_ipc::clear_current();
        }
    }
    // Diagnostic: dump the backend drawing environment at one or more absolute
    // frames (comma separated), to find the register that goes stale.
    if (const char *ea = std::getenv("PS2_GS_ENVDUMP_AT")) {
        static std::vector<unsigned long long> frames;
        static bool init = false;
        static std::size_t next = 0;
        if (!init) {
            init = true;
            const char *p = ea;
            while (*p) {
                char *e = nullptr;
                const unsigned long long v = std::strtoull(p, &e, 0);
                if (e != p)
                    frames.push_back(v);
                if (!e || *e == 0)
                    break;
                p = (*e == ',') ? e + 1 : e;
            }
            std::sort(frames.begin(), frames.end());
        }
        const unsigned long long f = ps2::frame_count();
        while (next < frames.size() && f >= frames[next]) {
            std::fprintf(stderr, "[gsdx] env dump at frame %llu\n", static_cast<unsigned long long>(f));
            gsdx_ipc::env_dump(f);
            ++next;
        }
    }
    // Diagnostic: zero selected backend drawing-environment registers at an
    // absolute frame. PS2_GS_ENVMASK_AT=<frame>:<mask>.
    if (const char *ma = std::getenv("PS2_GS_ENVMASK_AT")) {
        static const unsigned long long at = std::strtoull(ma, nullptr, 0);
        static const char *colon = std::strchr(ma, ':');
        static const std::uint32_t mask =
            colon ? static_cast<std::uint32_t>(std::strtoul(colon + 1, nullptr, 0)) : 0u;
        static bool done = false;
        if (!done && ps2::frame_count() >= at) {
            done = true;
            std::fprintf(stderr, "[gsdx] env mask 0x%X at frame %llu\n", mask,
                         static_cast<unsigned long long>(ps2::frame_count()));
            gsdx_ipc::env_mask(mask);
        }
    }
    // Diagnostic: reset only the backend's GS state machine at an absolute frame.
    if (const char *sa = std::getenv("PS2_GS_STATERESET_AT")) {
        static const unsigned long long at = std::strtoull(sa, nullptr, 0);
        static bool done = false;
        if (!done && ps2::frame_count() >= at) {
            done = true;
            std::fprintf(stderr, "[gsdx] state reset at frame %llu\n",
                         static_cast<unsigned long long>(ps2::frame_count()));
            gsdx_ipc::state_reset();
        }
    }
    // Diagnostic: narrow the stale component. PS2_GS_NARROW_AT=<frame>:env or
    // <frame>:vert resets only the drawing environment (registers) or only the
    // vertex/GIF path state.
    if (const char *na = std::getenv("PS2_GS_NARROW_AT")) {
        static const unsigned long long at = std::strtoull(na, nullptr, 0);
        static const bool vert = std::strstr(na, "vert") != nullptr;
        static bool done = false;
        if (!done && ps2::frame_count() >= at) {
            done = true;
            std::fprintf(stderr, "[gsdx] narrow %s reset at frame %llu\n", vert ? "vertex" : "env",
                         static_cast<unsigned long long>(ps2::frame_count()));
            if (vert)
                gsdx_ipc::vert_reset();
            else
                gsdx_ipc::env_reset();
        }
    }
    // Diagnostic: dump the backend texture cache and then reset it (VRAM kept).
    if (const char *ra = std::getenv("PS2_GS_RESET_AT")) {
        static const unsigned long long at = std::strtoull(ra, nullptr, 0);
        static bool done = false;
        if (!done && ps2::frame_count() >= at) {
            done = true;
            std::fprintf(stderr, "[gsdx] diagnostic dump+reset at frame %llu\n",
                         static_cast<unsigned long long>(ps2::frame_count()));
            gsdx_ipc::dump_cache();
            gsdx_ipc::send_reset();
        }
    }
}

bool present(int mode) { return present(display_regs(), mode); }

bool present(const DisplayRegs &r, int mode) {
    frame_maintenance();
#ifdef PS2_GPU
    if (!gpu::has_surface()) return false;
    if (gsdx_ipc::active()) {
        static std::vector<std::uint32_t> frame;
        std::uint32_t rw = 0, rh = 0;
        gpu::present_target_size(rw, rh);
        // Performance mode: ask the backend for the PS2 native display size
        // and let the WebGPU presenter scale it. The GSdx snapshot/readback is
        // a CPU conversion of the whole frame; at 720p/1080p it costs more than
        // the emulation itself on Windows. Native size cuts it by 4-9x.
        if (std::getenv("PS2_GS_FRAME_NATIVE")) {
            const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
            if (circuit >= 0) {
                const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
                const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1;
                const std::uint32_t magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
                const std::uint32_t nw = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh;
                const std::uint32_t nh = ((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1) / magv;
                (void)fb;
                if (nw && nh && nw <= 2048 && nh <= 2048) {
                    rw = nw;
                    rh = nh;
                }
            }
        }
        // Request the frame that is being completed now and present the one
        // downloaded during the previous vblank: the GPU readback overlaps the
        // next frame's emulation instead of sitting in the present path.
        {
            gsdx_ipc::set_upscale(desired_upscale());
        }
        gsdx_ipc::set_filter(g_options.filter < 0 ? 2 : g_options.filter == 0 ? 0 : 1, g_options.aniso);
        // Use the field captured when the present was posted: the render
        // thread can lag behind emulation, and g_odd_field may already belong
        // to the next frame by the time this runs.
        gsdx_ipc::send_vsync(r.field != 0);
        const auto t0 = std::chrono::steady_clock::now();
        if (mode == 1) {
            // Extra interpolated field: request and WAIT for this frame (the
            // asynchronous path would show the previously downloaded one).
            std::vector<std::uint32_t> extra;
            std::uint32_t ew = 0, eh = 0;
            if (gsdx_ipc::frame(extra, ew, eh)) {
                fmv_repair_seams(extra, ew, eh);
                return gpu::present_external(extra.data(), ew, eh, false);
            }
        }
        gsdx_ipc::request_frame(rw, rh);
        std::uint32_t w = 0, h = 0;
        bool upload = false;
        if (gsdx_ipc::latest_frame(frame, w, h, upload)) {
            static bool size_logged = false;
            if (!size_logged && w >= 640 && h >= 360) {
                size_logged = true;
                std::fprintf(stderr, "[gsdx] frame %ux%u -> window %ux%u%s\n", w, h, gpu::surface_width(),
                             gpu::surface_height(),
                             (w > gpu::surface_width() || h > gpu::surface_height()) ? " (window is smaller: downscaled)" : "");
            }
            const auto t1 = std::chrono::steady_clock::now();
            fmv_repair_seams(frame, w, h);
            const bool ok = gpu::present_external(frame.data(), w, h, upload);
            static double fetch_ms = 0.0, present_ms = 0.0;
            static std::uint32_t n = 0;
            fetch_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
            present_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
            static const bool debug_log = std::getenv("PS2_GS_DEBUG") != nullptr;
            static std::uint32_t gif_n = 0;
            static std::uint64_t gif_seen = 0;
            if (debug_log && ++gif_n == 60) {
                const std::uint64_t now = g_backend_gif_bytes.load(std::memory_order_relaxed);
                std::fprintf(stderr, "[gsdx] %ux%u fetch %.2f ms present %.2f ms up %d gif %.2f MB/frame\n", w, h,
                             fetch_ms / n, present_ms / n, upload ? 1 : 0, static_cast<double>(now - gif_seen) / 60.0 / 1e6);
                gif_seen = now;
                gif_n = 0;
            }
            if (debug_log && ++n == 60) {
                std::fprintf(stderr, "[gsdx] %ux%u fetch %.2f ms present %.2f ms\n", w, h, fetch_ms / n, present_ms / n);
                fetch_ms = present_ms = 0.0;
                n = 0;
            }
            return ok;
        }
        // No frame yet (first frame after a reset/state load): show the
        // software source this once rather than a black window.
    }
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return true;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    const std::uint32_t width = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, height = ((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1) / magv;
    if (!width || !height || width > 2048 || height > 2048) return true;
    const bool halved = (r.smode2 & 3u) == 3u;
    const bool interlaced = g_int_pcsx2 ? (r.smode2 & 1u) != 0u : (r.smode2 & 1u) == 0u;
    // Interlaced frames: 3 = blend (default, stable), 2 = bob (one field), 0 = weave.
    const char *deint = g_env_deint;
    const int imode = g_env_no_deinterlace ? 0 : deint && !std::strcmp(deint, "weave") ? 0 : deint && !std::strcmp(deint, "blend") ? 3 : 2;
    const bool bob = interlaced && !halved && imode != 0;
    // PS2_INT_PCSX2 picks the field just rendered; the default keeps field 0.
    const std::uint32_t fld = (imode == 2 && !g_int_pcsx2) ? 0u : r.field;
    const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                 static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, width, height, halved, bob,
                                 fld | (imode == 3 ? 0x100u : 0u)};
    return gpu::present(src, mode);
#else
    return false;
#endif
}

// --- instrumentacao temporaria: dump da VRAM + de uma textura (env) ---------
// PS2_VRAM_DUMP=<prefixo> grava <prefixo>.bin (4 MB de VRAM) e <prefixo>_tex.ppm
// (leitura crua de TBP/PSM/TBW/tw/th via caminho CPU, depois de baixar a VRAM do
// GPU). Usado para separar "escrita na VRAM" de "leitura no sampler".
static void dump_vram(const char *prefix) {
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory, 0, kMemorySize);
#endif
    char path[512];
    std::snprintf(path, sizeof path, "%s.bin", prefix);
    if (std::FILE *f = std::fopen(path, "wb")) {
        std::fwrite(g_memory, 1, kMemorySize, f);
        std::fclose(f);
    }
    std::uint32_t tbp = 0, tbw = 8, tw = 512, th = 512;
    const std::uint32_t psm = 0x00;
    std::snprintf(path, sizeof path, "%s_tex.ppm", prefix);
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) {
            tbp = 15360; tbw = 1; tw = 64; th = 448;
            std::snprintf(path, sizeof path, "%s_blk.ppm", prefix);
        }
        std::FILE *f = std::fopen(path, "wb");
        if (!f) continue;
        std::fprintf(f, "P6\n%u %u\n255\n", tw, th);
        for (std::uint32_t y = 0; y < th; ++y)
            for (std::uint32_t x = 0; x < tw; ++x) {
                const std::uint32_t c = read_pixel(psm, tbp, tbw, x, y);
                const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
                std::fwrite(px, 1, 3, f);
            }
        std::fclose(f);
    }
    std::fprintf(stderr, "[vram] dumped %s.bin + %s_tex.ppm + %s_blk.ppm\n", prefix, prefix, prefix);
}

static void maybe_dump_vram() {
    static const char *dump = std::getenv("PS2_VRAM_DUMP");
    static bool done = false;
    if (dump && *dump && !done) { done = true; dump_vram(dump); }
}

static void log_adc_counts();
void adc_log_tick() { log_adc_counts(); }

bool display(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    frame_maintenance();
    log_adc_counts(); return display(display_regs(), rgba, width, height); }

// Fetches the current frame from the GSdx backend process. The request size is
// whatever the presentation path computed, so the backend rasterizes straight
// at the configured Resolution instead of the native display size.
static bool gsdx_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height,
                       std::uint32_t field) {
#ifdef PS2_GPU
    std::uint32_t req_w = width, req_h = height;
    gsdx_ipc::send_vsync(field != 0);
    if (!gsdx_ipc::frame(rgba, req_w, req_h)) return false;
    width = req_w;
    height = req_h;
    return true;
#else
    (void)rgba; (void)width; (void)height;
    return false;
#endif
}

bool display(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
#ifdef PS2_GPU
    if (gsdx_ipc::active()) {
        std::uint32_t req_w = 0, req_h = 0;
        gpu::present_target_size(req_w, req_h);
        gsdx_ipc::set_upscale(desired_upscale());
        if (gsdx_frame(rgba, req_w, req_h, r.field)) {
            fmv_repair_seams(rgba, req_w, req_h);
            width = req_w;
            height = req_h;
            return true;
        }
    }
#else
    (void)r;
#endif
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return false;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t fbp = static_cast<std::uint32_t>(fb) & 0x1FFu, fbw = static_cast<std::uint32_t>(fb >> 9) & 0x3Fu;
    const std::uint32_t psm = static_cast<std::uint32_t>(fb >> 15) & 0x1Fu;
    const std::uint32_t dbx = static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, dby = static_cast<std::uint32_t>(fb >> 43) & 0x7FFu;
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    const std::uint32_t dw = (static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1, dh = (static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1;
    width = dw / magh;
    height = dh / magv;
    if (!width || !height || width > 2048 || height > 2048) return false;
    const bool halved = (r.smode2 & 3u) == 3u;
    // SMODE2.INT = 0 means interlaced: the framebuffer holds both fields and the
    // CRT shows one per vblank. Presenting the whole buffer interleaves two
    // different moments (30 fps scene + 60 Hz effects), which shows up as a
    // "doubled" image -- present a single field instead (bob).
    // PS2_INT_PCSX2=1 flips the polarity to PCSX2's (INT=1 == interlaced).
    const bool interlaced = g_int_pcsx2 ? (r.smode2 & 1u) != 0u : (r.smode2 & 1u) == 0u;
    // Interlaced frames: 3 = blend (default, stable), 2 = bob (one field), 0 = weave.
    const char *deint = g_env_deint;
    const int imode = g_env_no_deinterlace ? 0 : deint && !std::strcmp(deint, "weave") ? 0 : deint && !std::strcmp(deint, "blend") ? 3 : 2;
    // A save state restores SMODE2 directly (bypassing --progressive), and some
    // games keep INT=1 while still writing two fields per frame. PS2_DEINT
    // therefore overrides the register when set explicitly.
    const bool force = deint != nullptr && !g_env_no_deinterlace;
    const bool bob = (interlaced || force) && !halved && imode != 0;
    const std::uint32_t field = g_int_pcsx2 ? r.field : 0u;
#ifdef PS2_GPU
    if (gpu_on()) {
        const gpu::DisplaySource src{fbp * 32, fbw, psm, dbx, dby, width, height, halved, bob, field};
        if (!cpu_raster()) {
            const bool ok = gpu::display(src, rgba, width, height);
            maybe_dump_vram();
            return ok;
        }
        static const bool compare = std::getenv("PS2_GS_COMPARE") != nullptr;
        std::uint32_t gw = 0, gh = 0;
        if (compare) g_gpu_frame.clear(), gpu::display(src, g_gpu_frame, gw, gh);
    }
#endif
    rgba.resize(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint32_t c = read_pixel(psm, fbp * 32, fbw, dbx + x,
                                         dby + (halved ? y / 2 : bob ? (y & ~1u) + field : y));
            if (psm == PSMCT16 || psm == PSMCT16S)
                c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | 0xFF000000u;
            rgba[static_cast<std::size_t>(y) * width + x] = c | 0xFF000000u;
        }
#ifdef PS2_GPU
    if (!g_gpu_frame.empty() && g_gpu_frame.size() == rgba.size()) {
        std::size_t differ = 0;
        int worst = 0;
        for (std::size_t i = 0; i < rgba.size(); ++i) {
            int delta = 0;
            for (int ch = 0; ch < 24; ch += 8)
                delta = std::max(delta, std::abs(static_cast<int>((rgba[i] >> ch) & 0xFFu) - static_cast<int>((g_gpu_frame[i] >> ch) & 0xFFu)));
            if (delta > 2) ++differ;
            worst = std::max(worst, delta);
        }
        std::fprintf(stderr, "[gs] gpu differs in %zu of %zu pixels (max %d)\n", differ, rgba.size(), worst);
        if (std::strcmp(g_env_gs_compare, "show") == 0) rgba.swap(g_gpu_frame);
    }
#endif
    maybe_dump_vram();
    return true;
}

bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return copy_frame(display_regs(), rgba, width, height); }

static void log_adc_counts() {
    static const char *const env = std::getenv("PS2_ADC_LOG");
    if (!env) return;
    static const bool every = !(env[0] >= '0' && env[0] <= '9');
    static const std::uint64_t at = every ? ~0ull : std::strtoull(env, nullptr, 0);
    static std::uint64_t done = ~0ull;
    const std::uint64_t f = ps2::frame_count();
    if (!every) {
        if (f < at || done == at) return;
        done = at;
    }
    std::fprintf(stderr, "[adc] f%llu vertices: reglist %llu packed %llu (kick %llu, adc-skip %llu)\n",
                 static_cast<unsigned long long>(f), static_cast<unsigned long long>(g_vtx_reglist),
                 static_cast<unsigned long long>(g_vtx_packed), static_cast<unsigned long long>(g_adc_kick),
                 static_cast<unsigned long long>(g_adc_skip));
    g_vtx_reglist = g_vtx_packed = g_adc_kick = g_adc_skip = 0;
}

bool copy_frame(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    log_adc_counts();
#ifdef PS2_GPU
    if (gsdx_ipc::active()) {
        std::uint32_t req_w = 0, req_h = 0;
        gpu::present_target_size(req_w, req_h);
        if (gsdx_frame(rgba, req_w, req_h, r.field)) {
            fmv_repair_seams(rgba, req_w, req_h);
            width = req_w;
            height = req_h;
            return true;
        }
    }
#endif
    static std::vector<std::uint32_t> previous;
    bool got = false;
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) {
        const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
        if (circuit < 0) return false;
        const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
        const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1, magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
        const std::uint32_t w = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, h = ((static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1) / magv;
        if (!w || !h || w > 2048 || h > 2048) return false;
        const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                     static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, w, h, (r.smode2 & 3u) == 3u};
        got = gpu::display_async(src, rgba, width, height);
    } else
#endif
        got = display(r, rgba, width, height);
    if (!got) return false;
    if (previous.size() != rgba.size()) {
        previous = rgba;
        return true;
    }
    static const bool weave_off = g_env_no_deinterlace;
    const bool blend = (r.smode2 & 3u) == 3u && !weave_off;
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        const std::uint32_t c = rgba[i];
        if (blend) rgba[i] = (c & previous[i]) + (((c ^ previous[i]) & 0xFEFEFEFEu) >> 1);
        previous[i] = c;
    }
    return true;
}

std::atomic<std::uint32_t> g_presented{0};
std::uint32_t g_posted_presents = 0;

void flush_and_wait() {
#ifdef PS2_GPU
    if (gpu_on()) gpu::wait_idle();
#endif
}

void start_thread() { queue::render().start(32u << 20); }

void shutdown_graphics() { gsdx_ipc::stop(); }

void post_present(int mode) {
    const DisplayRegs regs = display_regs();
    queue::post(queue::kPresent, static_cast<std::uint32_t>(mode), 0, &regs, sizeof regs);
    ++g_posted_presents;
    for (std::uint32_t done = g_presented.load(); g_posted_presents - done > 2; done = g_presented.load()) queue::wait(g_presented, done);
}

// Diagnostic split of the render thread: time draining GS commands vs time in
// the present callback (submit + surface present).
double g_rp_drain_ms = 0, g_rp_present_ms = 0;
void render_pending_stats(double &drain, double &present) { drain = g_rp_drain_ms; present = g_rp_present_ms; }

Rendered render_pending(const std::function<void(const DisplayRegs &, int)> &on_present, double budget_ms) {
    // Serialised with a state save/load or an internal-scale change, which
    // rebuild the GPU resources used here. Recursive: kState is served from
    // inside this call.
    std::lock_guard<std::recursive_mutex> state_lock(gpu_state_mutex());
    queue::role() = queue::Role::Render;
    queue::Header h;
    const std::uint8_t *payload = nullptr;
    const auto start = std::chrono::steady_clock::now();
    double present_ms = 0.0;
    struct Flush {
        std::chrono::steady_clock::time_point start;
        const double &present;
        ~Flush() {
            const double total = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            g_rp_drain_ms += total - present;
            g_rp_present_ms += present;
        }
    } flush_stats{start, present_ms};
    for (std::uint32_t n = 1; queue::render().peek(h, payload); ++n) {
        if (!(n & 7u) && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budget_ms) return Rendered::busy;
        bool presented = false;
        switch (h.type) {
        case queue::kGif: gif::render(static_cast<int>(h.arg0), payload, h.arg1); break;
        case queue::kGifReset: gif::render_reset(); break;
        case queue::kReset: render_reset(); break;
        case queue::kVertexReset: g_state.count = 0; break;
        case queue::kVblank:
#ifdef PS2_GPU
            if (gpu_on()) gpu::flush();
#endif
            break;
        case queue::kPresent: {
            DisplayRegs regs;
            std::memcpy(&regs, payload, sizeof regs);
            const auto p0 = std::chrono::steady_clock::now();
            on_present(regs, static_cast<int>(h.arg0));
            present_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
            presented = true;
            break;
        }
        case queue::kState: serve_state(payload); break;
        case queue::kRestoreDisplay: {
            DisplayRegs regs;
            std::memcpy(&regs, payload, sizeof regs);
            restore_display(regs);
            break;
        }
        case queue::kDownload: {
            std::uintptr_t target;
            std::memcpy(&target, payload, sizeof target);
            exact_download();
            render_read_image(reinterpret_cast<std::uint8_t *>(target), h.arg0);
            g_downloads.fetch_add(1);
            queue::notify(g_downloads);
            break;
        }
        case queue::kDownloadAsync: {
            DownloadKey key;
            std::memcpy(&key, payload, sizeof key);
            std::vector<std::uint8_t> fresh(static_cast<std::size_t>(h.arg0) * 16);
            render_read_image(fresh.data(), h.arg0);
            if (key.buf == g_state.bitbltbuf && key.pos == g_state.trxpos && key.reg == g_state.trxreg) remember(key, fresh.data(), fresh.size());
            else forget(key);
            break;
        }
        default: break;
        }
        queue::render().pop(h);
        if (presented) {
            g_presented.fetch_add(1);
            queue::notify(g_presented);
            return Rendered::presented;
        }
    }
    return Rendered::idle;
}

std::uint64_t primitives_drawn() { return g_primitives; }

void dump_region(const char *spec) {
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory);
#endif
    unsigned bp = 0, bw = 0, psm = 0, w = 0, h = 0;
    char path[256] = {};
    if (std::sscanf(spec, "%x,%u,%u,%u,%u,%255s", &bp, &bw, &psm, &w, &h, path) != 6) return;
    std::FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const std::uint32_t c = read_pixel(psm, bp, bw, x, y);
            const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
            std::fwrite(px, 1, 3, f);
        }
    std::fclose(f);
}

void stats() {
    if (const char *spec = std::getenv("PS2_DUMP_CLUT")) {
        unsigned bp = 0, bw = 1, n = 16;
        if (std::sscanf(spec, "%x,%u,%u", &bp, &bw, &n) >= 1) {
            std::fprintf(stderr, "[clut] bp %04X bw %u:", bp, bw);
            for (unsigned i = 0; i < n; ++i) std::fprintf(stderr, " %08X", read_pixel(PSMCT32, bp, bw, i, 0));
            std::fprintf(stderr, "\n");
        }
    }
    if (const char *spec = std::getenv("PS2_DUMP_VRAM")) dump_region(spec);
#ifdef PS2_GPU
    gpu::stats();
#endif
    std::fprintf(stderr, "[gs] %llu primitives drawn, %llu readbacks, register writes:",
                 static_cast<unsigned long long>(g_primitives), static_cast<unsigned long long>(g_gs_readbacks));
    for (int r = 0; r < 128; ++r)
        if (g_writes[r]) std::fprintf(stderr, " %02X:%llu", r, static_cast<unsigned long long>(g_writes[r]));
    std::fprintf(stderr, "\n");
}

}

namespace ps2::gs {

namespace {

std::atomic<std::uint32_t> g_state_done{0};
std::string g_state_error;

void render_state(ps2::state::Stream &s) {
    flush_and_wait();
    s.pod(g_state);
    ++g_setup_generation;
    s.pod(g_pmode);
    s.pod(g_smode1);
    s.pod(g_smode2);
    s.pod(g_srfsh);
    s.pod(g_synch1);
    s.pod(g_synch2);
    s.pod(g_syncv);
    s.pod(g_dispfb);
    s.pod(g_display);
    s.pod(g_extbuf);
    s.pod(g_extdata);
    s.pod(g_extwrite);
    s.pod(g_bgcolor);
    s.pod(g_csr);
    s.pod(g_imr);
    s.pod(g_busdir);
    s.pod(g_siglblid);
    s.pod(g_primitives);
    s.pod(g_odd_field);
    s.pod(g_transfer);
    s.pod(g_carry);
    s.size(g_carried);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
#ifdef PS2_GPU
    if (s.saving() && (gpu_on() || gsdx_ipc::active())) {
        if (gsdx_ipc::active()) {
            // The hardware renderer is authoritative: pull its local memory so
            // the state carries the real framebuffer/textures. Leave vram/clut
            // empty; loading rebuilds the GPU shadow from g_memory.
            std::vector<std::uint8_t> downloaded;
            if (gsdx_ipc::fetch_vram(downloaded) && downloaded.size() == kMemorySize)
                std::memcpy(g_memory, downloaded.data(), kMemorySize);
        } else {
            gpu::download(g_memory);
            gpu::read_state(vram, scale, clut);
        }
    }
#endif
    s.bytes(g_memory, kMemorySize);
    s.pod(scale);
    s.vec(vram);
    s.vec(clut);
#ifdef PS2_GPU
    if (s.loading() && gpu_on()) {
        if (vram.empty()) {
            vram.resize(kMemorySize / 4);
            std::memcpy(vram.data(), g_memory, kMemorySize);
            clut.assign(g_state.clut, g_state.clut + 512);
            scale = 1;
        }
        std::fprintf(stderr, "[gs] state vram: saved scale %u -> current %u\n", scale, gpu::scale());
        gpu::write_state(vram, scale, clut);
    }
#endif
    if (s.loading() && gsdx_ipc::active()) {
        // Fresh renderer + the state's local memory. The next frame re-issues
        // its own draw environment, so no GS internal state needs restoring
        // beyond the privileged registers and VRAM.
        gsdx_ipc::send_reset();
        gsdx_ipc::send_vram(g_memory, kMemorySize);
        gsdx_ipc::send_soft_reset();
        backend_sync_privileged();
        std::fprintf(stderr, "[gsdx] backend state restored (%u KB VRAM)\n", kMemorySize >> 10);
    }
}

}

void serve_state(const void *payload) {
    std::uintptr_t target;
    std::memcpy(&target, payload, sizeof target);
    try {
        render_state(*reinterpret_cast<ps2::state::Stream *>(target));
    } catch (const std::exception &e) {
        g_state_error = e.what();
    }
    g_state_done.fetch_add(1);
    queue::notify(g_state_done);
}

void state(ps2::state::Stream &s) {
    s.tag("gs");
    if (!queue::active()) {
        render_state(s);
        return;
    }
    g_state_error.clear();
    const std::uint32_t seen = g_state_done.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(&s);
    queue::post(queue::kState, 0, 0, &target, sizeof target);
    while (g_state_done.load() == seen) queue::wait(g_state_done, seen);
    if (!g_state_error.empty()) throw std::runtime_error(g_state_error);
}

}
