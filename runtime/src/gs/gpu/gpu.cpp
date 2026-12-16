#include "ps2/memory.hpp"
#include "gpu.hpp"

#include "../gsdx_ipc.hpp"
#include "ps2/system.hpp"
#include "menu/menu_overlay.hpp"

#include <atomic>
#include "menu/recomp_menu.hpp"
#include "vu_micro.hpp"
#include "hw.hpp"
#include "../queue.hpp"

#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#ifdef __ANDROID__
#include <errno.h>
#include <time.h>
#endif
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>

extern const char kGsShader[];
extern const char kHwShader[];
extern const char kBlitShader[];

#ifdef __ANDROID__
// Choreographer vsync timestamps (CLOCK_MONOTONIC ns), updated from the Java
// UI thread and read by the present pacer on the main/render thread. Only the
// fixed 60 Hz grid of the game surface is accepted: while the app is starting
// the panel may deliver 24 Hz callbacks, which must not corrupt the period or
// the emulation pace.
namespace {
std::atomic<std::uint64_t> g_android_vsync_last_ns{0};
std::atomic<std::uint64_t> g_android_vsync_valid_last_ns{0};
std::atomic<std::uint64_t> g_android_vsync_period_ns{0};
std::atomic<std::uint64_t> g_android_vsync_epoch{0};
std::uint64_t g_android_vsync_sum_ns = 0;
std::uint64_t g_android_vsync_samples = 0;

std::uint64_t android_mono_now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

void android_mono_sleep_until(std::uint64_t target_ns) {
    struct timespec ts;
    ts.tv_sec = static_cast<time_t>(target_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(target_ns % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}
}  // namespace

// Display refresh period measured from the vsync callbacks; 0 when unavailable.
// Used by pace() so emulation fields (and therefore 30 fps frames) run at the
// real panel rate instead of drifting against it.
extern "C" double ps2_vsync_period_ms() {
    const std::uint64_t p = g_android_vsync_period_ns.load(std::memory_order_relaxed);
    const std::uint64_t v = g_android_vsync_valid_last_ns.load(std::memory_order_relaxed);
    if (p < 15000000ull || p > 18000000ull || v == 0) return 0.0;
    const std::uint64_t now = android_mono_now_ns();
    if (now > v + 150000000ull) return 0.0;
    return static_cast<double>(p) / 1e6;
}

extern "C" void ps2_note_vsync(long long frame_time_nanos) {
    if (frame_time_nanos <= 0) return;
    const std::uint64_t ns = static_cast<std::uint64_t>(frame_time_nanos);
    const std::uint64_t prev = g_android_vsync_last_ns.load(std::memory_order_relaxed);
    std::uint64_t period = g_android_vsync_period_ns.load(std::memory_order_relaxed);
    if (prev == 0 || ns < prev || ns - prev > 100000000ull) {
        // First callback, clock restart (resume) or a long stall: start a new
        // grid so the pacer recalibrates its submission phase.
        period = 0;
        g_android_vsync_sum_ns = 0;
        g_android_vsync_samples = 0;
        g_android_vsync_valid_last_ns.store(0, std::memory_order_relaxed);
        g_android_vsync_epoch.fetch_add(1, std::memory_order_relaxed);
    } else if (ns == prev) {
        // Duplicate timestamp from a repeated callback: ignore it.
        return;
    } else {
        const std::uint64_t d = ns - prev;
        bool valid_grid = false;
        const bool plausible = d >= 15500000ull && d <= 18000000ull;
        if (period == 0) {
            if (plausible) {
                period = d;
                g_android_vsync_sum_ns = d;
                g_android_vsync_samples = 1;
                valid_grid = true;
            }
        } else {
            const double ratio = static_cast<double>(d) / static_cast<double>(period);
            const long long k = static_cast<long long>(std::llround(ratio));
            if (k >= 1 && k <= 4 && std::fabs(ratio - static_cast<double>(k)) < 0.03) {
                const std::uint64_t cand = d / static_cast<std::uint64_t>(k);
                if (cand >= 15500000ull && cand <= 18000000ull) {
                    g_android_vsync_sum_ns += cand;
                    ++g_android_vsync_samples;
                    if (g_android_vsync_samples >= 1024ull) {
                        g_android_vsync_sum_ns /= 2ull;
                        g_android_vsync_samples /= 2ull;
                    }
                    period = g_android_vsync_sum_ns / g_android_vsync_samples;
                    valid_grid = true;
                }
            } else if (plausible) {
                // The refresh mode changed (e.g. back to 60 Hz after the
                // startup 24 Hz phase): restart the average at the new rate.
                period = d;
                g_android_vsync_sum_ns = d;
                g_android_vsync_samples = 1;
                valid_grid = true;
            } else {
                // Another refresh rate (24/120 Hz) or a long irregular gap.
                period = 0;
                g_android_vsync_sum_ns = 0;
                g_android_vsync_samples = 0;
            }
        }
        if (valid_grid && period != 0) g_android_vsync_valid_last_ns.store(ns, std::memory_order_relaxed);
        else if (period == 0) g_android_vsync_valid_last_ns.store(0, std::memory_order_relaxed);
    }
    g_android_vsync_period_ns.store(period, std::memory_order_relaxed);
    g_android_vsync_last_ns.store(ns, std::memory_order_relaxed);
}
#endif

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);

// Per-primitive switches: never call std::getenv() from draw()/note_raster().
namespace {
const char *const g_env_draw_raw = std::getenv("PS2_DRAW_RAW");
const char *const g_env_draw_frame = std::getenv("PS2_DRAW_FRAME");
const char *const g_env_draw_trace = std::getenv("PS2_DRAW_TRACE");
const char *const g_env_up_trace = std::getenv("PS2_UP_TRACE");
const bool g_env_hud_debug = std::getenv("PS2_HUD_DEBUG") != nullptr;
// PS2_NO_UPLOAD_CACHE: always stage image transfers instead of deduplicating by
// content key. Diagnostic for uploads that come out with wrong data.
const bool g_env_no_upload_cache = std::getenv("PS2_NO_UPLOAD_CACHE") != nullptr;
// PS2_TRACE_REGION=<byte_lo>,<byte_hi>: log every upload/copy/CLUT load that
// writes into that VRAM byte range (diagnostic, read only).
unsigned long long g_trace_lo = 0, g_trace_hi = 0;
const bool g_trace_on = [] {
    const char *e = std::getenv("PS2_TRACE_REGION");
    if (!e) return false;
    return std::sscanf(e, "%llu,%llu", &g_trace_lo, &g_trace_hi) == 2 && g_trace_hi > g_trace_lo;
}();
// PS2_FLUSH_RT: never take the "small cached texture" shortcut for a draw that
// samples the framebuffer it is drawing to. The runtime-generated shading
// texture is regenerated every frame; reusing the batch snapshot left the
// first frames of an NPC with the previous content (black/dark triangles).
const char *const g_env_flush_rt_s = std::getenv("PS2_FLUSH_RT");
const bool g_env_flush_rt = !g_env_flush_rt_s || std::strcmp(g_env_flush_rt_s, "0") != 0;
const bool g_env_round_sprite = std::getenv("PS2_ROUND_SPRITE") != nullptr;
// The HUD/UI camera (xyoff 0x7000/0x7200) draws the on-screen text, icons, the
// life bar, the name plates and the map. The native texel grid samples ONE
// sub-texel per texel, so a 1:1 UI texture is magnified as flat SCALE x SCALE
// blocks: the higher the internal scale, the blockier the text looks (that is
// the "pixelated text at 1440p+" report). The sub grid keeps the proper
// bilinear magnification at any scale, so it is the default now.
//   PS2_UI_NATIVE=1   -> restore the old native-grid behaviour
//   PS2_NO_UI_NATIVE  -> still accepted (forces it off)
const bool g_env_ui_native = std::getenv("PS2_UI_NATIVE") != nullptr;
// PS2_BLOOM_NATIVE=1: let small RENDER TARGETS (the 64x64 levels of the bloom /
// glow pyramid) take the native texel grid again. That is the old behaviour:
// the glow copies one sub-texel per texel, which displaces it (the "bloom
// ghost") and also smears a blurred copy of the HUD/text over itself, which was
// what made the text look softer. Kept as an escape hatch for A/B.
const bool g_env_bloom_native = std::getenv("PS2_BLOOM_NATIVE") != nullptr;
// PS2_SOFT_TEX: soften 2D text/UI atlases (see F_SOFT_TEX in gs.wgsl). On by
// default for the text atlases and the UI camera; PS2_SOFT_TEX=0 disables.
// PS2_SOFT_TEX_TBP=<list> replaces the default TBP set.
// Off by default: the user-facing choice is the plain GS bilinear (a wider blur
// reads as "borrado"). Kept as an opt-in diagnostic: PS2_SOFT_TEX=1.
const bool g_env_soft_tex = std::getenv("PS2_SOFT_TEX") != nullptr;
std::vector<std::uint32_t> g_soft_tbps = {13072u};
// PS2_NCOV_TBP=<list>: evaluate the coverage of these textures' draws at the
// native pixel centre (the GS has no sub-pixel precision), like F_NATIVE_TGT
// but still writing every sub-texel. Diagnostic/opt-in: the shadow mesh of this
// game is a deliberate stipple (see PROGRESSO_R74.md R74m), so it is empty by
// default.
std::vector<std::uint32_t> g_ncov_tbps;
// PS2_SHADOW_MASK_FBP: render target holding the game's dithered cast-shadow
// mask, and PS2_SHADOW_BLUR=0 disables the coverage reconstruction. Default: the
// effect/mask buffer of this game (14336).
std::uint32_t g_shadow_mask_fbp = 14336u;
// PS2_SHADOW_MASK_SKIP=0 keeps the old behaviour. Default: do not draw the
// fullscreen PSMCT24 composite of the mask. Its content is a dithered light
// mask (the game relied on the video blur); at 3x+ it paints a speckled patch
// over the ground. The real ground shadow is drawn by the scene itself, so
// dropping only this pass keeps it and removes the speckle.
bool g_shadow_mask_skip = false;
// Solidify the dithered cast-shadow mask (PS2_SHADOW_BLUR=0 disables, restoring
// the game's original stipple). See PROGRESSO_R74.md R74s.
bool g_shadow_blur = true;
const bool g_env_no_ui_native = std::getenv("PS2_NO_UI_NATIVE") != nullptr;
// PS2_SCALING_LOG=1: read-only diagnostic. Marks draws that match the class of
// "scaling draws" the PCSX2 hardware fixes single out (a draw that magnifies or
// minifies its source by a large factor, i.e. the bloom / post-effect passes).
// Nothing here changes rendering.
const bool g_scaling_log = std::getenv("PS2_SCALING_LOG") != nullptr;
// PS2_DRAW_REGION_LOG=x0,y0,x1,y1: read-only. Prints one line per draw whose
// bbox crosses that screen region, with the state needed to reproduce it.
const char *const g_draw_region = std::getenv("PS2_DRAW_REGION_LOG");
// PS2_Z_TRACE=<tbp>: log the z setup of every draw that samples that texture.
const char *const g_z_trace = std::getenv("PS2_Z_TRACE");
// PS2_VU_DRAW_PROG=1: log the VU1 entry address for the shadow-pass draws.
const bool g_vu_draw_prog = std::getenv("PS2_VU_DRAW_PROG") != nullptr;
std::uint64_t g_scaling_marked = 0;
const char *const g_env_cp_trace = std::getenv("PS2_CP_TRACE");
const char *const g_env_native_dump = std::getenv("PS2_NATIVE_DUMP");
const char *const g_env_present_ar = std::getenv("PS2_PRESENT_AR");
const bool g_env_no_present_cap = std::getenv("PS2_NO_PRESENT_CAP") != nullptr;
const bool g_env_present_nearest = std::getenv("PS2_PRESENT_NEAREST") != nullptr;
const bool g_env_gs_debug = std::getenv("PS2_GS_DEBUG") != nullptr;
const char *const g_env_present_dump = std::getenv("PS2_PRESENT_DUMP");
}
}

namespace ps2::gs::gpu {

void run_hw_probe();

namespace {

enum Pipeline { kUpload, kCopyRead, kCopyWrite, kLoadClut, kDisplay, kRaster, kResolve, kSnapshot, kDecode, kBleed, kReplicate, kSoften, kShadowBlur, kPipelines };
const char *const kEntryPoints[kPipelines] = {"upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode", "bleed", "replicate", "soften", "shadow_blur"};

constexpr std::uint32_t kParamStride = 256;
constexpr std::uint32_t kClutSlots = 2048;
constexpr std::uint32_t kClutEntries = 512;
constexpr std::uint32_t kPrimWords = 28;
constexpr std::uint32_t kSetupWords = 31;
constexpr std::uint32_t kDecodedWords = 4u << 20;
// Reserved tail of the decoded buffer: temporal history of the solidified
// shadow mask (one u32 per texel, 256x256), so the thin contact shadow does not
// shimmer when the volume's stipple changes between frames.
constexpr std::uint32_t kShadowHistWords = 1u << 16;
// Actual size of the decoded texture buffer. PS2_TEX_BLEED needs two extra
// copies per texture, so the buffer is enlarged when the flag is on.
std::uint32_t g_decoded_capacity = kDecodedWords;
std::uint32_t g_decode_prims = 64;

Mode g_mode = Mode::off;
std::uint64_t g_dispatches[kPipelines] = {}, g_submits = 0;
// Bytes pushed to the GPU per submit (arena + params), for the perf report.
std::uint64_t g_upload_bytes = 0;
// Per-frame raster accounting: batches, tiles dispatched and prim-lane work.
std::uint64_t g_st_tiles = 0, g_st_total = 0, g_st_batches = 0, g_st_frames = 0;
// PS2_DRAW_CLASS diagnostic: how many draws/batches could a simple hardware
// backend handle (textured/solid, no framebuffer feedback)?
std::uint64_t g_cls_draws = 0, g_cls_textured = 0, g_cls_paletted = 0, g_cls_alpha = 0, g_cls_blend = 0, g_cls_fog = 0;
std::uint64_t g_cls_batches = 0, g_cls_feedback_batches = 0;
// PS2_HW_PREFIX=1: measure how much of the frame is a contiguous hardware-
// eligible prefix (triangles, textured, no blend, no feedback) before the
// first batch that must stay in the software raster.
const bool g_hw_prefix_on = std::getenv("PS2_HW_PREFIX") != nullptr;
std::uint64_t g_prefix_batches = 0, g_prefix_prims = 0, g_prefix_tiles = 0;
std::uint64_t g_prefix_frame = ~0ull;
bool g_prefix_open = true;
std::uint64_t g_prefix_frames = 0;
std::uint64_t g_hw_elig_batches = 0, g_hw_elig_prims = 0, g_hw_elig_tiles = 0;
std::uint64_t g_hw_runs = 0, g_hw_prev_elig = 0;
std::uint64_t g_hw_c_nofb = 0, g_hw_c_tri = 0, g_hw_c_tex = 0, g_hw_c_blend = 0, g_hw_c_dec = 0;
std::uint64_t g_hw_c_pot = 0, g_hw_c_pot_dec = 0;
const bool g_cls_on = std::getenv("PS2_DRAW_CLASS") != nullptr;

WGPUInstance g_instance = nullptr;
WGPUAdapter g_adapter = nullptr;
WGPUSurface g_surface = nullptr;
WGPUTextureFormat g_surface_format = WGPUTextureFormat_Undefined;
WGPUPresentMode g_present_mode = WGPUPresentMode_Fifo;
std::uint32_t g_surface_width = 0, g_surface_height = 0;
WGPURenderPipeline g_blit = nullptr;
WGPUBindGroup g_blit_group = nullptr;
WGPUBindGroupLayout g_blit_layout = nullptr;
WGPUBuffer g_blit_params = nullptr;
// The blit's uniform data is uploaded in the same submit that draws the blit,
// not when the frame is prepared: with separate threads the queue write and the
// submit must stay together or the staging copy can be recycled too early
// (which corrupted the params and hung the GPU).
std::uint32_t g_blit_pending[8] = {};
// Cheap second pass: blit at Resolution -> upscale to a maximized window.
WGPURenderPipeline g_up_pipeline = nullptr;
WGPUBindGroupLayout g_up_layout = nullptr;
WGPUBindGroup g_up_group = nullptr;
// Fast GSdx presentation path: hardware-bilinear texture sample instead of
// four storage-buffer texel reads per output pixel (the heavy PS2 blit shader).
WGPURenderPipeline g_ext_pipeline = nullptr;
WGPUBindGroupLayout g_ext_layout = nullptr;
WGPUBindGroup g_ext_group = nullptr;
WGPUTexture g_ext_tex = nullptr;
WGPUTextureView g_ext_tex_view = nullptr;
std::uint32_t g_ext_tex_w = 0, g_ext_tex_h = 0;
bool g_last_ext_tex = false;

static const char kExtBlitShader[] = R"WGSL(
struct VertexOut {
    @builtin(position) position: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@group(0) @binding(0) var src_tex: texture_2d<f32>;
@group(0) @binding(1) var src_sampler: sampler;

@vertex
fn vs(@builtin(vertex_index) i: u32) -> VertexOut {
    let p = vec2<f32>(f32((i << 1u) & 2u), f32(i & 2u));
    var o: VertexOut;
    o.position = vec4<f32>(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = vec2<f32>(p.x, 1.0 - p.y);
    return o;
}

@fragment
fn fs_ext(in: VertexOut) -> @location(0) vec4<f32> {
    let c = textureSample(src_tex, src_sampler, in.uv);
    return vec4<f32>(c.rgb, 1.0);
}
)WGSL";
// Dedicated presenter thread. Waiting for a swapchain image
// (wgpuSurfaceGetCurrentTexture) blocks for up to a refresh interval; doing that
// on the same thread that drains the GS commands serialised the two and capped
// the frame rate at the compositor's rate minus the GS work. The render thread
// now only submits and hands the frame over; the presenter thread waits for the
// image and blits.
std::mutex g_present_mtx;
// Serialises attach/detach/present of the swapchain surface. The Android
// background handler releases the surface while the presenter thread may be
// inside vkQueuePresentKHR; without this lock the device is lost.
std::recursive_mutex g_surface_mtx;
std::condition_variable g_present_cv;
std::thread g_present_thread;
std::uint64_t g_present_req = 0, g_present_ack = 0;
bool g_present_stop = false, g_present_async = false;
// GS drain moved to its own thread while the main thread owns the surface.
bool g_gs_threaded = false;
// wgpuDevicePoll() must not run concurrently on the same device: with the GS
// thread submitting while the main thread presents, two polls raced and the
// Vulkan device was lost (amdgpu: "CS has been cancelled").
std::mutex g_poll_mtx;

// Every queue submit and every buffer map goes through g_gpu_mtx. Without it,
// one thread can submit while the other has a buffer mapped (wgpu then aborts
// with "Buffer ... is still mapped") and the arena/param buffers race.
std::recursive_mutex g_gpu_mtx;
// Ablation switches: skip a pass entirely to see what dominates the GPU time.
bool g_ablate_raster = false; // env PS2_NO_RASTER read in init()
// PS2_DEBUG_TBP=<hex tbp>: paint the final alpha of that draw as grey (diagnostic).
const std::uint32_t g_debug_tbp = [] {
    const char *e = std::getenv("PS2_DEBUG_TBP");
    if (!e) return 0u;
    std::uint32_t v = static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16));
    if (std::strstr(e, ":cs")) v |= 0x40000000u;
    else if (std::strstr(e, ":cd")) v |= 0x80000000u;
    return v & 0x3FFFu ? (v & ~0x3FFFu) | (v & 0x3FFFu) : 0u;
}();
bool g_ablate_display = false; // env PS2_NO_DISPLAY read in init()
bool g_ablate_decode = false; // env PS2_NO_DECODE read in init()
bool g_ablate_snapshot = false;
bool g_ablate_upload = false; // env PS2_NO_UPLOAD_PASS read in init()
// PS2_UPLOAD_NATIVE (default ON): CPU-side texel uploads only fill subtexel 0.
// The decode pass reads that subtexel; reproducing the value to SCALE^2 copies
// was costing ~12 GPU points at 3x and much more at 5x. PS2_UPLOAD_NATIVE=0
// restores the old replication for A/B validation.
const bool g_upload_native = [] {
    const char *e = std::getenv("PS2_UPLOAD_NATIVE");
    return e && std::strcmp(e, "0") != 0;
}();
// The GS drain holds this while it uses the device resources; operations that
// rewrite VRAM or recreate them (state save/load, internal-scale change) take
// the same lock. It is recursive because a state save/load can be served from
// inside the drain (queue::kState) and would otherwise self-deadlock.
std::recursive_mutex g_drain_mtx;

WGPUTexture g_present_tex = nullptr;
WGPUTextureView g_present_tex_view = nullptr;
std::uint32_t g_present_tex_w = 0, g_present_tex_h = 0;
bool g_present_upscale = false;
WGPUTexture g_menu_tex = nullptr;
WGPUTextureView g_menu_view = nullptr;
WGPUSampler g_menu_sampler = nullptr;
std::uint32_t g_menu_w = 0, g_menu_h = 0;
int g_overlay_kind = 0;  // 0 = hidden, 1 = menu, 2 = Master Mode hint
std::uint64_t g_overlay_key = 0;
std::vector<std::uint32_t> g_menu_pixels;
bool g_caps_fifo = true, g_caps_immediate = false, g_caps_mailbox = false;
std::uint32_t g_field = 0, g_last_width = 0, g_last_height = 0;
bool g_have_previous = false;
std::uint32_t g_scale = 1, g_copy_words = 1u << 20, g_field_words = 1u << 19;
std::uint32_t g_last_src_w = 0, g_last_src_h = 0;
// Last frame in which the Master Mode pause menu drew its "Map" icon
// (tbp 15360/PSMT8) in the pause-icon band. The world can use the same
// texture elsewhere, so the screen region is part of the test.
std::uint64_t g_draws_this_frame = 0, g_draws_last_frame = 0;
float g_hud_xscale_cache = -1.0f;
bool g_menu_screen = false;
// Viewport chosen by the last present() call (surface pixels). submit() draws
// the blit pass into it, so the aspect selected there also sizes the output.
float g_present_vw = 0.0f, g_present_vh = 0.0f;
float g_present_dw = 0.0f, g_present_dh = 0.0f;

std::uint32_t field_base(std::uint32_t field) { return g_copy_words + (field & 1u) * g_field_words; }

bool g_timestamps = false;
// Split of the present path (image acquire / submit+encode / surface present).
double g_present_acq_ms = 0, g_present_submit_ms = 0, g_present_surf_ms = 0;
WGPUQuerySet g_queries = nullptr;
WGPUBuffer g_query_resolve = nullptr, g_query_read = nullptr;
bool g_query_pending = false, g_query_ready = false;
std::uint64_t g_measured_ns = 0, g_measured = 0, g_total_passes = 0;
WGPUDevice g_device = nullptr;
void device_poll(bool wait) {
    if (!g_device) return;
    std::lock_guard<std::mutex> lock(g_poll_mtx);
    wgpuDevicePoll(g_device, wait, nullptr);
}
WGPUQueue g_queue = nullptr;
WGPUBuffer g_vram = nullptr, g_tables = nullptr, g_params = nullptr, g_data = nullptr, g_clut = nullptr, g_scratch = nullptr, g_readback = nullptr, g_decoded = nullptr;
// PS2_HIDE_SHADOW_HOLES: body coverage (one u32 per native pixel, holding the
// frame id of the last body fragment).
WGPUBuffer g_cover = nullptr;
std::uint32_t g_decoded_used = 0;
// Hardware-render probe (PS2_HW_PROBE=<frame>): validates the wgpu render
// pipeline and decoded-texture sampling before the game triangles are routed.
WGPURenderPipeline g_hw_pipe = nullptr;
WGPUBindGroupLayout g_hw_layout = nullptr;
WGPUPipelineLayout g_hw_pl = nullptr;
WGPUBindGroup g_hw_group = nullptr;
WGPUBuffer g_hw_params = nullptr;
WGPUTexture g_hw_tex = nullptr;
WGPUTextureView g_hw_view = nullptr;
WGPURenderPipeline g_hw_tri_pipe = nullptr;
WGPUBuffer g_hw_vb = nullptr;
bool g_hw_ready = false;
bool g_probe_tri = false;
float g_probe_verts[24] = {};
float g_probe_cx = 0.0f, g_probe_cy = 0.0f, g_probe_half = 1.0f;
std::uint32_t g_probe_off = 0, g_probe_tw = 0, g_probe_th = 0;
bool g_probe_pending = false, g_probe_done = false;
std::uint64_t g_probe_frame = [] {
    const char *e = std::getenv("PS2_HW_PROBE");
    return e ? std::strtoull(e, nullptr, 10) : 0ull;
}();
bool g_rendered[512] = {};
// Draws that sampled a raster-written framebuffer copy on the native grid.
std::uint64_t g_native_feedback = 0;
bool g_decode = true;
// PS2_TEX_BLEED (default ON; PS2_TEX_BLEED=0 disables): presentation fix for the black
// "gutter" lines baked between texture islands (a 1-2 texel dark seam that the
// bilinear filter pulls into the character). It patches a *derived* RGBA copy
// (decoded[]) only; GS VRAM and the CLUT are untouched. NOT confirmed against
// PCSX2 with an opaque NPC (only ghost/cutscene references exist).
bool g_tex_bleed = true;
std::vector<std::uint32_t> g_bleed_tbps;
// PS2_TEX_GRID selects the texture sampling domain: "sub" (default) samples on
// the supersampled grid, "native" keeps the old native-grid filter for
// compatibility. Anything else falls back to the default with a warning.
std::uint32_t g_tex_grid = 0;
// PS2_SPRITE_UV=center restores the old (pixel-centre) sprite texcoords; the
// default follows the GS and samples at the pixel index.
std::uint32_t g_sprite_uv = 0;
// PS2_TRI_UV=index re-enables the experimental "pixel index" triangle
// texcoords (Etapa B). The default is the pixel centre, which is what the
// reference (PCSX2) matches.
std::uint32_t g_tri_uv = 0;
// PS2_BILIN_STEP=native (experimental, default off) replaces the sub-texel
// bilinear step by a native-texel step on draws whose texture was NOT produced
// by a draw (in_g_rendered == 0). PS2_BILIN_MODE=A|B picks the tap value:
// A = centre sub-texel of the native texel, B = SCALE x SCALE average.
bool g_bilin_step_native = false;
// PS2_BILIN_STEP=writer: native step only where every page of the used UV rect
// was last written by an upload or by the savestate (not by a textured draw).
bool g_bilin_step_writer = false;
// PS2_BILIN_EXCLUDE=<tbp list>: never apply the native step to these textures
// (used with the writer criterion to isolate a render target).
std::vector<std::uint32_t> g_bilin_exclude;

// PS2_DUMP_VRAM_TEX=<tbp,...> + PS2_DUMP_VRAM_FRAME=<frame>: opt-in diagnostic
// readback of the GPU VRAM. Writes PPM (converted to PNG outside) and never
// touches the framebuffer.
struct TexDumpInfo {
    std::uint32_t tbp = 0, tbw = 0, psm = 0, tw = 0, th = 0, clut = 0, cpsm = 0, csa = 0;
    int u0 = 0, v0 = 0, u1 = -1, v1 = -1;
};
std::map<std::uint32_t, TexDumpInfo> g_dump_info;
bool g_dump_on = false;
std::uint64_t g_dump_frame = ~0ull;
std::vector<std::uint32_t> g_dump_tbps;
std::uint32_t g_dump_fb = ~0u;
bool g_tint = false;
std::int64_t g_dump_at_draw = -1;
// PS2_WRITER_EXACT=1: mark only the pages the destination bbox really touches
// (page rows/columns) instead of the whole [lo,hi) address interval.
bool g_writer_exact = false;
std::uint32_t g_bilin_mode = 0;
// PS2_TEX_PER_PIXEL=1: evaluate the texture coordinate once per native pixel
// (at the pixel centre) instead of once per sub-pixel. The GS rasterizer has no
// sub-pixel texture precision, so at 2x+ the per-sub-pixel evaluation blends the
// pixel with its 2-4 neighbours and every 1:1 sprite/scenery layer turns into a
// translucent blur ("ghost"). Off by default while it is being validated.
std::uint32_t g_tex_per_pixel = 0;
// Sprite texture-coordinate offset, in native pixels. The GS samples a sprite's
// texture at the pixel centre with a quarter-pixel bias; without it every texel
// is bilinearly mixed with its neighbour, which softens the whole 2D layer and
// draws a translucent rim around characters and scenery. Measured against a
// nearest sample: 0.25 halves the pixels that get blended. PS2_SPRITE_OFF
// overrides it for experiments.
std::uint32_t g_sprite_off = 0;
std::vector<std::uint32_t> g_bilin_tbps;
// PS2_UI_SUB_TBP=<lista>: TBPs da camera de UI que ficam na grade sub-texel
// (feixe/anel do efeito de save). Opt-in para teste.
std::vector<std::uint32_t> g_ui_sub_tbps;
// PS2_RT_SUBGRID_EXCEPT: TBPs that keep the native texel grid even when
// PS2_RT_SUBGRID forces every framebuffer-sourced texture to the sub grid.
// The save-point effect textures are small (32x32/64x64) and were native in
// the default configuration; the sub grid turned them into hard streaks.
// The list is game knowledge (like the GameDB): the save-point beam/disc
// (14416..14450, 14424) and the particle dots (14940) must stay on the native
// grid. PS2_RT_SUBGRID_EXCEPT=<list> replaces it for experiments.
std::vector<std::uint32_t> g_rt_subgrid_except = {14432u, 14440u, 14448u, 14416u, 14450u, 14424u, 14940u};
// Texture Filtering=Bilinear samples these render-target TBPs on the native
// texel grid (minimap + save effect). Other textures keep the sub grid.
std::vector<std::uint32_t> g_native_tbps = {14416u, 14450u, 14928u, 14944u,
                                            15072u, 15136u, 15200u};
// Small textures (fonts/icons/sprites) are magnified a lot on screen, so the
// supersampled sub-grid makes them look nearest. Up to this size they also use
// the native bilinear grid when Texture Filtering=Bilinear.
std::uint32_t g_native_max_tex = 64;
// Native-grid sampling also applies to draws whose texture is magnified by at
// least this factor on screen. Off by default: the cutscene camera magnifies
// the painted background layers (sky, curtains, walls), and sampling those on
// the native grid reads a single sub-texel of each upscaled texel, which shows
// up as vertical bands across their smooth gradients. The explicit TBP list
// above and the UI camera still pick the native grid where it is wanted.
// PS2_NATIVE_MAG=<factor> re-enables the criterion for experiments.
float g_native_mag = 0.0f;
// PS2_RT_SUBGRID: draws that read a render target keep the sub-texel grid even
// when the native-grid criteria above select them. A texture produced by draws
// holds SCALE x SCALE sub-texels per native texel, so the native grid (one
// sub-texel per sample) makes the bloom/glow sprites copy a hard, displaced
// slice of the framebuffer; the sub grid averages the sub-texels, which is what
// the GS bilinear filter does. Opt-in, no effect when unset.
bool g_rt_subgrid = false;
// PS2_RT_SOFT: when reading a render target, average the 2x2 sub-texels around
// the native texel centre. Takes the hard edge off the glow/bloom layers (which
// minify the framebuffer) at the cost of a slightly softer image. Opt-in.
bool g_rt_soft = false;
// PS2_FBA_ALPHA: emulate the fixed 0x80 alpha the GS stores in a 32-bit
// framebuffer when FBA=0 (PSMCT24 stores 0). Opt-in diagnostic.
bool g_fba_alpha = false;
// PS2_NATIVE_TGT: render the post-effect (downscale) draws into a native-scale
// target, like PCSX2's nativeScaling=2. Opt-in for now.
bool g_native_tgt = false;
// PS2_BLEND4=plain: bilinear of RGB and A independently (what the GS does).
// The default weights the colour by alpha, which removes the "ghost" outline
// around cutscene sprites but also changes the look of soft 2D effects.
std::uint32_t g_blend4_plain = 0;
// PS2_Z_ROUND=1: round the interpolated z to the nearest integer instead of
// flooring it. The GS keeps the fractional part of the z gradient; the outline
// hull of this game's characters is only a few LSB behind the model, and the
// flooring made the hull tie with the model (the depth test is <=) and paint
// black triangles over arms/chests.
std::uint32_t g_z_round = 0;
// Obsolete: covered by the distance-based edge rule in gs.wgsl (see
// PS2_EDGE_EPS). Kept so old launch scripts keep parsing.
std::uint32_t g_edge_fix = 0;
// PS2_EDGE_EPS=<px> (default 0.02): width, in native pixels, of the band where
// a sample exactly on a triangle edge is assigned by the top-left rule. The
// GS rasterizes on a 1/16 sub-pixel grid, so edges shared by two triangles are
// exact and belong to exactly one of them. The previous implementation grew
// *both* triangles' edges by 0.5 px (PS2_EDGE_GROW), which closed the cracks
// but double-covered the shared edge: on the alpha-blended sky and on the
// semi-transparent character passes that drew bright 1 px lines along every
// triangle edge ("visible wireframe"). The distance form below only moves the
// boundary to the inclusive side, so it closes cracks without overlapping.
std::uint32_t g_edge_eps = 0;
// Unused (was the 0.5 px edge grow). Kept in the param block for compatibility.
float g_edge_grow = 0.0f;
// PS2_TEX_SMOOTH=<texels> (default 0.5): wider tent filter for magnified small
// world textures. The in-game banners/signs use 64x128 and 128x128 raster art
// with 1-texel strokes; at 2x+ the internal grid turns their staircases into
// hard blocks ("blocky" letters). A fraction of a texel of extra filtering
// softens the steps. Only magnified perspective draws with textures <=128x128
// are flagged; the HUD, the body atlas (512x256) and 1:1 layers are untouched.
// 0 disables it (original GS bilinear); 0.7-1.0 is noticeably softer.
// PS2_TEX_SMOOTH: 0 = GS bilinear (default). The bicubic is a large code block
// whose registers are allocated for the whole raster shader even when disabled,
// so it is compiled in only when asked for (see the SMOOTH pipeline constant).
float g_tex_smooth = 0.0f;
// PS2_FADE_SCALE=<k>: controlled A/B for the per-frame fade scalar. Scales the
// vertex alpha of the body (tbp 15872) and of both cel-shading passes (14272),
// and also the alpha-test AREF of the body (the game scales both together).
float g_fade_scale = 1.0f;
// PS2_Z_STRICT=1: GEQUAL rejects coplanar geometry (z <= old) instead of
// accepting it. Our float z interpolation can be a few LSB away from the GS
// fixed-point setup, and the game's 1-3 px self-shadow triangles sit exactly
// on the skin, so GEQUAL let them through and they blend black over the body.
std::uint32_t g_z_strict = 0;
// PS2_ALPHA_TEST=1: run the GS alpha test with the real TEST register fields
// (ATST bits 0-2, AREF bits 3-10) for every draw. The legacy path gates it on
// bit 0 of TEST (the low bit of ATST) and reads the fields shifted by one, so
// draws with ATST=NEVER (0) skipped the test entirely and painted black.
std::uint32_t g_alpha_test = 0;
// PS2_SHADOW_BIAS=<n>: push the character self-shadow pass (ATST=0 3D draws)
// n LSBs towards the far plane so it loses the GEQUAL test against the body.
std::uint32_t g_shadow_bias = 0;
// Toon-outline hull. The game draws an untextured, ATST=0, multiply-blended
// inverted hull over each character (prim tristrip/triangle, ALPHA=0x44,
// vertex colour black, texture 14272 with TME off) as a 1-pixel ink outline.
// Its fragments are meant to lose the GEQUAL depth test against the body; on
// this supersampled/sub-grid rasterizer the hull wins at shared polygon edges
// and inside narrow gaps, painting hard black wedges over NPCs (worse at
// spawn, where the hull alpha is lower). Our replay of the reference PCSX2 GS
// dump shows this pass only as a thin rim, so it is dropped by default.
//   PS2_OUTLINE=0 skip the hull (the holes stay visible as background)
//   PS2_OUTLINE=1 (default) keep it exactly as the game submits it
//   PS2_OUTLINE=2 keep it with a relative depth bias (PS2_OUTLINE_BIAS)
std::uint32_t g_outline_mode = 1;
std::uint32_t g_outline_bias = 4;
// PS2_OUTLINE_ALPHA=<0..128> (default 44): cap the alpha used by the
// untextured self-shadow hull. The game fades/ghosts NPCs by scaling the same
// vertex alpha; with a high alpha the multiply pass darkens whatever is behind
// the character to black, while the reference (PCSX2 GS dump of the same NPC,
// shuriken mode) shows only a soft band (alpha ~44). 0 disables the cap.
std::uint32_t g_outline_alpha_cap = 0;
// PS2_SHADOW_FADE=1: drop the character's black shadow overlay only while the
// character body is fading in (its vertex alpha is low). During an area load
// the NPCs appear translucent; the black overlay then darkens the background
// showing through and reads as black triangles. When the body is solid the
// overlay is the normal cel-shading and stays.
bool g_shadow_fade = false;
std::uint32_t g_last_body_alpha = 255;
// PS2_RT_CENTRE (default on with PS2_RT_SUBGRID): framebuffer-sourced sprites
// sample at the pixel centre. PS2_RT_CENTRE=0 keeps the GS edge convention.
bool g_rt_centre = true;
// PS2_RT_SHIFT=<texels>: extra offset on framebuffer-sourced sprite lookups.
// Diagnostic: finds the exact alignment of the glow layer against the scene.
float g_rt_shift = 0.0f;
// PS2_RT_DIM=<0..1>: scale the alpha of the framebuffer-sourced composite draws.
// Diagnostic: our glow layer carries more weight than the reference, which is
// what makes its edges look doubled/hard.
float g_rt_dim = 1.0f;
// PS2_HALF_PIXEL=<px>: rasterization half-pixel bias, matching the PCSX2 GameDB
// halfPixelOffset for this game. 0 keeps the current behaviour.
float g_half_pixel = 0.0f;
// PS2_DRAW_SKIP / PS2_DRAW_ONLY: ranges of draw indices (commit order, same as
// the TSV "idx") to drop or to keep. Opt-in diagnostic, no other effect.
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_draw_skip, g_draw_only;
// Which writer last touched each 8 KiB VRAM page: >= 0 draw index, -1 upload,
// -2 local->local copy, -3 state load/unknown. Informative only (PS2_DRAW_LOG).
std::int64_t g_page_writer[512] = {};
std::int64_t g_batch_writer = -4;
bool g_batch_tme = false;
std::uint64_t g_params_size = 0, g_data_size = 0;
WGPUBindGroupLayout g_layout = nullptr;
WGPUPipelineLayout g_pipeline_layout = nullptr;
WGPUBindGroup g_group = nullptr;
WGPUComputePipeline g_pipelines[kPipelines] = {};

struct Command {
    Pipeline pipeline;
    std::uint32_t x, y;
    std::uint32_t param;
};

struct CommandInfo {
    std::size_t index;
    std::uint32_t values[8];
};
std::vector<CommandInfo> g_command_info;
std::FILE *g_profile_out = nullptr;
std::uint64_t g_profile_from = 0, g_profile_to = 0;
WGPUQuerySet g_profile_queries = nullptr;
WGPUBuffer g_profile_resolve = nullptr, g_profile_read = nullptr;

std::vector<Command> g_commands;
std::vector<std::array<std::uint32_t, kParamStride / 4>> g_param_records;
struct Arena {
    std::unique_ptr<std::uint32_t[]> words;
    std::size_t used = 0, capacity = 0;

    std::uint32_t *grow(std::size_t count) {
        if (used + count > capacity) {
            std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 20);
            while (next < used + count) next *= 2;
            auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            if (used) std::memcpy(bigger.get(), words.get(), used * 4);
            words = std::move(bigger);
            capacity = next;
        }
        std::uint32_t *at = words.get() + used;
        used += count;
        return at;
    }
    std::size_t size() const { return used; }
    bool empty() const { return !used; }
    void clear() { used = 0; }
    std::uint32_t *data() { return words.get(); }
    std::uint32_t &operator[](std::size_t i) { return words[i]; }
} g_arena;
std::uint32_t g_clut_slot = 0, g_clut_loads = 0, g_texflushes = 0;

struct Image {
    bool active = false;
    std::uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, rrw = 0, total = 0, done = 0, bpp = 32, lead_bits = 0, id = 0;
    std::vector<std::uint8_t> pending;
} g_image;
std::uint32_t g_image_ids = 0;

struct Range {
    std::uint64_t lo = ~0ull, hi = 0;
    bool overlaps(std::uint64_t a, std::uint64_t b) const { return lo < b && a < hi; }
    void add(std::uint64_t a, std::uint64_t b) {
        lo = std::min(lo, a);
        hi = std::max(hi, b);
    }
};

struct Batch {
    std::vector<std::uint32_t> prims;
    std::vector<std::uint32_t> setups;
    std::vector<std::uint32_t> boxes;
    std::uint64_t key = ~0ull;
    int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
    bool zte = false, zwrite = false;
    std::uint32_t texflushes = 0;
    std::uint32_t rows = 0; // PS2_DRAW_LOG rows buffered for this batch
    int rx0 = 0, ry0 = 0, rx1 = -2, ry1 = -2;
    Range fb_range, z_range;
} g_batch;

struct SetupCache {
    std::uint32_t generation = ~0u, clut = ~0u;
    std::uint64_t attr = ~0ull;
    // Signature of every state register make_setup reads. The cache used to be
    // keyed only on attr/clut/generation, so a draw that changed only TEST,
    // ALPHA, ZBUF, FRAME or TEX0 (very common between a body and its shadow
    // pass) reused the previous setup and rendered with the wrong alpha/z test.
    std::uint64_t sig = ~0ull;
    std::uint32_t setup[kSetupWords] = {};
    std::uint32_t flags = 0;
    std::uint64_t key = 0;
    Range tex;
} g_setup_cache;

// --- PS2_DRAW_LOG=<frame> (opt-in, read only) ------------------------------
// One TSV row per draw of the selected frame. Rows are buffered at draw time
// and written when the batch is flushed, because only then is it known whether
// the texture was decoded (setup[24]). No rendering state is modified.
struct DrawRow {
    std::uint64_t idx = 0;
    std::uint32_t prim = 0, fst = 0, tme = 0;
    std::uint32_t tbp0 = 0, tbw = 0, psm = 0, tw = 0, th = 0;
    std::uint64_t tex1 = 0;
    std::uint64_t clamp_raw = 0;
    std::uint32_t fbp = 0, fbw = 0, fbpsm = 0;
    std::uint32_t abe = 0;
    std::uint64_t alpha_raw = 0;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    float dudx = 0.0f, dvdy = 0.0f;
    std::uint32_t flags = 0, in_g_rendered = 0;
    std::string last_writer;
    std::string fonte;
    float uniform = -1.0f;
    std::uint32_t f_bilinear = 0, sub_grid = 0, flags_final = 0, step_native = 0;
};
std::vector<DrawRow> g_rows;
std::size_t g_rows_start = 0;
std::FILE *g_draw_log = nullptr;
bool g_draw_log_given_up = false;
bool g_draw_log_on = false;
std::uint64_t g_draw_log_frame = ~0ull;
std::uint64_t g_draw_idx = 0;
std::uint64_t g_draw_frame_seen = ~0ull;

bool in_ranges(const std::vector<std::pair<std::uint32_t, std::uint32_t>> &r, std::uint64_t i) {
    for (const auto &e : r)
        if (i >= e.first && i <= e.second) return true;
    return false;
}

bool draw_skipped(std::uint64_t idx) {
    if (!g_draw_only.empty()) return !in_ranges(g_draw_only, idx);
    if (!g_draw_skip.empty()) return in_ranges(g_draw_skip, idx);
    // PS2_SKIP_ENTRY=a,b,... : drop draws produced by these VU1 program entries.
    // Diagnostic for the character's second (stale) pass, which uses distinct
    // entry points from the main pass (0x02F8 / 0x0A58 in bug_personagem).
    static const std::vector<std::uint32_t> skip_entries = [] {
        std::vector<std::uint32_t> v;
        if (const char *spec = std::getenv("PS2_SKIP_ENTRY")) {
            const char *p = spec;
            while (*p) {
                unsigned a = 0; int used = 0;
                if (std::sscanf(p, "%x%n", &a, &used) == 1) { v.push_back(a); p += used; }
                while (*p == ',' || *p == ' ') ++p;
                if (!used) break;
            }
        }
        return v;
    }();
    if (!skip_entries.empty()) {
        const std::uint32_t e = ps2::vu::current_entry();
        for (std::uint32_t s : skip_entries) if (s == e) return true;
    }
    return false;
}

const char *writer_name(std::int64_t w, char (&buf)[32]) {
    if (w >= 0) {
        std::snprintf(buf, sizeof buf, "draw:%lld", static_cast<long long>(w));
        return buf;
    }
    return w == -1 ? "upload" : w == -2 ? "local_copy" : w == -3 ? "state" : "draw:?";
}

void resolve_batch_rows(Batch &b, std::uint32_t prims) {
    if (prims == 0 || b.rows == 0) return;
    const std::size_t have = g_rows.size() - g_rows_start;
    const std::size_t count = std::min<std::size_t>(b.rows, have);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t *setup = b.setups.data() + b.prims[i * kPrimWords] * kSetupWords;
        DrawRow &row = g_rows[g_rows_start + i];
        row.fonte = setup[24] != 0xFFFFFFFFu ? "decoded" : "vram";
        row.sub_grid = (g_tex_grid && setup[24] == 0xFFFFFFFFu && (setup[0] & 2u)) ? 1u : 0u;
    }
    b.rows = 0;
}

// Defined after read_back(): the uniform-block column needs a VRAM readback.
void finalize_draw_log();
// ---------------------------------------------------------------------------

struct PreOp {
    bool clut = false;
    std::uint32_t rec[12] = {};
    Range range;
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, image = 0;
};

bool uploads_overlap(const PreOp &a, const PreOp &b) {
    if (a.image && a.image == b.image) return false;
    if (!a.range.overlaps(b.range.lo, b.range.hi)) return false;
    if (a.rec[0] != b.rec[0] || a.rec[1] != b.rec[1] || a.rec[2] != b.rec[2]) return true;
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1;
}

// Uploads and CLUT loads run before the pending primitive batch unless they touch memory it reads or writes.
std::vector<PreOp> g_pre;
std::vector<Range> g_batch_reads;

int g_tiles_per_row = 128;
std::vector<std::uint32_t> g_tile_count(128 * 128), g_tile_fill(128 * 128);
std::vector<std::uint32_t> g_touched;      // tile indices touched by the batch
std::vector<std::uint32_t> g_touched_xy;   // same order: x | (y << 16)

WGPUStringView view(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

void page_size(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: pw = 64; ph = 64; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMT4: pw = 128; ph = 128; break;
    default: pw = 64; ph = 32; break;
    }
}

Range region(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(std::min(page(x0, y0), static_cast<std::uint64_t>(bp) * 256), page(x1, y1) + 8192);
    return r;
}

std::uint32_t z_max(std::uint32_t psm) {
    switch (psm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

std::uint32_t push_params(const std::initializer_list<std::uint32_t> values) {
    std::array<std::uint32_t, kParamStride / 4> record{};
    std::size_t i = 0;
    for (std::uint32_t v : values) record[i++] = v;
    g_param_records.push_back(record);
    return static_cast<std::uint32_t>(g_param_records.size() - 1);
}

void dispatch_linear(Pipeline p, std::uint32_t items, std::uint32_t param) {
    const std::uint32_t groups = (items + 63) / 64;
    if (!groups) return;
    g_commands.push_back({p, std::min(groups, 1024u), (groups + 1023) / 1024, param});
}

constexpr std::uint32_t kCacheWords = 4u << 20;
constexpr std::size_t kCacheMinBytes = 256;

struct CacheEntry {
    std::uint64_t key;
    std::uint32_t offset, words;
    std::size_t bytes;
    std::uint64_t used;
};

WGPUBuffer g_cache = nullptr;
std::vector<std::uint32_t> g_cache_copy;
std::deque<CacheEntry> g_cache_ring;
std::unordered_multimap<std::uint64_t, CacheEntry *> g_cache_index;
std::unordered_map<std::uint64_t, std::uint32_t> g_cache_seen;
std::uint32_t g_cache_head = 0;
std::uint64_t g_serial = 1;

std::uint64_t content_key(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ull;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    };
    const std::size_t step = std::max<std::size_t>(8, (n / 64) & ~static_cast<std::size_t>(7));
    std::uint64_t v;
    for (std::size_t i = 0; i + 8 <= n; i += step) {
        std::memcpy(&v, p + i, 8);
        mix(v);
    }
    v = 0;
    std::memcpy(&v, p + n - std::min<std::size_t>(n, 8), std::min<std::size_t>(n, 8));
    mix(v);
    return h;
}

bool cache_find(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    if (g_cache_copy.empty()) return false;
    const auto [first, last] = g_cache_index.equal_range(key);
    for (auto it = first; it != last; ++it) {
        CacheEntry &e = *it->second;
        if (e.bytes != n || std::memcmp(g_cache_copy.data() + e.offset, bytes, n) != 0) continue;
        e.used = g_serial;
        offset = e.offset;
        return true;
    }
    return false;
}

bool cache_insert(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    if (g_cache_copy.empty()) return false;
    const auto words = static_cast<std::uint32_t>((n + 3) / 4 + 1);
    if (words > kCacheWords / 4) return false;
    const auto evict_front = [] {
        CacheEntry &front = g_cache_ring.front();
        if (front.used == g_serial) return false;
        const auto [first, last] = g_cache_index.equal_range(front.key);
        for (auto it = first; it != last; ++it)
            if (it->second == &front) {
                g_cache_index.erase(it);
                break;
            }
        g_cache_ring.pop_front();
        return true;
    };
    if (g_cache_head + words > kCacheWords) {
        while (!g_cache_ring.empty() && g_cache_ring.front().offset >= g_cache_head)
            if (!evict_front()) return false;
        g_cache_head = 0;
    }
    while (!g_cache_ring.empty() && g_cache_ring.front().offset < g_cache_head + words)
        if (!evict_front()) return false;
    offset = g_cache_head;
    std::uint32_t *to = g_cache_copy.data() + offset;
    to[words - 1] = 0;
    to[words - 2] = 0;
    std::memcpy(to, bytes, n);
    wgpuQueueWriteBuffer(g_queue, g_cache, static_cast<std::uint64_t>(offset) * 4, to, static_cast<std::uint64_t>(words) * 4);
    g_cache_ring.push_back({key, offset, words, n, g_serial});
    g_cache_index.emplace(key, &g_cache_ring.back());
    g_cache_head += words;
    return true;
}

std::uint32_t arena_append(const void *bytes, std::size_t size) {
    const std::uint32_t offset = static_cast<std::uint32_t>(g_arena.size());
    const std::size_t words = (size + 3) / 4 + 1;
    std::uint32_t *to = g_arena.grow(words);
    to[words - 2] = 0;
    to[words - 1] = 0;
    std::memcpy(to, bytes, size);
    return offset;
}

float u2f(std::uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

struct Span {
    std::int16_t ty, tx0, tx1;
};
std::vector<Span> g_spans;
std::vector<std::uint32_t> g_span_start;

void add_spans(const std::uint32_t *rec, std::uint32_t lo, std::uint32_t hi) {
    const int sc = static_cast<int>(g_scale);
    const int tx0 = static_cast<int>(lo & 0xFFFFu) * sc / 16, ty0 = static_cast<int>(lo >> 16) * sc / 16;
    const int tx1 = (static_cast<int>(hi & 0xFFFFu) * sc + sc - 1) / 16, ty1 = (static_cast<int>(hi >> 16) * sc + sc - 1) / 16;
    const auto whole = [&] {
        for (int ty = ty0; ty <= ty1; ++ty) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(tx0), static_cast<std::int16_t>(tx1)});
    };
    // The edge-span math below is expensive (three slopes, two divisions and a
    // per-row scan in doubles). For a small bbox the whole rectangle is only a
    // handful of tiles, and binning it whole is cheaper than the math; the
    // raster shader still tests the real triangle per pixel. The pause/menu
    // scenes have thousands of small UI triangles, so this is a large win.
    static const int whole_tiles = [] {
        const char *e = std::getenv("PS2_SPAN_WHOLE_TILES");
        return e ? std::atoi(e) : 64;
    }();
    if (rec[1] != 0 || tx1 - tx0 < 2 ||
        (whole_tiles > 0 && (tx1 - tx0 + 1) * (ty1 - ty0 + 1) <= whole_tiles)) {
        whole();
        return;
    }
    const double x[3] = {u2f(rec[4]), u2f(rec[6]), u2f(rec[8])}, y[3] = {u2f(rec[5]), u2f(rec[7]), u2f(rec[9])};
    const double inv = u2f(rec[10]);
    static const int kEdges[3][2] = {{1, 2}, {2, 0}, {0, 1}};
    double m[3], q[3];
    int kind[3];
    for (int e = 0; e < 3; ++e) {
        const int a = kEdges[e][0], b = kEdges[e][1];
        const double ca = (y[a] - y[b]) * inv, cb = (x[b] - x[a]) * inv, cc = (x[a] * y[b] - x[b] * y[a]) * inv;
        if (!std::isfinite(ca) || !std::isfinite(cb) || !std::isfinite(cc)) {
            whole();
            return;
        }
        kind[e] = ca > 0.0 ? 1 : ca < 0.0 ? -1 : 0;
        m[e] = kind[e] ? -cb / ca : cb;
        q[e] = kind[e] ? -cc / ca : cc;
    }
    const double span = 16.0 / static_cast<double>(sc);
    for (int ty = ty0; ty <= ty1; ++ty) {
        const double y0 = ty * span - 1.0, y1 = (ty + 1) * span + 1.0;
        double left = -1e30, right = 1e30;
        bool empty = false;
        for (int e = 0; e < 3; ++e) {
            const double a0 = m[e] * y0, a1 = m[e] * y1;
            if (kind[e] == 0) empty = empty || std::max(a0, a1) + q[e] < 0.0;
            else if (kind[e] > 0) left = std::max(left, std::min(a0, a1) + q[e]);
            else right = std::min(right, std::max(a0, a1) + q[e]);
        }
        left -= 1.0;
        right += 1.0;
        if (empty || left > right) continue;
        const int rx0 = std::max(tx0, static_cast<int>(std::floor(std::max(left, -1.0) / span)));
        const int rx1 = std::min(tx1, static_cast<int>(std::floor(std::min(right, 4096.0) / span)));
        if (rx0 <= rx1) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(rx0), static_cast<std::int16_t>(rx1)});
    }
}

bool reads_own_word(const std::uint32_t *rec, const std::uint32_t *setup) {
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if (rec[1] != 1 || (setup[0] & (16u | 16384u)) != 16u || setup[12] != setup[1] || setup[13] != setup[2]) return false;
    float f[6], uv[6];
    std::memcpy(f, rec + 4, sizeof f);
    std::memcpy(uv, rec + 15, sizeof uv);
    const float du = (uv[3] - uv[0]) / 16.0f, dv = (uv[4] - uv[1]) / 16.0f;
    if (f[2] == 0.0f || f[3] == 0.0f || std::fabs(du - f[2]) > 0.0005f * std::fabs(f[2]) || std::fabs(dv - f[3]) > 0.0005f * std::fabs(f[3])) return false;
    const int x0 = static_cast<int>(rec[2] & 0xFFFFu), y0 = static_cast<int>(rec[2] >> 16), x1 = static_cast<int>(rec[3] & 0xFFFFu), y1 = static_cast<int>(rec[3] >> 16);
    const auto texel = [](float a, float b, float origin, float span, int p) {
        return static_cast<int>(std::floor((a + (b - a) * ((static_cast<float>(p) - origin) / span)) / 16.0f));
    };
    for (const int y : {y0, y1})
        if (texel(uv[1], uv[4], f[1], f[3], y) != y) return false;
    const int ox = texel(uv[0], uv[3], f[0], f[2], x0) - x0;
    if (texel(uv[0], uv[3], f[0], f[2], x1) - x1 != ox) return false;
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    if (ox == 0) return tpsm == fpsm || (wide(fpsm) && wide(tpsm));
    const bool half = fpsm == PSMCT16 || fpsm == PSMCT16S;
    return half && tpsm == fpsm && (ox == 8 || ox == -8) && x1 - x0 < 8 && (x0 & 8) == (x1 & 8) && ((x0 ^ 8) == x0 + ox);
}

Range read_range(const std::uint32_t *rec, const std::uint32_t *setup, const Range &whole) {
    if (rec[1] != 1 || !(setup[0] & 16u)) return whole;
    float uv[6];
    std::memcpy(uv, rec + 15, sizeof uv);
    const int u0 = static_cast<int>(std::floor(std::min(uv[0], uv[3]) / 16.0f)) - 1, u1 = static_cast<int>(std::ceil(std::max(uv[0], uv[3]) / 16.0f)) + 1;
    const int v0 = static_cast<int>(std::floor(std::min(uv[1], uv[4]) / 16.0f)) - 1, v1 = static_cast<int>(std::ceil(std::max(uv[1], uv[4]) / 16.0f)) + 1;
    const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
    if (u0 < 0 || v0 < 0 || u1 >= tw || v1 >= th) return whole;
    return region(setup[12], setup[13], setup[14], u0, v0, u1, v1);
}

Range pages(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(page(x0, y0), page(x1, y1) + 8192);
    return r;
}

void mark_rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = true;
}

void mark_written(const Range &r, std::int64_t w) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_page_writer[(at >> 13) & 511u] = w;
}

void mark_written_exact(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1, std::int64_t w) {
    std::uint32_t pw = 64, ph = 32;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    for (int y = y0 / static_cast<int>(ph); y <= y1 / static_cast<int>(ph); ++y)
        for (int x = x0 / static_cast<int>(pw); x <= x1 / static_cast<int>(pw); ++x) {
            const std::uint64_t at = static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(x) + static_cast<std::uint64_t>(y) * per_row) * 8192;
            g_page_writer[(at >> 13) & 511u] = w;
        }
}

bool pages_static_exact(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw = 64, ph = 32;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    for (int y = y0 / static_cast<int>(ph); y <= y1 / static_cast<int>(ph); ++y)
        for (int x = x0 / static_cast<int>(pw); x <= x1 / static_cast<int>(pw); ++x) {
            const std::uint64_t at = static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(x) + static_cast<std::uint64_t>(y) * per_row) * 8192;
            const std::int64_t w = g_page_writer[(at >> 13) & 511u];
            if (w != -1 && w != -3) return false;
        }
    return true;
}

bool rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192)
        if (g_rendered[(at >> 13) & 511u]) return true;
    return false;
}

struct Decode {
    std::uint32_t setup, offset, words, out;
};
std::vector<Decode> g_decodes;

// PS2_TEX_BLEED: the decoded texture is kept read-only in `offset` and the
// bleeded result is written to `dst`, so the dispatch has no read/write race.
struct Bleed {
    std::uint32_t setup, src, words, dst;
};
std::vector<Bleed> g_bleeds;
// PS2_SOFT_TEX: decoded text atlas -> softened copy (see fn soften in gs.wgsl).
struct Soften {
    std::uint32_t setup, src, words, dst;
};
std::vector<Soften> g_softens;
// PS2_SHADOW_MASK_FBP: solidified copy of the cast-shadow mask (see fn
// shadow_blur). The composite samples it as a decoded texture.
struct ShadowBlur {
    std::uint32_t setup, words, dst, blend;
};
std::vector<ShadowBlur> g_shadow_blurs;

// PS2_TEX_BLEED_LOG=<frame>: once, at that frame, read back the source and the
// bleeded copies and report how many texels changed (per texture and CLUT).
std::uint64_t g_bleed_log_frame = ~0ull;
bool g_bleed_logged = false;
struct BleedSlot {
    std::uint32_t tbp, clut, csa, src, dst, words, tw, th;
};
std::vector<BleedSlot> g_bleed_slots;
bool g_bleed_slots_overflow = false;
std::uint32_t g_bleed_skipped = 0;

void plan_decodes(std::uint32_t prims) {
    Batch &b = g_batch;
    g_decodes.clear();
    g_bleeds.clear();
    g_softens.clear();
    g_shadow_blurs.clear();
    // PS2_BLEED_TRACE=<frame>: once from that frame on, list the flushes that
    // contain the body atlas (tbp 15872) and how many primitives they carry.
    static const char *const btrace_env = std::getenv("PS2_BLEED_TRACE");
    static const std::uint64_t btrace_at = btrace_env ? std::strtoull(btrace_env, nullptr, 0) : 0;
    static int btrace_shown = 0;
    if (g_tex_bleed && btrace_at && ps2::frame_count() >= btrace_at && btrace_shown < 40) {
        const std::uint32_t setups0 = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
        std::uint32_t body = 0;
        for (std::uint32_t i = 0; i < setups0; ++i)
            if (b.setups[i * kSetupWords + 12] == 15872u) ++body;
        if (body) {
            ++btrace_shown;
            std::fprintf(stderr, "[btrace] f%llu flush prims %u setups %u body %u\n",
                         static_cast<unsigned long long>(ps2::frame_count()), prims, setups0, body);
        }
    }
    if (!g_decode) return;
    // PS2_SOFT_TEX: the text atlases are drawn in small batches (a few prims),
    // which the size gate below would skip; they still need their decoded copy
    // (that is where the softening is applied).
    bool soft_batch = false;
    const bool want_shadow = g_shadow_blur && g_shadow_mask_fbp != 0u && g_decode;
    if ((g_env_soft_tex && g_scale >= 2u && !g_soft_tbps.empty()) || want_shadow) {
        const std::uint32_t n0 = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
        for (std::uint32_t i = 0; i < n0 && !soft_batch; ++i) {
            const std::uint32_t *w = b.setups.data() + i * kSetupWords;
            if (!(w[0] & 2u)) continue;
            if (g_env_soft_tex && g_scale >= 2u)
                for (std::uint32_t t : g_soft_tbps)
                    if (t == w[12]) { soft_batch = true; break; }
            if (!soft_batch && want_shadow && w[12] == g_shadow_mask_fbp && w[14] == 0x01u && w[1] == 0u)
                soft_batch = true;
        }
    }
    if (prims <= g_decode_prims && !soft_batch) return;
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        std::uint32_t *w = b.setups.data() + i * kSetupWords;
        if (!(w[0] & 2u)) continue;
        // PS2_SHADOW_MASK_FBP: the composite reads a C24 shadow mask that is a
        // sparse shadow-volume stencil. Build a native-resolution copy with the
        // coverage dilated (fn shadow_blur) and let the composite sample that
        // (same shape, solid instead of stipple dots at 2x+).
        if (g_shadow_blur && g_shadow_mask_fbp != 0u && w[12] == g_shadow_mask_fbp &&
            w[14] == 0x01u && w[1] == 0u) {
            const std::uint32_t stw = 1u << (w[15] & 0xFFu), sth = 1u << (w[15] >> 8);
            const std::uint32_t words = 1u << ((w[15] & 0xFFu) + (w[15] >> 8));
            if (g_decoded_used + words <= g_decoded_capacity) {
                const std::uint32_t out = g_decoded_used;
                w[24] = out;
                // One temporal blend per frame; extra batches in the same frame
                // just refresh the history (no compounding).
                static std::uint64_t hist_frame = ~0ull;
                std::uint32_t blend;
                if (ps2::frame_count() != hist_frame) {
                    hist_frame = ps2::frame_count();
                    blend = 176u | (80u << 16); // old/new weights out of 256
                } else {
                    blend = 0u | (256u << 16);
                }
                g_shadow_blurs.push_back({i, words, out, blend});
                g_decoded_used += words;
                if (std::getenv("PS2_SHADOW_DEBUG"))
                    std::fprintf(stderr, "[shadow] f%llu blur tbp %u %ux%u words %u\n",
                                 (unsigned long long)ps2::frame_count(), w[12], stw, sth, words);
            }
            continue;
        }
        bool shared = false;
        for (const Decode &d : g_decodes) {
            const std::uint32_t *o = b.setups.data() + d.setup * kSetupWords;
            bool same = (o[0] & 32768u) == (w[0] & 32768u);
            for (int k : kKey) same = same && o[k] == w[k];
            if (same) {
                w[24] = d.out;
                shared = true;
                break;
            }
        }
        if (shared) continue;
        const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
        const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
        const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
        if (!inside(mu, w[18], tw) || !inside(mv, w[19], th)) continue;
        const std::uint32_t words = 1u << (tw + th);
        bool bleed = false;
        if (g_tex_bleed) {
            const std::uint32_t tpsm = w[14];
            const bool paletted = tpsm == 0x14u || tpsm == 0x13u || tpsm == 0x1Bu;
            for (std::uint32_t t : g_bleed_tbps) bleed = bleed || t == w[12];
            bleed = bleed && paletted && words >= 32u * 32u;
        }
        // The dispatch never writes its source and reads a separate copy, so
        // the result does not depend on thread order. Two copies of the texture
        // are needed when the bleed is on.
        // PS2_SOFT_TEX: soften the decoded copy of the listed text atlases.
        bool soft = false;
        if (g_env_soft_tex && g_scale >= 2u)
            for (std::uint32_t t : g_soft_tbps) soft = soft || t == w[12];
        const std::uint32_t alloc = words * (1u + (bleed ? 1u : 0u) + (soft ? 1u : 0u));
        if (g_decoded_used + alloc > g_decoded_capacity) {
            if (bleed) ++g_bleed_skipped;
            continue;
        }
        // PS2_SOFT_TEX: the text atlases are static (uploaded once / restored by
        // the savestate), so they are decoded even when their pages count as
        // "rendered"; otherwise they are sampled from VRAM and there is no
        // per-texture copy to soften (the per-pixel alternative costs the whole
        // raster entry point its registers).
        if (!soft && g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1))) continue;
        const std::uint32_t after_bleed = g_decoded_used + words;
        const std::uint32_t soft_dst = g_decoded_used + (bleed ? 2u : 1u) * words;
        const std::uint32_t out = soft ? soft_dst : (bleed ? after_bleed : g_decoded_used);
        w[24] = out;
        g_decodes.push_back({i, g_decoded_used, words, bleed ? after_bleed : out});
        if (soft) g_softens.push_back({i, bleed ? after_bleed : g_decoded_used, words, soft_dst});
        if (bleed) {
            g_bleeds.push_back({i, g_decoded_used, words, out});
            if (g_bleed_slots.size() < 4096)
                g_bleed_slots.push_back({w[12], w[22], w[17], g_decoded_used, out, words, tw, th});
            else
                g_bleed_slots_overflow = true;
        }
        g_decoded_used += alloc;
    }
}

std::uint32_t snapshot_batch(std::uint32_t prims, std::uint32_t &lo, std::uint32_t &hi) {
    Batch &b = g_batch;
    lo = hi = 0;
    if (g_ablate_snapshot || g_batch_reads.empty()) return 0;
    const Range fb = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    const Range z = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    const auto written = [&](const Range &t) { return t.overlaps(fb.lo, fb.hi) || (b.zwrite && t.overlaps(z.lo, z.hi)); };
    bool any = false;
    for (const Range &t : g_batch_reads) any = any || written(t);
    if (!any) return 0;
    Range shared;
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
        const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
        if (!(setup[0] & 2u) || reads_own_word(rec, setup)) continue;
        const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
        const Range t = read_range(rec, setup, region(setup[12], setup[13], setup[14], 0, 0, tw - 1, th - 1));
        for (const Range *w : {&fb, b.zwrite ? &z : nullptr})
            if (w && t.overlaps(w->lo, w->hi)) shared.add(std::max(t.lo, w->lo), std::min(t.hi, w->hi));
    }
    if (shared.lo >= shared.hi) return 0;
    lo = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.lo, kMemorySize) / 4);
    hi = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.hi, kMemorySize) / 4);
    if (hi <= lo) return 0;
    const std::uint32_t words = (hi - lo) * g_scale * g_scale;
    dispatch_linear(kSnapshot, words, push_params({lo, words}));
    return words;
}

void note_raster(std::uint32_t prims, std::uint32_t tiles, std::uint32_t entries, std::uint32_t snapshot) {
    if (const char *tr = g_env_draw_trace) {
        unsigned long long a = 0, z = 0;
        if (std::sscanf(tr, "%llu,%llu", &a, &z) == 2 && frame_count() >= a && frame_count() <= z) {
            const std::uint32_t *st = g_batch.setups.data();
            std::fprintf(stderr, "[draw] prims %u bbox %d %d %d %d s0 %08X s7 %08X s8 %02X s9 %08X tex0 %08X %u %u %04X zn %d\n",
                         prims, g_batch.minx, g_batch.miny, g_batch.maxx, g_batch.maxy, st[0], st[7], st[8], st[9],
                         st[12], st[13], st[14], st[15], g_batch.zwrite ? 1 : 0);
            std::fprintf(stderr, "        cpsm %u csa %u clslot %u cbp %08X texa %08X\n",
                         st[16], st[17], st[22], static_cast<unsigned>(g_state.ctx[0].tex0 >> 37) & 0x3FFFu, st[20]);
        }
    }
    if (!g_profile_out) return;
    const Batch &b = g_batch;
    const std::uint32_t *first = b.setups.data();
    std::uint32_t textured = 0;
    for (std::uint32_t i = 0; i < prims; ++i) textured += (b.setups[b.prims[i * kPrimWords] * kSetupWords] & 2u) ? 1u : 0u;
    g_command_info.push_back({g_commands.size(), {prims, tiles, entries, snapshot, b.prims[1], first[3] | (first[14] << 8) | (first[6] << 16), first[0], textured}});
}

std::uint64_t g_flush_calls = 0, g_flush_prims = 0;
// Presentation reuse: when the game did not emit new raster/upload work, the
// heavy blit (32 storage reads per pixel + FXAA) is reused and only the cheap
// scale-to-window pass runs. This is the normal 30 fps-content case on a 60 Hz
// display; the image is identical (the game itself presents the same frame).
std::uint64_t g_last_heavy_batches = ~0ull, g_last_heavy_uploads = ~0ull;
std::uint32_t g_last_heavy_key[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
bool g_present_heavy = true;
bool g_present_tex_fresh = true;
std::uint64_t g_present_heavy_count = 0, g_present_reuse_count = 0;
const bool g_env_present_reuse_log = std::getenv("PS2_PRESENT_REUSE_LOG") != nullptr;
// PS2_NO_PRESENT_REUSE=1 disables the reuse path (A/B and debugging).
const bool g_env_no_present_reuse = std::getenv("PS2_NO_PRESENT_REUSE") != nullptr;
double g_batch_t_spans = 0, g_batch_t_plan = 0, g_batch_t_snap = 0, g_batch_t_fill = 0;
bool g_batch_stats = std::getenv("PS2_BATCH_STATS") != nullptr;
inline double batch_now() {
    return g_batch_stats ? std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() : 0.0;
}

void flush_batch() {
    Batch &b = g_batch;
    if (b.prims.empty()) {
        b.key = ~0ull;
        return;
    }
    const std::uint32_t prims = static_cast<std::uint32_t>(b.prims.size() / kPrimWords);
    if (g_cls_on) {
        ++g_cls_batches;
        for (std::uint32_t i = 0; i < prims; ++i) {
            const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
            if (setup[0] & 2u) {
                ++g_cls_textured;
                const std::uint32_t tpsm = setup[14] & 0xFFu;
                if (tpsm == 0x13u || tpsm == 0x14u || tpsm == 0x1Bu) ++g_cls_paletted;
            }
        }
    }
    ++g_flush_calls;
    g_flush_prims += prims;
    {
        // Diagnostic: which batches write into the low VRAM region (the cached
        // sky texture at tbp 0 lives there).
        static const char *wf = std::getenv("PS2_FB_WRITE_LOG");
        if (wf) {
            const unsigned long long target = std::strtoull(wf, nullptr, 10);
            if (ps2::frame_count() == target) {
                const Range fr = region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
                if (fr.hi > 0 && fr.lo < 2097152ull) {
                    const std::uint32_t *s0 = b.setups.data();
                    std::fprintf(stderr,
                                 "[fbw] f%llu idx %llu prims %u fbp %u fbw %u psm %02X bbox %d,%d..%d,%d range %llu..%llu tbp %u prim %08X\n",
                                 static_cast<unsigned long long>(ps2::frame_count()),
                                 static_cast<unsigned long long>(g_draw_idx), prims, b.fbp, b.fbw, b.fpsm,
                                 b.minx, b.miny, b.maxx, b.maxy,
                                 static_cast<unsigned long long>(fr.lo),
                                 static_cast<unsigned long long>(fr.hi),
                                 static_cast<unsigned>(g_state.ctx[0].tex0) & 0x3FFFu, s0 ? s0[0] : 0u);
                }
            }
        }
    }
    const double t0 = batch_now();
    g_touched.clear();
    g_touched_xy.clear();
    g_spans.clear();
    g_span_start.resize(prims + 1);
    for (std::uint32_t i = 0; i < prims; ++i) {
        g_span_start[i] = static_cast<std::uint32_t>(g_spans.size());
        add_spans(b.prims.data() + i * kPrimWords, b.boxes[i * 2], b.boxes[i * 2 + 1]);
        for (std::size_t k = g_span_start[i]; k < g_spans.size(); ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t)
                if (!g_tile_count[t]++) {
                    g_touched.push_back(t);
                    g_touched_xy.push_back(static_cast<std::uint32_t>(tx) | (static_cast<std::uint32_t>(sp.ty) << 16));
                }
        }
    }
    g_span_start[prims] = static_cast<std::uint32_t>(g_spans.size());
    const double t1 = batch_now();
    plan_decodes(prims);
    if (!g_probe_pending && !g_probe_done && g_probe_frame && ps2::frame_count() >= g_probe_frame) {
        for (std::uint32_t i = 0; i < prims; ++i) {
            const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
            if (rec[1] != 0u || !(setup[0] & 2u) || setup[24] == 0u ||
                setup[24] == 0xFFFFFFFFu || setup[24] >= g_decoded_capacity) continue;
            const std::uint32_t tw = setup[15] & 0xFFu, th = setup[15] >> 8;
            const bool fst = (setup[0] & 16u) != 0u;
            const float px[3] = {u2f(rec[4]), u2f(rec[6]), u2f(rec[8])};
            const float py[3] = {u2f(rec[5]), u2f(rec[7]), u2f(rec[9])};
            float cx = 0.0f, cy = 0.0f;
            for (int k = 0; k < 3; ++k) { cx += px[k]; cy += py[k]; }
            cx /= 3.0f; cy /= 3.0f;
            float half = 1.0f;
            for (int k = 0; k < 3; ++k) half = std::max(half, std::max(std::fabs(px[k] - cx), std::fabs(py[k] - cy)));
            for (int k = 0; k < 3; ++k) {
                const std::uint32_t col = rec[12 + k];
                const float u = u2f(rec[15 + k * 3]);
                const float v = u2f(rec[16 + k * 3]);
                const float q = u2f(rec[17 + k * 3]);
                float un, vn;
                if (fst) { un = (u + 0.5f) / static_cast<float>(1u << tw); vn = (v + 0.5f) / static_cast<float>(1u << th); }
                else { const float iq = q > 0.0f ? 1.0f / q : 1.0f; un = u * iq; vn = v * iq; }
                g_probe_verts[k * 8 + 0] = px[k];
                g_probe_verts[k * 8 + 1] = py[k];
                g_probe_verts[k * 8 + 2] = un;
                g_probe_verts[k * 8 + 3] = vn;
                g_probe_verts[k * 8 + 4] = static_cast<float>(col & 0xFFu) / 255.0f;
                g_probe_verts[k * 8 + 5] = static_cast<float>((col >> 8) & 0xFFu) / 255.0f;
                g_probe_verts[k * 8 + 6] = static_cast<float>((col >> 16) & 0xFFu) / 255.0f;
                g_probe_verts[k * 8 + 7] = static_cast<float>((col >> 24) & 0xFFu) / 255.0f;
            }
            g_probe_off = setup[24]; g_probe_tw = 1u << tw; g_probe_th = 1u << th;
            g_probe_cx = cx; g_probe_cy = cy; g_probe_half = half;
            g_probe_tri = true; g_probe_pending = true; g_probe_done = true;
            break;
        }
    }
    const double t2 = batch_now();
    resolve_batch_rows(b, prims);
    const std::uint32_t prim_offset = arena_append(b.prims.data(), b.prims.size() * 4);
    const std::uint32_t setup_offset = arena_append(b.setups.data(), b.setups.size() * 4);
    if (!g_ablate_decode) {
        for (const Decode &d : g_decodes) dispatch_linear(kDecode, d.words, push_params({setup_offset + d.setup * kSetupWords, d.offset, d.words}));
        for (const Bleed &bd : g_bleeds) dispatch_linear(kBleed, bd.words, push_params({setup_offset + bd.setup * kSetupWords, bd.src, bd.words, bd.dst}));
        for (const Soften &sf : g_softens) dispatch_linear(kSoften, sf.words, push_params({setup_offset + sf.setup * kSetupWords, sf.src, sf.words, sf.dst}));
    }
    for (const ShadowBlur &sb : g_shadow_blurs) dispatch_linear(kShadowBlur, sb.words, push_params({setup_offset + sb.setup * kSetupWords, 0u, sb.words, sb.dst, g_decoded_capacity, sb.blend}));
    std::uint32_t total = 0;
    for (std::uint32_t t : g_touched) total += g_tile_count[t];
    const std::uint32_t tiles = static_cast<std::uint32_t>(g_touched.size());
    const std::uint32_t tile_offset = static_cast<std::uint32_t>(g_arena.size());
    const std::uint32_t list_offset = tile_offset + tiles * 2 + 2;
    const std::uint32_t list_words = (total + 1) / 2;
    std::uint32_t *grown = g_arena.grow(tiles * 2 + 2 + list_words);
    if (list_words) grown[tiles * 2 + 2 + list_words - 1] = 0;
    std::uint32_t cursor = 0;
    for (std::uint32_t i = 0; i < tiles; ++i) {
        const std::uint32_t t = g_touched[i];
        // The x/y pair was recorded when the tile was first touched: deriving
        // it here cost two integer divisions per tile (g_tiles_per_row is not a
        // power of two at every internal scale).
        grown[i * 2] = g_touched_xy[i];
        grown[i * 2 + 1] = cursor;
        g_tile_fill[t] = cursor;
        cursor += g_tile_count[t];
    }
    grown[tiles * 2] = 0;
    grown[tiles * 2 + 1] = cursor;
    auto *halves = reinterpret_cast<std::uint16_t *>(grown + tiles * 2 + 2);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        for (std::uint32_t k = g_span_start[i]; k < g_span_start[i + 1]; ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t) halves[g_tile_fill[t]++] = index;
        }
    }
    for (std::uint32_t t : g_touched) g_tile_count[t] = 0;
    const double t3 = batch_now();
    std::uint32_t snapshot_lo, snapshot_hi;
    const std::uint32_t snapshot = snapshot_batch(prims, snapshot_lo, snapshot_hi);
    if (g_cls_on && snapshot) ++g_cls_feedback_batches;
    const double t4 = batch_now();
    std::uint32_t rt_shift_bits = 0;
    std::memcpy(&rt_shift_bits, &g_rt_shift, sizeof rt_shift_bits);
    std::uint32_t rt_dim_bits = 0;
    std::memcpy(&rt_dim_bits, &g_rt_dim, sizeof rt_dim_bits);
    std::uint32_t hp_bits = 0;
    std::memcpy(&hp_bits, &g_half_pixel, sizeof hp_bits);
    const std::uint32_t param = push_params({tile_offset, prim_offset, setup_offset, tiles, list_offset, snapshot_lo, snapshot_hi, g_tex_grid, g_sprite_uv, g_tri_uv, g_bilin_mode, g_tint ? 1u : 0u, g_tex_per_pixel, g_sprite_off, rt_shift_bits, rt_dim_bits, hp_bits, g_blend4_plain, g_z_round, g_edge_fix, g_z_strict, g_alpha_test, g_shadow_bias, g_outline_bias, g_edge_eps, g_outline_alpha_cap, f2u(g_tex_smooth), static_cast<std::uint32_t>(ps2::frame_count()), g_debug_tbp});
    note_raster(prims, tiles, total, snapshot);
    if (g_hw_prefix_on) {
        bool eligible = snapshot == 0;
        for (std::uint32_t i = 0; eligible && i < prims; ++i) {
            const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
            if (rec[1] != 0u || !(setup[0] & 2u) || (setup[0] & 8u) || setup[24] == 0u ||
                setup[24] == 0xFFFFFFFFu || setup[24] >= g_decoded_capacity) eligible = false;
        }
        if (snapshot == 0) ++g_hw_c_nofb;
        {
            bool all_tri = true, all_tex = true, no_blend = true, all_dec = true;
            for (std::uint32_t i = 0; i < prims; ++i) {
                const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
                const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
                all_tri = all_tri && rec[1] == 0u;
                all_tex = all_tex && (setup[0] & 2u) != 0u;
                no_blend = no_blend && (setup[0] & 8u) == 0u;
                all_dec = all_dec && setup[24] != 0u && setup[24] != 0xFFFFFFFFu && setup[24] < g_decoded_capacity;
            }
            if (all_tri) ++g_hw_c_tri;
            if (all_tex) ++g_hw_c_tex;
            if (no_blend) ++g_hw_c_blend;
            if (all_dec) ++g_hw_c_dec;
            if (snapshot == 0 && all_tri && all_tex && no_blend) {
                ++g_hw_c_pot;
                if (all_dec) ++g_hw_c_pot_dec;
            }
        }
        if (eligible) {
            ++g_hw_elig_batches;
            g_hw_elig_prims += prims;
            g_hw_elig_tiles += tiles;
            if (!g_hw_prev_elig) ++g_hw_runs;
            if (g_prefix_open) {
                ++g_prefix_batches;
                g_prefix_prims += prims;
                g_prefix_tiles += tiles;
            }
        } else {
            g_prefix_open = false;
        }
        g_hw_prev_elig = eligible ? 1u : 0u;
    }
    g_st_tiles += tiles;
    g_st_total += total;
    ++g_st_batches;
    if (!g_ablate_raster) g_commands.push_back({kRaster, std::min(tiles, 1024u), (tiles + 1023) / 1024, param});
    const Range fb_pages = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    mark_rendered(fb_pages);
    // Overlays without a texture (TME=0, e.g. the 18850 fade) do not count as a
    // texture writer: they must not hide the real producer of a page.
    if (g_batch_tme) {
        if (g_writer_exact) mark_written_exact(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy, g_batch_writer);
        else mark_written(fb_pages, g_batch_writer);
    }
    if (b.zwrite) {
        const Range z_pages = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
        mark_rendered(z_pages);
        if (g_batch_tme) {
            if (g_writer_exact) mark_written_exact(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy, g_batch_writer);
            else mark_written(z_pages, g_batch_writer);
        }
    }
    const double t5 = batch_now();
    g_batch_t_spans += t1 - t0;
    g_batch_t_plan += t2 - t1;
    g_batch_t_fill += t3 - t2;
    g_batch_t_snap += t4 - t3;
    b.prims.clear();
    b.setups.clear();
    b.boxes.clear();
    g_batch_reads.clear();
    b.key = ~0ull;
    b.minx = b.miny = 1 << 30;
    b.maxx = b.maxy = -1;
}

void batch_ranges() {
    Batch &b = g_batch;
    if (b.rx0 == b.minx && b.ry0 == b.miny && b.rx1 == b.maxx && b.ry1 == b.maxy) return;
    b.rx0 = b.minx;
    b.ry0 = b.miny;
    b.rx1 = b.maxx;
    b.ry1 = b.maxy;
    b.fb_range = region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.z_range = region(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
}

bool batch_conflict(const Range &r, bool clut) {
    Batch &b = g_batch;
    if (b.prims.empty()) return false;
    batch_ranges();
    if (b.fb_range.overlaps(r.lo, r.hi)) return true;
    if (b.zte && b.z_range.overlaps(r.lo, r.hi)) return true;
    if (!clut)
        for (const Range &t : g_batch_reads)
            if (t.overlaps(r.lo, r.hi)) return true;
    return false;
}

void emit_pre() {
    std::size_t i = 0;
    while (i < g_pre.size()) {
        const bool clut = g_pre[i].clut;
        std::size_t j = i + 1;
        while (j < g_pre.size() && g_pre[j].clut == clut) {
            bool overlap = false;
            if (!clut)
                for (std::size_t k = i; k < j && !overlap; ++k) overlap = uploads_overlap(g_pre[k], g_pre[j]);
            if (overlap) break;
            ++j;
        }
        const std::uint32_t count = static_cast<std::uint32_t>(j - i);
        std::uint32_t *records = g_arena.grow(count * 12u);
        const std::uint32_t offset = static_cast<std::uint32_t>(records - g_arena.data());
        std::uint32_t total = 0;
        for (std::size_t k = i; k < j; ++k) {
            std::memcpy(records + (k - i) * 12, g_pre[k].rec, sizeof g_pre[k].rec);
            if (!clut) {
                records[(k - i) * 12 + 11] = total;
                total += g_pre[k].rec[7];
            }
        }
        if (clut) g_commands.push_back({kLoadClut, 1, 1, push_params({offset, count})});
        else if (!g_ablate_upload)
            dispatch_linear(kUpload, total, push_params({offset, count, total, g_upload_native ? 1u : 0u}));
        i = j;
    }
    g_pre.clear();
}

void emit_all() {
    emit_pre();
    flush_batch();
}

bool trace_hit(std::uint64_t lo, std::uint64_t hi) {
    return g_trace_on && lo < g_trace_hi && hi > g_trace_lo;
}

void queue_pre(const PreOp &op) {
    if (batch_conflict(op.range, op.clut)) emit_all();
    g_pre.push_back(op);
}

std::uint64_t queue_upload(const std::uint8_t *bytes, std::size_t size, std::uint32_t lead_bits) {
    Image &im = g_image;
    const std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
    if (bits <= lead_bits) return 0;
    const std::uint32_t pixels = static_cast<std::uint32_t>(std::min<std::uint64_t>((bits - lead_bits) / im.bpp, im.total - im.done));
    if (!pixels) return 0;
    const std::uint64_t used = lead_bits + static_cast<std::uint64_t>(pixels) * im.bpp;
    PreOp op;
    const auto n = static_cast<std::size_t>((used + 7) / 8);
    std::uint32_t offset = 0, source = 0;
    if (n >= kCacheMinBytes && !g_env_no_upload_cache) {
        const std::uint64_t key = content_key(bytes, n);
        if (cache_find(key, bytes, n, offset) || (++g_cache_seen[key] >= 2 && cache_insert(key, bytes, n, offset))) source = 0x80000000u;
        if (g_cache_seen.size() > 65536) g_cache_seen.clear();
    }
    if (!source) offset = arena_append(bytes, n);
    const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, offset, lead_bits, im.bpp | source};
    if (const char *tr = g_env_up_trace) {
        const std::uint64_t want = std::strtoull(tr, nullptr, 10);
        if (ps2::frame_count() == want)
            std::fprintf(stderr, "[up f%llu] dbp %u dbw %u psm %02X dsax %u dsay %u rrw %u done %u pixels %u bpp %u lead %u\n",
                         (unsigned long long)ps2::frame_count(), im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay,
                         im.rrw, im.done, pixels, im.bpp, lead_bits);
    }
    // PS2_DUMP_UPLOAD=<dbp>[:<frame>]: dump the EE-side data of an upload.
    if (const char *du = std::getenv("PS2_DUMP_UPLOAD")) {
        const std::uint32_t want = static_cast<std::uint32_t>(std::strtoul(du, nullptr, 0));
        const char *colon = std::strchr(du, ':');
        const std::uint64_t want_frame = colon ? std::strtoull(colon + 1, nullptr, 10) : 0;
        if (im.dbp == want && (!want_frame || ps2::frame_count() == want_frame)) {
            char path[256];
            std::snprintf(path, sizeof path, "/tmp/upload_%u_f%llu_d%u_psm%02X.bin", im.dbp,
                          (unsigned long long)ps2::frame_count(), im.done, im.dpsm);
            if (FILE *f = std::fopen(path, "wb")) { std::fwrite(bytes, 1, n, f); std::fclose(f); }
            std::fprintf(stderr, "[dump up] f%llu dbp %u done %u n %zu -> %s\n",
                         (unsigned long long)ps2::frame_count(), im.dbp, im.done, n, path);
        }
    }
    std::memcpy(op.rec, rec, sizeof rec);
    if (g_trace_on && trace_hit(static_cast<std::uint64_t>(im.dbp) * 256u, static_cast<std::uint64_t>(im.dbp) * 256u + 8192u)) {
        std::uint32_t h = 2166136261u;
        for (std::size_t i = 0; i < n; ++i) h = (h ^ bytes[i]) * 16777619u;
        std::fprintf(stderr, "[trace up] f%llu dbp %u psm %02X dsax %u dsay %u rrw %u done %u px %u bpp %u n %zu hash %08X first %02X %02X %02X %02X\n",
                     (unsigned long long)ps2::frame_count(), im.dbp, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, im.bpp, n, h,
                     n > 0 ? bytes[0] : 0, n > 1 ? bytes[1] : 0, n > 2 ? bytes[2] : 0, n > 3 ? bytes[3] : 0);
    }
    const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
    op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                      static_cast<int>(im.dsay + last));
    op.x0 = im.dsax;
    op.x1 = im.dsax + im.rrw - 1;
    op.y0 = im.dsay + first;
    op.y1 = im.dsay + last;
    op.image = im.id;
    queue_pre(op);
    im.done += pixels;
    return used;
}

void finish_image_if_done() {
    Image &im = g_image;
    if (im.done < im.total) return;
    im.active = false;
    im.pending.clear();
    const std::uint32_t psm = im.dpsm;
    if (psm != PSMCT32 && psm != PSMCT16 && psm != PSMCT16S && psm != PSMT8 && psm != PSMT4 && psm != PSMZ32 && psm != PSMZ16 && psm != PSMZ16S) return;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, im.dbw * 64 / pw), rows = im.rrw ? im.total / im.rrw : 0;
    for (std::uint32_t py = (im.dsay + ph - 1) / ph; py < (im.dsay + rows) / ph; ++py)
        for (std::uint32_t px = (im.dsax + pw - 1) / pw; px < (im.dsax + im.rrw) / pw; ++px) {
            const std::uint32_t page = ((im.dbp * 256 + (px + py * per_row) * 8192) >> 13) & 511u;
            g_rendered[page] = false;
            g_page_writer[page] = -1;
        }
}

void flush_image() {
    Image &im = g_image;
    if (!im.active || im.pending.empty()) return;
    const std::uint64_t used = queue_upload(im.pending.data(), im.pending.size(), im.lead_bits);
    if (!used) return;
    im.pending.erase(im.pending.begin(), im.pending.begin() + static_cast<std::ptrdiff_t>(used / 8));
    im.lead_bits = static_cast<std::uint32_t>(used % 8);
    finish_image_if_done();
}

void flush_all() {
    flush_image();
    emit_all();
}

void on_error(WGPUDevice const *, WGPUErrorType type, WGPUStringView message, void *, void *) {
    std::fprintf(stderr, "[gpu] error %d: %.*s\n", static_cast<int>(type), static_cast<int>(message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length), message.data);
}

void pump() {
#ifdef __EMSCRIPTEN__
    browser_yield();
    wgpuInstanceProcessEvents(g_instance);
#else
    if (g_device) device_poll(true);
    else wgpuInstanceProcessEvents(g_instance);
#endif
}

void wait_until(const bool &flag) {
    while (!flag) pump();
}

WGPUBuffer make_buffer(std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = size;
    d.usage = usage;
    return wgpuDeviceCreateBuffer(g_device, &d);
}

void rebuild_group() {
    if (g_group) wgpuBindGroupRelease(g_group);
    WGPUBindGroupEntry e[9] = {};
    WGPUBuffer buffers[9] = {g_vram, g_tables, g_params, g_data, g_clut, g_scratch, g_cache, g_decoded, g_cover};
    for (int i = 0; i < 9; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
        e[i].buffer = buffers[i];
        e[i].size = i == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_layout;
    d.entryCount = 9;
    d.entries = e;
    g_group = wgpuDeviceCreateBindGroup(g_device, &d);
}

void ensure_capacity() {
    bool changed = false;
    const std::uint64_t data_bytes = std::max<std::uint64_t>(g_arena.size() * 4, 16);
    if (data_bytes > g_data_size) {
        if (g_data) wgpuBufferRelease(g_data);
        g_data_size = std::max<std::uint64_t>(g_data_size * 2, (data_bytes + (4u << 20) - 1) & ~((4ull << 20) - 1));
        g_data = make_buffer(g_data_size, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    const std::uint64_t param_bytes = std::max<std::uint64_t>(g_param_records.size(), 1) * kParamStride;
    if (param_bytes > g_params_size) {
        if (g_params) wgpuBufferRelease(g_params);
        g_params_size = std::max<std::uint64_t>(g_params_size * 2, std::max<std::uint64_t>(param_bytes, 64 * 1024));
        g_params = make_buffer(g_params_size, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    if (changed || !g_group) rebuild_group();
}

void profile_submit() {
    constexpr std::uint32_t kMax = 2048;
    if (!g_profile_queries) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = kMax * 2;
        g_profile_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_profile_resolve = make_buffer(kMax * 16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_profile_read = make_buffer(kMax * 16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    ensure_capacity();
    wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(g_commands.size(), kMax));
    for (std::uint32_t i = 0; i < g_commands.size(); ++i) {
        const Command &c = g_commands[i];
        WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        writes.querySet = g_profile_queries;
        writes.beginningOfPassWriteIndex = i * 2;
        writes.endOfPassWriteIndex = i * 2 + 1;
        WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        if (i < n) cd.timestampWrites = &writes;
        WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
        wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    if (n) {
        wgpuCommandEncoderResolveQuerySet(enc, g_profile_queries, 0, n * 2, g_profile_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_profile_resolve, 0, g_profile_read, 0, n * 16);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (n) {
        bool done = false;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
        cb.userdata1 = &done;
        wgpuBufferMapAsync(g_profile_read, WGPUMapMode_Read, 0, n * 16, cb);
        wait_until(done);
        const auto *t = static_cast<const std::uint64_t *>(wgpuBufferGetConstMappedRange(g_profile_read, 0, n * 16));
        std::size_t info = 0;
        for (std::uint32_t i = 0; t && i < n; ++i) {
            while (info < g_command_info.size() && g_command_info[info].index < i) ++info;
            std::fprintf(g_profile_out, "%llu %u %s %llu %u %u", static_cast<unsigned long long>(frame_count()), i, kEntryPoints[g_commands[i].pipeline],
                         static_cast<unsigned long long>(t[i * 2 + 1] > t[i * 2] ? t[i * 2 + 1] - t[i * 2] : 0), g_commands[i].x, g_commands[i].y);
            if (info < g_command_info.size() && g_command_info[info].index == i)
                for (std::uint32_t v : g_command_info[info].values) std::fprintf(g_profile_out, " %u", v);
            std::fprintf(g_profile_out, "\n");
        }
        wgpuBufferUnmap(g_profile_read);
    }
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_bleed_slots.clear();
    g_bleed_slots_overflow = false;
    g_bleed_skipped = 0;
    g_clut_loads = 0;
}

// Encodes only the presentation blit (and the optional upscale step). Kept
// separate from the GS command stream so a present can be submitted from the
// main thread while the GS thread keeps building the next frame's commands.
static void encode_blit(WGPUCommandEncoder enc, WGPUTextureView target, bool upscale) {
    const float w = static_cast<float>(g_surface_width), h = static_cast<float>(g_surface_height);
    const float aspect = g_present_vw > 0.0f && g_present_vh > 0.0f
                             ? g_present_vw / g_present_vh
                             : (g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f);
    const float vw = g_present_vw > 0.0f ? g_present_vw : std::min(w, h * aspect);
    const float vh = g_present_vh > 0.0f ? g_present_vh : vw / aspect;
    const auto draw_blit = [&](WGPUTextureView view, float x, float y, float dw, float dh) {
        WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        color.view = view;
        color.loadOp = WGPULoadOp_Clear;
        color.storeOp = WGPUStoreOp_Store;
        color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
        WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rd.colorAttachmentCount = 1;
        rd.colorAttachments = &color;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
        wgpuRenderPassEncoderSetViewport(rp, x, y, dw, dh, 0.0f, 1.0f);
        wgpuRenderPassEncoderSetPipeline(rp, g_blit);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g_blit_group, 0, nullptr);
        wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    };
    if (upscale && g_present_tex_view && g_up_group && g_up_pipeline) {
        // Heavy blit at the configured size, then a cheap scale-to-window.
        draw_blit(g_present_tex_view, 0.0f, 0.0f,
                  static_cast<float>(g_present_tex_w), static_cast<float>(g_present_tex_h));
        const float uw = std::min(w, h * aspect), uh = uw / aspect;
        WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        color.view = target;
        color.loadOp = WGPULoadOp_Clear;
        color.storeOp = WGPUStoreOp_Store;
        color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
        WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rd.colorAttachmentCount = 1;
        rd.colorAttachments = &color;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
        wgpuRenderPassEncoderSetViewport(rp, (w - uw) * 0.5f, (h - uh) * 0.5f, uw, uh, 0.0f, 1.0f);
        wgpuRenderPassEncoderSetPipeline(rp, g_up_pipeline);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g_up_group, 0, nullptr);
        wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    } else {
        const float dw = g_present_dw > 0.0f ? g_present_dw : vw;
        const float dh = g_present_dh > 0.0f ? g_present_dh : vh;
        draw_blit(target, (w - dw) * 0.5f, (h - dh) * 0.5f, dw, dh);
    }
}

static void encode_ext_blit(WGPUCommandEncoder enc, WGPUTextureView target) {
    const float w = static_cast<float>(g_surface_width), h = static_cast<float>(g_surface_height);
    const float dw = g_present_dw > 0.0f ? g_present_dw : w;
    const float dh = g_present_dh > 0.0f ? g_present_dh : h;
    WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color.view = target;
    color.loadOp = WGPULoadOp_Clear;
    color.storeOp = WGPUStoreOp_Store;
    color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
    WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rd.colorAttachmentCount = 1;
    rd.colorAttachments = &color;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
    wgpuRenderPassEncoderSetViewport(rp, (w - dw) * 0.5f, (h - dh) * 0.5f, dw, dh, 0.0f, 1.0f);
    wgpuRenderPassEncoderSetPipeline(rp, g_ext_pipeline);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g_ext_group, 0, nullptr);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
}

// Uploads the blit uniforms for the frame being drawn. Must run in the same
// submit as the blit draw.
static void upload_blit_params() {
    if (g_gs_threaded) wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, g_blit_pending, sizeof g_blit_pending);
}

// A present-only submit: nothing from g_commands/g_arena/g_params is touched, so
// it is safe while the GS thread is building the next frame.
static void submit_blit_only(WGPUTextureView target, bool upscale) {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    upload_blit_params();
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    encode_blit(enc, target, upscale);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    device_poll(false);
}

// Browsers copy writes above about 1 MiB through a slower path, so large uploads go in pieces.
void submit(WGPUTextureView present_view = nullptr, bool upscale = false, bool ext_fast = false) {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    if (g_commands.empty() && !present_view) return;
    // PS2_GPU_PROFILE also profiles the vblank/present submit: in the windowed
    // renderer nearly all GS work is submitted together with the display blit,
    // so requiring !present_view made the profiler see nothing.
    if (g_profile_out && g_timestamps && frame_count() >= g_profile_from && frame_count() < g_profile_to) {
        profile_submit();
        return;
    }
    ensure_capacity();
    if (present_view) upload_blit_params();
    g_upload_bytes += g_arena.size() * 4 + g_param_records.size() * kParamStride;
    if (!g_arena.empty()) wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    if (!g_param_records.empty()) wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    if (g_query_ready) {
        const void *mapped = wgpuBufferGetConstMappedRange(g_query_read, 0, 16);
        if (mapped) {
            std::uint64_t t[2];
            std::memcpy(t, mapped, sizeof t);
            if (t[1] > t[0]) {
                g_measured_ns += t[1] - t[0];
                ++g_measured;
            }
        }
        wgpuBufferUnmap(g_query_read);
        g_query_ready = g_query_pending = false;
    }
    const bool measure = g_timestamps && !g_query_pending;
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
    writes.querySet = g_queries;
    writes.beginningOfPassWriteIndex = 0;
    writes.endOfPassWriteIndex = 1;
    WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    if (measure) cd.timestampWrites = &writes;
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
    Pipeline current = kPipelines;
    ++g_submits;
    ++g_total_passes;
    for (const Command &c : g_commands) {
        ++g_dispatches[c.pipeline];
        if (c.pipeline != current) {
            wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
            current = c.pipeline;
        }
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
    }
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    if (measure) {
        wgpuCommandEncoderResolveQuerySet(enc, g_queries, 0, 2, g_query_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_query_resolve, 0, g_query_read, 0, 16);
    }
    if (present_view) {
        if (ext_fast && g_ext_pipeline && g_ext_group) encode_ext_blit(enc, present_view);
        else encode_blit(enc, present_view, upscale);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (g_probe_pending) run_hw_probe();
    if (measure) {
        g_query_pending = true;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
            if (status == WGPUMapAsyncStatus_Success) g_query_ready = true;
            else g_query_pending = false;
        };
        wgpuBufferMapAsync(g_query_read, WGPUMapMode_Read, 0, 16, cb);
    }
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    device_poll(false);
#endif
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

void read_back(WGPUBuffer source, std::uint64_t bytes, void *out, std::uint64_t offset = 0) {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, source, offset, g_readback, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
        if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[gpu] map failed %d\n", static_cast<int>(status));
        *static_cast<bool *>(flag) = true;
    };
    cb.userdata1 = &done;
    wgpuBufferMapAsync(g_readback, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(done);
    const void *mapped = wgpuBufferGetConstMappedRange(g_readback, 0, bytes);
    if (mapped) std::memcpy(out, mapped, bytes);
    wgpuBufferUnmap(g_readback);
}

// --- PS2_DRAW_LOG uniformity column ----------------------------------------
// CPU mirror of locate() in gs.wgsl, so the used UV rect can be mapped back to
// the storage words and each native texel's SCALE x SCALE sub-texels checked
// for equality. Read-only: it only touches a readback buffer.
namespace {
constexpr std::uint32_t kTOff32 = 0u, kTOffZ32 = 2048u, kTOff16 = 4096u, kTOff16S = 8192u;
constexpr std::uint32_t kTOffZ16 = 12288u, kTOffZ16S = 16384u, kTOff8 = 20480u, kTOff4 = 28672u;

struct TexLoc {
    std::uint32_t word, shift, mask;
};

const std::vector<std::uint32_t> &swizzle_table() {
    static std::vector<std::uint32_t> table;
    if (table.empty()) ps2::gs::swizzle_tables(table);
    return table;
}

std::uint32_t page_addr(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t pw, std::uint32_t ph) {
    const std::uint32_t per_row = std::max(1u, bw * 64u / pw);
    return bp * 256u + ((x / pw) + (y / ph) * per_row) * 8192u;
}

TexLoc locate_texel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    const std::vector<std::uint32_t> &t = swizzle_table();
    std::uint32_t a = 0, shift = 0, mask = 0xFFFFFFFFu;
    switch (psm) {
    case 0x30u: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOffZ32 + (y & 31u) * 64u + (x & 63u)]; break;
    case 0x31u: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOffZ32 + (y & 31u) * 64u + (x & 63u)]; mask = 0xFFFFFFu; break;
    case 0x01u: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOff32 + (y & 31u) * 64u + (x & 63u)]; mask = 0xFFFFFFu; break;
    case 0x02u: a = page_addr(bp, bw, x, y, 64, 64) + t[kTOff16 + (y & 63u) * 64u + (x & 63u)]; shift = (a & 2u) * 8u; mask = 0xFFFFu; break;
    case 0x0Au: a = page_addr(bp, bw, x, y, 64, 64) + t[kTOff16S + (y & 63u) * 64u + (x & 63u)]; shift = (a & 2u) * 8u; mask = 0xFFFFu; break;
    case 0x32u: a = page_addr(bp, bw, x, y, 64, 64) + t[kTOffZ16 + (y & 63u) * 64u + (x & 63u)]; shift = (a & 2u) * 8u; mask = 0xFFFFu; break;
    case 0x3Au: a = page_addr(bp, bw, x, y, 64, 64) + t[kTOffZ16S + (y & 63u) * 64u + (x & 63u)]; shift = (a & 2u) * 8u; mask = 0xFFFFu; break;
    case 0x13u: a = page_addr(bp, bw, x, y, 128, 64) + t[kTOff8 + (y & 63u) * 128u + (x & 127u)]; shift = (a & 3u) * 8u; mask = 0xFFu; break;
    case 0x14u: {
        const std::uint32_t n = t[kTOff4 + (y & 127u) * 128u + (x & 127u)];
        a = page_addr(bp, bw, x, y, 128, 128) + n / 2u;
        shift = (a & 3u) * 8u + (n & 1u) * 4u;
        mask = 0xFu;
        break;
    }
    case 0x1Bu: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOff32 + (y & 31u) * 64u + (x & 63u)]; shift = 24u; mask = 0xFFu; break;
    case 0x24u: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOff32 + (y & 31u) * 64u + (x & 63u)]; shift = 24u; mask = 0xFu; break;
    case 0x2Cu: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOff32 + (y & 31u) * 64u + (x & 63u)]; shift = 28u; mask = 0xFu; break;
    default: a = page_addr(bp, bw, x, y, 64, 32) + t[kTOff32 + (y & 31u) * 64u + (x & 63u)]; break;
    }
    return TexLoc{(a & 0x3FFFFFu) >> 2u, shift, mask};
}

struct TexKey {
    std::uint32_t tbp, tbw, psm, tw, th;
    bool operator<(const TexKey &o) const {
        if (tbp != o.tbp) return tbp < o.tbp;
        if (tbw != o.tbw) return tbw < o.tbw;
        if (psm != o.psm) return psm < o.psm;
        if (tw != o.tw) return tw < o.tw;
        return th < o.th;
    }
};

// Fraction (0..100) of the native texels in [u0..u1]x[v0..v1] whose
// SCALE x SCALE sub-texels are all equal. -1 when the range cannot be read.
float uniform_fraction(const TexKey &k, int u0, int v0, int u1, int v1) {
    const int maxx = (1 << k.tw) - 1, maxy = (1 << k.th) - 1;
    u0 = std::clamp(u0, 0, maxx); u1 = std::clamp(u1, 0, maxx);
    v0 = std::clamp(v0, 0, maxy); v1 = std::clamp(v1, 0, maxy);
    if (u0 > u1 || v0 > v1) return -1.0f;
    std::uint32_t lo = ~0u, hi = 0;
    for (int y = v0; y <= v1; ++y)
        for (int x = u0; x <= u1; ++x) {
            const TexLoc l = locate_texel(k.psm, k.tbp, k.tbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            lo = std::min(lo, l.word);
            hi = std::max(hi, l.word);
        }
    const std::uint64_t words = static_cast<std::uint64_t>(hi - lo + 1) * g_scale * g_scale;
    if (words == 0 || words * 4 > static_cast<std::uint64_t>(g_copy_words) * 4) return -1.0f;
    std::vector<std::uint32_t> tex(words);
    read_back(g_vram, words * 4, tex.data(), static_cast<std::uint64_t>(lo) * g_scale * g_scale * 4);
    std::uint64_t total = 0, uniform = 0;
    for (int y = v0; y <= v1; ++y)
        for (int x = u0; x <= u1; ++x) {
            const TexLoc l = locate_texel(k.psm, k.tbp, k.tbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            const std::uint32_t base = (l.word - lo) * g_scale * g_scale;
            const std::uint32_t first = (tex[base] >> l.shift) & l.mask;
            bool same = true;
            for (std::uint32_t s = 1; s < g_scale * g_scale && same; ++s) same = ((tex[base + s] >> l.shift) & l.mask) == first;
            ++total;
            uniform += same ? 1u : 0u;
        }
    return total ? 100.0f * static_cast<float>(uniform) / static_cast<float>(total) : -1.0f;
}
} // namespace

void finalize_draw_log() {
    if (!g_draw_log_on || g_rows.empty()) return;
    if (ps2::frame_count() < g_draw_log_frame) return;
    submit();
    if (const char *pd = std::getenv("PS2_PAGE_DUMP")) {
        const std::uint32_t want = static_cast<std::uint32_t>(std::strtoul(pd, nullptr, 0));
        std::uint32_t seen[8][3] = {};
        int shown = 0;
        for (const DrawRow &r : g_rows) {
            if (r.tbp0 != want || !r.tme || shown >= 8) continue;
            bool dup = false;
            for (int i = 0; i < shown; ++i)
                dup = dup || (seen[i][0] == r.psm && seen[i][1] == r.tw && seen[i][2] == r.th);
            if (dup) continue;
            seen[shown][0] = r.psm; seen[shown][1] = r.tw; seen[shown][2] = r.th;
            ++shown;
            const Range pg = pages(r.tbp0, r.tbw, r.psm, 0, 0, static_cast<int>(r.tw) - 1, static_cast<int>(r.th) - 1);
            std::fprintf(stderr, "[pages] tbp %u psm %02X %dx%d:", r.tbp0, r.psm, r.tw, r.th);
            for (std::uint64_t at = pg.lo; at < pg.hi; at += 8192)
                std::fprintf(stderr, " %lld", static_cast<long long>(g_page_writer[(at >> 13) & 511u]));
            std::fprintf(stderr, "\n");
        }
    }
    std::map<TexKey, std::array<int, 4>> rects;
    for (const DrawRow &r : g_rows) {
        if (!r.tme || r.u0 < 0) continue;
        auto it = rects.find(TexKey{r.tbp0, r.tbw, r.psm, r.tw, r.th});
        if (it == rects.end()) {
            rects.emplace(TexKey{r.tbp0, r.tbw, r.psm, r.tw, r.th}, std::array<int, 4>{r.u0, r.v0, r.u1, r.v1});
        } else {
            it->second[0] = std::min(it->second[0], r.u0);
            it->second[1] = std::min(it->second[1], r.v0);
            it->second[2] = std::max(it->second[2], r.u1);
            it->second[3] = std::max(it->second[3], r.v1);
        }
    }
    std::map<TexKey, float> frac;
    for (const auto &kv : rects) frac[kv.first] = uniform_fraction(kv.first, kv.second[0], kv.second[1], kv.second[2], kv.second[3]);
    if (!g_draw_log && !g_draw_log_given_up) {
        char path[512];
        std::snprintf(path, sizeof path, "evidencias/ETAPA_E/T1/draws_%llu.tsv", static_cast<unsigned long long>(g_draw_log_frame));
        g_draw_log = std::fopen(path, "w");
        if (!g_draw_log) {
            std::fprintf(stderr, "[gpu] PS2_DRAW_LOG: cannot open %s\n", path);
            g_draw_log_given_up = true;
            g_rows.clear();
            return;
        }
        std::fprintf(g_draw_log,
                     "idx\tprim\tfst\ttme\ttbp0\ttbw\tpsm\ttw\tth\ttex1_raw\tmmag\tmmin\tlcm\tl\tk\tclamp_raw\t"
                     "fbp\tfbw\tfbpsm\tabe\talpha_raw\tbbox_screen\tuv_min\tuv_max\tdudx\tdvdy\tflags\t"
                     "in_g_rendered\tfonte\tlast_writer\tuniform_pct\tf_bilinear\tsub_grid\tflags_final\tstep_native\n");
    }
    if (!g_draw_log) { g_rows.clear(); return; }
    for (const DrawRow &r : g_rows) {
        const std::uint64_t tex1 = r.tex1;
        float u = -1.0f;
        if (r.tme) {
            auto it = frac.find(TexKey{r.tbp0, r.tbw, r.psm, r.tw, r.th});
            if (it != frac.end()) u = it->second;
        }
        std::fprintf(g_draw_log,
                     "%llu\t%u\t%u\t%u\t%u\t%u\t%02X\t%u\t%u\t%016llX\t%u\t%u\t%u\t%u\t%u\t%016llX\t"
                     "%u\t%u\t%02X\t%u\t%08llX\t%d,%d,%d,%d\t%d,%d\t%d,%d\t%.4f\t%.4f\t%08X\t%u\t%s\t%s\t%.1f\t%u\t%u\t%08X\t%u\n",
                     static_cast<unsigned long long>(r.idx), r.prim, r.fst, r.tme, r.tbp0, r.tbw, r.psm,
                     r.tw, r.th, static_cast<unsigned long long>(tex1), static_cast<std::uint32_t>((tex1 >> 5) & 3u),
                     static_cast<std::uint32_t>((tex1 >> 8) & 7u), static_cast<std::uint32_t>(tex1 & 1u),
                     static_cast<std::uint32_t>((tex1 >> 19) & 1u), static_cast<std::uint32_t>((tex1 >> 20) & 0xFu),
                     static_cast<unsigned long long>(r.clamp_raw), r.fbp, r.fbw, r.fbpsm, r.abe,
                     static_cast<unsigned long long>(r.alpha_raw), r.x0, r.y0, r.x1, r.y1, r.u0, r.v0, r.u1, r.v1,
                     r.dudx, r.dvdy, r.flags, r.in_g_rendered, r.fonte.empty() ? "?" : r.fonte.c_str(),
                     r.last_writer.c_str(), u, r.f_bilinear, r.sub_grid, r.flags_final, r.step_native);
    }
    g_rows.clear();
    g_rows_start = 0;
}

std::uint32_t dump_decode(std::uint32_t psm, std::uint32_t raw, const std::uint32_t *clut, std::uint32_t csa) {
    switch (psm) {
    case 0x13u: case 0x1Bu: return clut[raw & 255u];
    case 0x14u: case 0x24u: case 0x2Cu: return clut[(((csa & 15u) * 16u) + (raw & 15u)) & 511u];
    default: return raw;
    }
}

void write_ppm(const char *path, int w, int h, const std::vector<std::uint8_t> &px) {
    std::FILE *f = std::fopen(path, "wb");
    if (!f) { std::fprintf(stderr, "[dump] cannot open %s\n", path); return; }
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    std::fwrite(px.data(), 1, px.size(), f);
    std::fclose(f);
    std::fprintf(stderr, "[dump] %s %dx%d\n", path, w, h);
}

void dump_fb(std::uint32_t fbp, const char *suffix = "") {
    static const std::uint32_t dump_bw = [] {
        const char *e = std::getenv("PS2_DUMP_FB_BW");
        return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 0)) : 8u;
    }();
    const std::uint32_t n = g_scale * g_scale;
    const int W = 512, H = 512;
    std::uint32_t lo = ~0u, hi = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const TexLoc l = locate_texel(0x00u, fbp, dump_bw, x, y);
            lo = std::min(lo, l.word);
            hi = std::max(hi, l.word);
        }
    std::vector<std::uint32_t> buf(static_cast<std::uint64_t>(hi - lo + 1) * n);
    read_back(g_vram, buf.size() * 4, buf.data(), static_cast<std::uint64_t>(lo) * n * 4);
    const int gw = W * g_scale, gh = H * g_scale;
    std::vector<std::uint8_t> img(static_cast<std::size_t>(gw) * gh * 3);
    std::vector<std::uint8_t> aimg(static_cast<std::size_t>(gw) * gh * 3);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const TexLoc l = locate_texel(0x00u, fbp, dump_bw, x, y);
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t c = buf[(l.word - lo) * n + k];
                const int px = x * g_scale + static_cast<int>(k % g_scale);
                const int py = y * g_scale + static_cast<int>(k / g_scale);
                const std::size_t o = (static_cast<std::size_t>(py) * gw + px) * 3;
                img[o] = c & 0xFF;
                img[o + 1] = (c >> 8) & 0xFF;
                img[o + 2] = (c >> 16) & 0xFF;
                const std::uint8_t av = static_cast<std::uint8_t>(c >> 24);
                aimg[o] = aimg[o + 1] = aimg[o + 2] = av;
            }
        }
    char path[512];
    std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_fb%u%s_grid6x.ppm", fbp, suffix);
    write_ppm(path, gw, gh, img);
    std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_fb%u%s_alpha.ppm", fbp, suffix);
    write_ppm(path, gw, gh, aimg);
}

void dump_texture(const TexDumpInfo &d, const char *suffix) {
    const std::uint32_t n = g_scale * g_scale;
        std::uint32_t lo = ~0u, hi = 0;
        for (int y = 0; y < static_cast<int>(d.th); ++y)
            for (int x = 0; x < static_cast<int>(d.tw); ++x) {
                const TexLoc l = locate_texel(d.psm, d.tbp, d.tbw, x, y);
                lo = std::min(lo, l.word);
                hi = std::max(hi, l.word);
            }
        if (hi < lo) return;
        const std::uint64_t words = static_cast<std::uint64_t>(hi - lo + 1) * n;
        std::vector<std::uint32_t> buf(words);
        read_back(g_vram, words * 4, buf.data(), static_cast<std::uint64_t>(lo) * n * 4);
        std::vector<std::uint32_t> clut(512);
        read_back(g_clut, 512 * 4, clut.data(), static_cast<std::uint64_t>(d.clut) * 512 * 4);

        std::vector<std::uint8_t> nat(static_cast<std::size_t>(d.tw) * d.th * 3);
        std::vector<std::uint8_t> alp(static_cast<std::size_t>(d.tw) * d.th * 3);
        // Raw texel indices (before the CLUT) and the CLUT itself, so a texture
        // can be compared between the recomp and a PCSX2 GS dump.
        std::vector<std::uint8_t> raw8(static_cast<std::size_t>(d.tw) * d.th * 3);
        for (int y = 0; y < static_cast<int>(d.th); ++y)
            for (int x = 0; x < static_cast<int>(d.tw); ++x) {
                const TexLoc l = locate_texel(d.psm, d.tbp, d.tbw, x, y);
                const std::uint32_t raw = (buf[(l.word - lo) * n] >> l.shift) & l.mask;
                const std::uint32_t c = dump_decode(d.psm, raw, clut.data(), d.csa);
                const std::size_t o = (static_cast<std::size_t>(y) * d.tw + x) * 3;
                nat[o] = c & 0xFF;
                nat[o + 1] = (c >> 8) & 0xFF;
                nat[o + 2] = (c >> 16) & 0xFF;
                const std::uint8_t av = static_cast<std::uint8_t>(c >> 24);
                alp[o] = av; alp[o + 1] = av; alp[o + 2] = av;
                const std::uint8_t rv = static_cast<std::uint8_t>(raw);
                raw8[o] = rv; raw8[o + 1] = rv; raw8[o + 2] = rv;
            }
        char path[512];
        std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_native.ppm", d.tbp, suffix);
        write_ppm(path, d.tw, d.th, nat);
        std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_alpha.ppm", d.tbp, suffix);
        write_ppm(path, d.tw, d.th, alp);
        std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_raw.ppm", d.tbp, suffix);
        write_ppm(path, d.tw, d.th, raw8);
        std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_clut.bin", d.tbp, suffix);
        if (std::FILE *cf = std::fopen(path, "wb")) { std::fwrite(clut.data(), 4, clut.size(), cf); std::fclose(cf); }

        const int gw = static_cast<int>(d.tw) * g_scale, gh = static_cast<int>(d.th) * g_scale;
        std::vector<std::uint8_t> grid(static_cast<std::size_t>(gw) * gh * 3);
        for (int y = 0; y < static_cast<int>(d.th); ++y)
            for (int x = 0; x < static_cast<int>(d.tw); ++x) {
                const TexLoc l = locate_texel(d.psm, d.tbp, d.tbw, x, y);
                for (std::uint32_t k = 0; k < n; ++k) {
                    const std::uint32_t raw = (buf[(l.word - lo) * n + k] >> l.shift) & l.mask;
                    const std::uint32_t c = dump_decode(d.psm, raw, clut.data(), d.csa);
                    const int px = x * g_scale + static_cast<int>(k % g_scale);
                    const int py = y * g_scale + static_cast<int>(k / g_scale);
                    const std::size_t o = (static_cast<std::size_t>(py) * gw + px) * 3;
                    grid[o] = c & 0xFF;
                    grid[o + 1] = (c >> 8) & 0xFF;
                    grid[o + 2] = (c >> 16) & 0xFF;
                }
            }
        std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_grid6x.ppm", d.tbp, suffix);
        write_ppm(path, gw, gh, grid);

        const int u0 = std::clamp(d.u0, 0, static_cast<int>(d.tw) - 1);
        const int u1 = std::clamp(d.u1, 0, static_cast<int>(d.tw) - 1);
        const int v0 = std::clamp(d.v0, 0, static_cast<int>(d.th) - 1);
        const int v1 = std::clamp(d.v1, 0, static_cast<int>(d.th) - 1);
        if (u0 <= u1 && v0 <= v1) {
            const int cw = u1 - u0 + 1, ch = v1 - v0 + 1;
            std::vector<std::uint8_t> crop(static_cast<std::size_t>(cw) * ch * 3);
            for (int y = 0; y < ch; ++y)
                std::memcpy(&crop[static_cast<std::size_t>(y) * cw * 3],
                            &nat[(static_cast<std::size_t>(v0 + y) * d.tw + u0) * 3], static_cast<std::size_t>(cw) * 3);
            std::snprintf(path, sizeof path, "evidencias/ETAPA_F/texdump_%u%s_uv.ppm", d.tbp, suffix);
            write_ppm(path, cw, ch, crop);
        }
}

// PS2_TEX_BLEED_LOG=<frame>: once, at that frame, read back what the dispatch
// actually produced (source copy vs bleeded copy) and report, per texture and
// CLUT, how many texels changed. This is the GPU result, not a CPU mirror.
static void log_bleeds() {
    if (!g_tex_bleed || g_bleed_slots.empty() || g_bleed_logged) return;
    if (g_bleed_log_frame == ~0ull || ps2::frame_count() < g_bleed_log_frame) return;
    g_bleed_logged = true;
    const std::vector<BleedSlot> slots = g_bleed_slots;
    const std::uint32_t skipped = g_bleed_skipped;
    submit();
    if (skipped) std::fprintf(stderr, "[bleed] AVISO: %u decodes pulados por falta de espaco no buffer\n", skipped);
    std::vector<std::uint32_t> seen;
    bool dumped = false;
    for (const BleedSlot &sl : slots) {
        const std::uint32_t key = sl.tbp ^ (sl.clut << 13) ^ (sl.csa << 23);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        std::vector<std::uint32_t> src(sl.words), dst(sl.words);
        read_back(g_decoded, static_cast<std::uint64_t>(sl.words) * 4, src.data(), static_cast<std::uint64_t>(sl.src) * 4);
        read_back(g_decoded, static_cast<std::uint64_t>(sl.words) * 4, dst.data(), static_cast<std::uint64_t>(sl.dst) * 4);
        std::uint32_t changed = 0;
        int first = -1;
        for (std::uint32_t i = 0; i < sl.words; ++i)
            if (src[i] != dst[i]) { ++changed; if (first < 0) first = static_cast<int>(i); }
        std::fprintf(stderr, "[bleed] tbp %u clut %u csa %u %ux%u: %u de %u texels alterados",
                     sl.tbp, sl.clut, sl.csa, 1u << sl.tw, 1u << sl.th, changed, sl.words);
        if (first >= 0) std::fprintf(stderr, " 1o (%d,%d)", first & ((1 << sl.tw) - 1), first >> sl.tw);
        std::fprintf(stderr, "\n");
        if (sl.tbp == 15872u && changed && !dumped) {
            dumped = true;
            const int z = 4, tw = 1 << sl.tw, th = 1 << sl.th;
            for (int which = 0; which < 2; ++which) {
                const std::vector<std::uint32_t> &v = which ? dst : src;
                std::vector<std::uint8_t> img(static_cast<std::size_t>(tw) * z * th * z * 3);
                for (int y = 0; y < th; ++y)
                    for (int x = 0; x < tw; ++x)
                        for (int k = 0; k < z * z; ++k) {
                            const int px = x * z + k % z;
                            const int py = y * z + k / z;
                            const std::size_t o = (static_cast<std::size_t>(py) * tw * z + px) * 3;
                            const std::uint32_t c = v[static_cast<std::size_t>(y) * tw + x];
                            img[o] = c & 0xFF; img[o + 1] = (c >> 8) & 0xFF; img[o + 2] = (c >> 16) & 0xFF;
                        }
                char path[512];
                std::snprintf(path, sizeof path, "evidencias/ETAPA_R49/imagens/texbleed_%u_clut%u_%s.ppm",
                              sl.tbp, sl.clut, which ? "dst" : "src");
                write_ppm(path, tw * z, th * z, img);
            }
        }
    }
}

void finalize_vram_dump() {
    if (g_dump_on) std::fprintf(stderr, "[dump] finalize: %zu textures queued\n", g_dump_info.size());
    if (g_dump_fb != ~0u && (g_dump_frame == ~0ull || ps2::frame_count() >= g_dump_frame)) {
        submit();
        dump_fb(g_dump_fb);
        g_dump_fb = ~0u;
    }
    if (!g_dump_on || g_dump_info.empty()) return;
    submit();
    for (auto &kv : g_dump_info) dump_texture(kv.second, "");
    g_dump_info.clear();
}
// ---------------------------------------------------------------------------

std::uint32_t make_setup(const State &st, std::uint64_t attr, std::uint32_t *w) {
    const Context &c = st.ctx[(attr >> 9) & 1u];
    static const bool no_abe = std::getenv("PS2_NO_ABE") != nullptr;
    static const bool no_zt = std::getenv("PS2_NO_ZT") != nullptr;
    std::uint32_t flags = 0;
    if (attr & 0x8u) flags |= 1u;
    if (attr & 0x10u) flags |= 2u;
    if (attr & 0x20u) flags |= 4u;
    if ((attr & 0x40u) && !no_abe) flags |= 8u;
    if (attr & 0x100u) flags |= 16u;
    if ((c.zbuf >> 32) & 1u) flags |= 32u;
    static const bool no_ate = std::getenv("PS2_NO_ALPHA_TEST") != nullptr;
    if ((c.test & 1u) && !no_ate) flags |= 64u;
    if ((c.test >> 14) & 1u) flags |= 128u;
    if ((c.test >> 15) & 1u) flags |= 256u;
    if (((c.test >> 16) & 1u) && !no_zt) flags |= 512u;
    if (st.pabe & 1u) flags |= 1024u;
    if (st.colclamp & 1u) flags |= 2048u;
    if (c.fba & 1u) flags |= 4096u;
    if ((c.tex0 >> 34) & 1u) flags |= 8192u;
    if ((c.tex1 >> 5) & 1u) flags |= 16384u;
    if ((st.texa >> 15) & 1u) flags |= 32768u;
    if (g_options.filter == 0) flags &= ~16384u;
    else if (g_options.filter == 1) flags |= 16384u;
    const std::uint32_t zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
    w[0] = flags;
    w[1] = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    w[2] = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    w[3] = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    w[4] = static_cast<std::uint32_t>(c.frame >> 32);
    w[5] = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
    // PS2_MASK_NO_ZT=1: diagnostic. Mask-RT draws run without the depth test,
    // to tell whether the shadow-volume fill is missing because of the depth
    // comparison or because of the volume geometry itself.
    static const bool mask_no_zt = std::getenv("PS2_MASK_NO_ZT") != nullptr;
    if (mask_no_zt && w[1] == g_shadow_mask_fbp) flags &= ~512u;
    w[0] = flags;
    w[6] = zpsm;
    w[7] = (static_cast<std::uint32_t>(c.test >> 1) & 7u) | ((static_cast<std::uint32_t>(c.test >> 12) & 3u) << 4) |
           ((static_cast<std::uint32_t>(c.test >> 17) & 3u) << 8) | ((static_cast<std::uint32_t>(c.alpha) & 0xFFu) << 12) |
           ((static_cast<std::uint32_t>(c.tex0 >> 35) & 3u) << 20) | ((static_cast<std::uint32_t>(c.clamp) & 0xFu) << 24) |
           ((static_cast<std::uint32_t>(st.scanmsk) & 3u) << 28);
    w[8] = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
    if (g_fade_scale != 1.0f && (c.tex0 & 0x3FFFu) == 15872u) {
        const float a = static_cast<float>(w[8]) * g_fade_scale;
        w[8] = static_cast<std::uint32_t>(a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a + 0.5f);
    }
    // Real GS fields for PS2_ALPHA_TEST (ATST 0-2, AREF 3-10).
    // Low half of the TEST register (ATST/AREF/AFAIL); see PS2_ALPHA_TEST.
    w[27] = static_cast<std::uint32_t>(c.test);
    w[28] = static_cast<std::uint32_t>(c.test >> 3) & 0xFFu;
    w[29] = static_cast<std::uint32_t>(c.alpha) & 0xFFu;
    w[9] = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
    w[10] = (static_cast<std::uint32_t>(c.scissor) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 16) & 0x7FFu) << 16);
    w[11] = (static_cast<std::uint32_t>(c.scissor >> 32) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 48) & 0x7FFu) << 16);
    w[12] = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    w[13] = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    w[14] = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    w[15] = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u) | (std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u) << 8);
    w[16] = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
    w[17] = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
    w[18] = (static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu) << 16);
    w[19] = (static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu) << 16);
    w[20] = (static_cast<std::uint32_t>(st.texa) & 0xFFu) | ((static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu) << 8);
    w[21] = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    w[22] = g_clut_slot;
    w[23] = z_max(zpsm);
    w[24] = 0xFFFFFFFFu;
    return flags;
}

// PCSX2's scaling-draw criterion only considers triangle-class primitives.
static inline bool rec_kind_triangle(std::uint32_t prim) { return prim == 3u || prim == 4u || prim == 5u; }

bool texel_rect(const std::uint32_t *setup, const Vertex *v, int count, std::uint32_t prim, bool fst, int rect[4]) {
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
    for (int i = 0; i < count; ++i) {
        float u, t;
        if (fst) {
            u = static_cast<float>(v[i].u) / 16.0f;
            t = static_cast<float>(v[i].v) / 16.0f;
        } else {
            const float q = prim == 6 ? v[count - 1].q : v[i].q;
            if (!(q > 0.0f) || !(v[0].q > 0.0f) || !(v[count - 1].q > 0.0f)) return false;
            u = v[i].s / q * static_cast<float>(tw);
            t = v[i].t / q * static_cast<float>(th);
        }
        if (!std::isfinite(u) || !std::isfinite(t)) return false;
        u0 = std::min(u0, u);
        u1 = std::max(u1, u);
        v0 = std::min(v0, t);
        v1 = std::max(v1, t);
    }
    const auto axis = [](std::uint32_t mode, float lo, float hi, int size, std::uint32_t clamp, int &a, int &b) {
        a = static_cast<int>(std::floor(lo)) - 1;
        b = static_cast<int>(std::ceil(hi)) + 1;
        switch (mode) {
        case 0:
            if (a < 0 || b >= size) {
                a = 0;
                b = size - 1;
            }
            return true;
        case 1:
            a = std::clamp(a, 0, size - 1);
            b = std::clamp(b, 0, size - 1);
            return true;
        case 2: {
            const int minv = static_cast<int>(clamp & 0x3FFu), maxv = static_cast<int>(clamp >> 16);
            a = std::clamp(a, minv, std::max(minv, maxv));
            b = std::clamp(b, minv, std::max(minv, maxv));
            return true;
        }
        default: return false;
        }
    };
    int ua, ub, va, vb;
    if (!axis((setup[7] >> 24) & 3u, u0, u1, tw, setup[18], ua, ub) || !axis((setup[7] >> 26) & 3u, v0, v1, th, setup[19], va, vb)) return false;
    rect[0] = std::max(ua, 0);
    rect[1] = std::max(va, 0);
    rect[2] = std::max(ub, 0);
    rect[3] = std::max(vb, 0);
    return true;
}

bool shares_frame(const std::uint32_t *setup, const Batch &b) {
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    return setup[12] == b.fbp && setup[13] == b.fbw && (setup[14] == b.fpsm || (wide(setup[14]) && wide(b.fpsm)));
}

bool drawn_under(const Batch &b, const int rect[4]) {
    const auto hits = [&](int x0, int y0, int x1, int y1) { return rect[0] <= x1 && x0 <= rect[2] && rect[1] <= y1 && y0 <= rect[3]; };
    const std::size_t prims = b.boxes.size() / 2;
    if (prims > 64) return hits(b.minx, b.miny, b.maxx, b.maxy);
    for (std::size_t i = 0; i < prims; ++i) {
        const std::uint32_t lo = b.boxes[i * 2], hi = b.boxes[i * 2 + 1];
        if (hits(static_cast<int>(lo & 0xFFFFu), static_cast<int>(lo >> 16), static_cast<int>(hi & 0xFFFFu), static_cast<int>(hi >> 16))) return true;
    }
    return false;
}

void attrs(std::uint32_t *rec, int n, const Vertex &v, bool fst, const Vertex *color) {
    const Vertex &c = color ? *color : v;
    rec[12 + n] = c.r | (static_cast<std::uint32_t>(c.g) << 8) | (static_cast<std::uint32_t>(c.b) << 16) | (static_cast<std::uint32_t>(c.a) << 24);
    rec[15 + n * 3] = f2u(fst ? static_cast<float>(v.u) : v.s);
    rec[16 + n * 3] = f2u(fst ? static_cast<float>(v.v) : v.t);
    rec[17 + n * 3] = f2u(fst ? 1.0f : v.q);
    rec[11] |= static_cast<std::uint32_t>(v.f) << (8 * n);
}

}

Mode mode() { return g_mode; }

namespace {

// Internal supersampling factor for a window width. The PS2 display source in
// this game is 512x512; scale 2 at <=1280 keeps 720p/960p light, scale 6 is the
// 4K cap (higher values are much slower without a matching visual gain).
std::uint32_t auto_scale(std::uint32_t width, std::uint32_t height) {
    if (const char *internal = std::getenv("PS2_INTERNAL_SCALE"))
        return std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(internal)), 1u, 8u);
    if (width == 0 && height == 0) return 1;
    // PCSX2-style native multiplier. The PS2 source is 512x448, so:
    //   2x = 1024x896 (720p), 3x = 1536x1344 (1080p),
    //   4x = 2048x1792 (1440p), 6x = 3072x2688 (the PCSX2 "4K" setting).
    // The Resolution menu chooses the target; the window only stretches the
    // result. PS2_INTERNAL_SCALE remains the hidden benchmark override.
    const std::uint32_t w = width ? width : (height ? height * 16u / 9u : 0u);
    if (w == 0) return 1;
#ifdef __ANDROID__
    // Phones run the internal GS in compute shaders: 2x supersampling is
    // roughly 3x slower on an Adreno 740 (8 fps instead of 22-25 at the game's
    // native 512x448). Keep the native 1x raster unless a future high-end
    // device is verified otherwise; PS2_INTERNAL_SCALE still overrides.
    if (w <= 1920u) return 1;  // 720p/900p/1080p
    if (w <= 2560u) return 2;  // 1440p
    return 2;                  // 4K (the presentation upscales)
#else
    if (w <= 1280u) return 2;   // 720p
    if (w <= 1600u) return 2;   // 900p
    if (w <= 1920u) return 3;   // 1080p
    if (w <= 2560u) return 4;   // 1440p
    return 6;                   // 4K (PCSX2 6x)
#endif
}

std::uint32_t auto_scale(std::uint32_t width) { return auto_scale(width, 0u); }

bool create_gs_pipelines() {
    // With the external GSdx helper active the internal compute raster never
    // draws (gpu::draw returns immediately). Compiling the large fallback WGSL
    // compute pipelines is pure memory/time cost and on low-end Android GPUs (e.g. Mali-G57,
    // 4 GB RAM) spikes native heap to ~2 GB before the first frame, so lmkd
    // kills the app during boot. Only build them when the software raster can
    // actually run.
    if (gsdx_ipc::active()) return true;
    for (int i = 0; i < kPipelines; ++i) {
        if (g_pipelines[i]) wgpuComputePipelineRelease(g_pipelines[i]);
        g_pipelines[i] = nullptr;
    }
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kGsShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    if (!module) return false;
    bool ok = true;
    for (int i = 0; i < kPipelines; ++i) {
        WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        cd.layout = g_pipeline_layout;
        cd.compute.module = module;
        cd.compute.entryPoint = view(kEntryPoints[i]);
        WGPUConstantEntry constants[3] = {WGPU_CONSTANT_ENTRY_INIT, WGPU_CONSTANT_ENTRY_INIT, WGPU_CONSTANT_ENTRY_INIT};
        constants[0].key = view("SCALE");
        constants[0].value = static_cast<double>(g_scale);
        constants[1].key = view("SMOOTH");
        constants[1].value = g_tex_smooth > 0.0f ? 1.0 : 0.0;
        constants[2].key = view("TEXPIX");
        constants[2].value = g_tex_per_pixel != 0u ? 1.0 : 0.0;
        cd.compute.constantCount = 3;
        cd.compute.constants = constants;
        g_pipelines[i] = wgpuDeviceCreateComputePipeline(g_device, &cd);
        if (!g_pipelines[i]) ok = false;
    }
    wgpuShaderModuleRelease(module);
    return ok;
}

} // namespace

// Render targets that hold NATIVE-resolution data, like PCSX2's
// "Native Scaling = Aggressive". This game renders a 256x256 effect buffer
// (fbp/tbp 14336) and composites it over the whole screen; sampling that buffer
// on the supersampled grid produced a 1-native-pixel stipple whenever the
// destination differed from the buffer content (the "noisy shadow" was the
// shadow composite modulating the ground). Reading such a target with the
// native-grid bilinear step (F_NATIVE_STEP: one tap per native texel centre)
// removes the stipple and is deterministic.
// PS2_NATIVE_RT_FBP=<fbp> overrides the target, PS2_NATIVE_RT_FBP=0 disables.
// PS2_NATIVE_RT_READ=0 disables just the read side (diagnostic).
// PS2_NATIVE_RT_WRITE=1 additionally writes one sample per native texel
// (F_NATIVE_TGT + the kReplicate pass). Off by default: it only changes the
// write cost/pattern and was measured to make scale >= 5 non-deterministic.
const bool g_native_rt_write = [] { const char *e = std::getenv("PS2_NATIVE_RT_WRITE"); return e && std::strcmp(e, "0") != 0; }();
const bool g_native_rt_read = [] { const char *e = std::getenv("PS2_NATIVE_RT_READ"); return !(e && std::strcmp(e, "0") == 0); }();
// Set when a draw renders into the native-scale target; the replicate pass
// then runs once, right before the first draw that samples it.
bool g_native_rt_dirty = false;
const std::uint32_t g_native_rt_fbp = [] {
    if (const char *e = std::getenv("PS2_NATIVE_RT_FBP"))
        return static_cast<std::uint32_t>(std::strtoul(e, nullptr, 0));
    // ON by default for this game's 256x256 effect buffer. The mask is a
    // native-resolution render target that the game composites over the whole
    // screen; sampling it on the supersampled grid turned the composite into a
    // 1-native-pixel stipple ("noisy shadow"). See the F_NATIVE_TGT /
    // F_NATIVE_STEP comment above and PROGRESSO_R74.md (R74g).
    return 14336u;
}();

// g_scratch is the copy arena, the two field buffers, and (when the GSdx
// backend is active) the uploaded RGBA frame at offset 0. Size it for both.
static std::uint64_t scratch_bytes() {
    const std::uint64_t base = (static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words) * 4ull;
    // The present path uploads the GSdx RGBA frame at offset 0. A menu
    // resolution change (e.g. 720p -> 1440p/4K) does not recreate this buffer,
    // so size it once for the largest supported output (4K). Otherwise the
    // 1440p/4K upload overruns the buffer and wgpu rejects every present
    // ("Copy ... would end up overrunning the bounds"), which is the
    // >1080p corruption/freeze.
    const std::uint64_t max_w = static_cast<std::uint64_t>(std::max(g_options.out_width, 3840));
    const std::uint64_t max_h = static_cast<std::uint64_t>(std::max(g_options.out_height, 2160));
    const std::uint64_t ext = max_w * max_h * 4ull + 64ull;
    return std::max(base, ext);
}

bool init(Mode m) {
    if (m == Mode::off) return false;
    g_ablate_snapshot = std::getenv("PS2_NO_SNAPSHOT") != nullptr;
    g_ablate_raster = std::getenv("PS2_NO_RASTER") != nullptr;
    g_ablate_display = std::getenv("PS2_NO_DISPLAY") != nullptr;
    g_ablate_decode = std::getenv("PS2_NO_DECODE") != nullptr;
    g_ablate_upload = std::getenv("PS2_NO_UPLOAD_PASS") != nullptr;
#ifdef __EMSCRIPTEN__
    g_instance = wgpuCreateInstance(nullptr);
#else
    const char *backend = std::getenv("PS2_GPU_BACKEND");
    WGPUInstanceBackend wanted = WGPUInstanceBackend_Primary;
    if (backend && std::strcmp(backend, "vulkan") == 0)
        wanted = WGPUInstanceBackend_Vulkan;
#ifdef _WIN32
    else if (backend && std::strcmp(backend, "dx12") == 0)
        wanted = WGPUInstanceBackend_DX12;
#endif
    const auto make_instance = [](WGPUInstanceBackend b) {
        WGPUInstanceExtras extras = {};
        extras.chain.sType = static_cast<WGPUSType>(WGPUSType_InstanceExtras);
        extras.backends = b;
        WGPUInstanceDescriptor id = WGPU_INSTANCE_DESCRIPTOR_INIT;
        id.nextInChain = &extras.chain;
        return wgpuCreateInstance(&id);
    };
    g_instance = make_instance(wanted);
#endif
    if (!g_instance) return false;
    WGPUAdapter adapter = nullptr;
    bool adapter_done = false;
    const auto request_adapter = [&] {
        adapter = nullptr;
        adapter_done = false;
        WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
        options.powerPreference = std::getenv("PS2_GPU_LOW_POWER") ? WGPUPowerPreference_LowPower : WGPUPowerPreference_HighPerformance;
        options.forceFallbackAdapter = std::getenv("PS2_GPU_FALLBACK") != nullptr;
        WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
        acb.mode = WGPUCallbackMode_AllowSpontaneous;
        acb.callback = [](WGPURequestAdapterStatus status, WGPUAdapter a, WGPUStringView, void *out, void *done) {
            if (status == WGPURequestAdapterStatus_Success) *static_cast<WGPUAdapter *>(out) = a;
            *static_cast<bool *>(done) = true;
        };
        acb.userdata1 = &adapter;
        acb.userdata2 = &adapter_done;
        wgpuInstanceRequestAdapter(g_instance, &options, acb);
        while (!adapter_done) pump();
    };
    request_adapter();
#ifndef __EMSCRIPTEN__
    // A forced API can be unavailable (old GPU/driver). Fall back to the
    // platform's primary backend (DX12 on Windows, Vulkan on Linux) instead of
    // dropping the whole presentation to the SDL software blit.
    if (!adapter && wanted != WGPUInstanceBackend_Primary) {
        std::fprintf(stderr, "[gpu] %s adapter unavailable, falling back to the primary backend\n",
                     backend ? backend : "requested");
        wgpuInstanceRelease(g_instance);
        g_instance = make_instance(WGPUInstanceBackend_Primary);
        if (!g_instance) return false;
        request_adapter();
    }
#endif
    if (!adapter) {
        std::fprintf(stderr, "[gpu] no adapter\n");
        return false;
    }
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
        std::fprintf(stderr, "[gpu] %.*s (%.*s)\n", static_cast<int>(info.device.length), info.device.data, static_cast<int>(info.description.length), info.description.data);
        wgpuAdapterInfoFreeMembers(info);
    }
    WGPULimits supported = WGPU_LIMITS_INIT;
    wgpuAdapterGetLimits(adapter, &supported);
    WGPULimits limits = WGPU_LIMITS_INIT;
    limits.maxStorageBufferBindingSize = supported.maxStorageBufferBindingSize;
    limits.maxBufferSize = supported.maxBufferSize;
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.requiredLimits = &limits;
    const WGPUFeatureName timestamp_feature = WGPUFeatureName_TimestampQuery;
    g_timestamps = wgpuAdapterHasFeature(adapter, WGPUFeatureName_TimestampQuery) && !std::getenv("PS2_NO_GPU_TIMESTAMPS");
    if (g_timestamps) {
        dd.requiredFeatureCount = 1;
        dd.requiredFeatures = &timestamp_feature;
    }
    dd.uncapturedErrorCallbackInfo.callback = on_error;
    bool device_done = false;
    WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dcb.mode = WGPUCallbackMode_AllowSpontaneous;
    dcb.callback = [](WGPURequestDeviceStatus status, WGPUDevice d, WGPUStringView message, void *out, void *done) {
        if (status == WGPURequestDeviceStatus_Success) *static_cast<WGPUDevice *>(out) = d;
        else std::fprintf(stderr, "[gpu] device: %.*s\n", static_cast<int>(message.length), message.data);
        *static_cast<bool *>(done) = true;
    };
    dcb.userdata1 = &g_device;
    dcb.userdata2 = &device_done;
    wgpuAdapterRequestDevice(adapter, &dd, dcb);
    while (!device_done) pump();
    g_adapter = adapter;
    if (!g_device) return false;
    g_queue = wgpuDeviceGetQueue(g_device);

    if (const char *spec = std::getenv("PS2_GPU_PROFILE")) {
        char path[512] = {};
        unsigned long long a = 0, z = 0;
        if (std::sscanf(spec, "%llu,%llu,%511s", &a, &z, path) == 3) {
            g_profile_out = std::fopen(path, "w");
            g_profile_from = a;
            g_profile_to = z;
        }
    }
    if (g_env_gs_debug) std::fprintf(stderr, "[gpu] out %dx%d\n", g_options.out_width, g_options.out_height);
    // The Resolution chosen in Recomp Settings owns the internal scale. The
    // PS2_SCALE env is a developer override only when no resolution is set.
    if (g_options.out_width > 0) {
        g_scale = auto_scale(static_cast<std::uint32_t>(g_options.out_width),
                             static_cast<std::uint32_t>(std::max(g_options.out_height, 0)));
    }
    if (const char *internal = std::getenv("PS2_INTERNAL_SCALE"))
        g_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(internal)), 1u, 8u);
    // With the GSdx backend the software raster (and its supersampled VRAM,
    // copy arena and readback buffers) is unused: one frame of external RGBA
    // plus the native shadow is all that is needed. This saves ~230 MB of GPU
    // buffers at 1440p/4x.
    if (gsdx_ipc::active())
        g_scale = 1;
    if (g_env_gs_debug) std::fprintf(stderr, "[gpu] scale %u\n", g_scale);
    g_copy_words = (1u << 20) * g_scale * g_scale;
    g_tiles_per_row = (2048 * static_cast<int>(g_scale) + 15) / 16;
    g_tile_count.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_tile_fill.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_field_words = (1u << 19) * g_scale * g_scale;
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_tables = make_buffer(tables.size() * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(g_queue, g_tables, 0, tables.data(), tables.size() * 4);
    g_clut = make_buffer(static_cast<std::uint64_t>(kClutSlots) * kClutEntries * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_scratch = make_buffer(scratch_bytes(), WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_cache = make_buffer(static_cast<std::uint64_t>(kCacheWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    {
        const char *tb = std::getenv("PS2_TEX_BLEED");
        g_tex_bleed = !tb || std::strcmp(tb, "0") != 0;
    }
    // The 16 MB-word bleed buffer is only used by the software raster; with
    // the backend active the 4 MB-word buffer is plenty (and unused anyway).
    if (gsdx_ipc::active()) g_tex_bleed = false;
    g_decoded_capacity = g_tex_bleed ? (16u << 20) : kDecodedWords;
    g_decoded = make_buffer(static_cast<std::uint64_t>(g_decoded_capacity + kShadowHistWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_cover = make_buffer(512ull * 512ull * 4ull, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    if (const char *decode = std::getenv("PS2_DECODE")) g_decode = std::atoi(decode) != 0;
    if (const char *dp = std::getenv("PS2_DECODE_PRIMS")) g_decode_prims = static_cast<std::uint32_t>(std::strtoul(dp, nullptr, 0));
    if (g_tex_bleed) {
        // Character atlases only (the wide textures that show the seam).
        static const std::uint32_t kDefault[] = {15872u, 16160u, 16064u, 16052u, 16128u, 16096u, 16216u, 14416u, 14344u, 14352u, 14592u, 14544u, 14640u};
        if (const char *lf = std::getenv("PS2_TEX_BLEED_LOG")) g_bleed_log_frame = std::strtoull(lf, nullptr, 0);
        if (const char *list = std::getenv("PS2_TEX_BLEED_TBPS")) {
            const char *q = list;
            while (*q) {
                char *end = nullptr;
                const unsigned long v = std::strtoul(q, &end, 0);
                if (end == q) break;
                g_bleed_tbps.push_back(static_cast<std::uint32_t>(v));
                if (!*end) break;
                q = end + 1;
            }
        } else {
            g_bleed_tbps.assign(std::begin(kDefault), std::end(kDefault));
        }
        std::fprintf(stderr, "[gs] texture gutter bleed ON (derived copy, %zu tbps)\n", g_bleed_tbps.size());
    }
    {
        // Default is the supersampled grid. The native grid is selected only
        // for specific render-target textures (map/save effect) below: using
        // it globally softened the whole game and reintroduced the FMV strip
        // seams.
        const char *grid = std::getenv("PS2_TEX_GRID");
        g_tex_grid = 1;
        if (grid && std::strcmp(grid, "native") == 0) {
            g_tex_grid = 0;
        } else if (grid && std::strcmp(grid, "sub") != 0) {
            std::fprintf(stderr, "[gs] PS2_TEX_GRID=%s is not 'native' or 'sub'; using the default (sub)\n", grid);
        }
        g_sprite_uv = std::getenv("PS2_SPRITE_UV") && std::strcmp(std::getenv("PS2_SPRITE_UV"), "center") == 0 ? 1u : 0u;
        if (const char *so = std::getenv("PS2_SPRITE_OFF")) {
            const float f = static_cast<float>(std::atof(so));
            std::memcpy(&g_sprite_off, &f, sizeof f);
            std::fprintf(stderr, "[gs] sprite texcoord offset %.3f texels\n", static_cast<double>(f));
        }
        // Default: texture coordinates on the supersampled grid, so the 2x/3x/4x
        // image stays smooth (the PS2 bilinear filter evaluated per sub-pixel).
        // PS2_TEX_PER_PIXEL=2 samples sprites once per pixel (crisp but blocky),
        // =1 does the same for every draw, =half uses two samples per pixel.
        if (const char *tpp = std::getenv("PS2_TEX_PER_PIXEL")) {
            const bool off = std::strcmp(tpp, "off") == 0 || std::strcmp(tpp, "0") == 0;
            const bool all = std::strcmp(tpp, "all") == 0;
            const bool sprites = std::strcmp(tpp, "sprites") == 0;
            const bool half = std::strcmp(tpp, "half") == 0;
            const bool resolve = std::strcmp(tpp, "resolve") == 0 || std::strcmp(tpp, "native") == 0;
            const bool gs = std::strcmp(tpp, "gs") == 0;
            const bool avg = std::strcmp(tpp, "avg") == 0;
            g_tex_per_pixel = off ? 0u : all ? 1u : sprites ? 2u : half ? 4u : resolve ? 5u : gs ? 6u : avg ? 7u : 3u;
        }
        std::fprintf(stderr, "[gs] texture coordinates: %s\n",
                     g_tex_per_pixel == 0u ? "sub-pixel grid (off)"
                     : g_tex_per_pixel == 1u ? "one sample per pixel (all draws)"
                     : g_tex_per_pixel == 2u ? "one sample per pixel (sprites)"
                     : g_tex_per_pixel == 4u ? "two samples per pixel (sprites)"
                     : g_tex_per_pixel == 5u ? "native-resolve + smooth upscale (sprites)"
                     : g_tex_per_pixel == 6u ? "GS precision (one texel lookup per native pixel)"
                     : g_tex_per_pixel == 7u ? "footprint average of the sub-texels (PCSX2-like)"
                                             : "per pixel coverage + sub-pixel colour (hybrid)");
        g_tri_uv = std::getenv("PS2_TRI_UV") && std::strcmp(std::getenv("PS2_TRI_UV"), "index") == 0 ? 1u : 0u;
        std::fprintf(stderr, "[gs] triangle texcoords: %s\n", g_tri_uv ? "pixel index (experimental, Etapa B)" : "pixel centre (default, pre-Etapa B)");
        std::fprintf(stderr, "[gs] sprite texcoords: %s\n", g_sprite_uv ? "centre (legacy)" : "pixel index (GS)");
        std::fprintf(stderr, "[gs] texture sampling: %s (internal scale %u)\n",
                     g_tex_grid ? "sub (supersampled grid)" : "native (compat)", g_scale);
    }
    // Experimental, opt-in: native-texel bilinear step on non-rendered textures.
    // Static (uploaded / savestate) textures get the native-texel bilinear step:
    // their VRAM sub-texels are copies of the same texel, so filtering on the
    // supersampled grid leaves a one-*pixel* ramp instead of the one-texel ramp
    // the GS produces (the whole 2D art looked hard/pixelated at 3x+). Textures
    // the raster wrote keep the sub grid (they hold real supersampled data).
    //   PS2_BILIN_STEP=off     -> always the sub grid
    //   PS2_BILIN_STEP=native  -> native step on every non-rendered texture
    //   PS2_BILIN_STEP=writer  -> same criterion as the default (kept for compat)
    g_bilin_step_writer = true;
    if (const char *step = std::getenv("PS2_BILIN_STEP")) {
        const bool off = std::strcmp(step, "0") == 0 || std::strcmp(step, "off") == 0;
        g_bilin_step_native = std::strcmp(step, "native") == 0;
        g_bilin_step_writer = !off && !g_bilin_step_native;
        if (g_bilin_step_writer) std::fprintf(stderr, "[gs] bilinear step: writer criterion\n");
        if (off) std::fprintf(stderr, "[gs] bilinear step: disabled (PS2_BILIN_STEP=off)\n");
        if (const char *mode = std::getenv("PS2_BILIN_MODE")) g_bilin_mode = (mode[0] == 'B' || mode[0] == 'b') ? 1u : 0u;
        if (!off) std::fprintf(stderr, "[gs] bilinear step: native texel on static textures (mode %s)\n",
                               g_bilin_mode ? "B (SCALExSCALE average)" : "A (centre sub-texel)");
    }
    g_bilin_step_writer = g_bilin_step_writer && !g_bilin_step_native;
    if (const char *tbp_list = std::getenv("PS2_BILIN_STEP_TBP")) {
        const char *p = tbp_list;
        while (*p) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 0);
            if (end == p) break;
            g_bilin_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p = end + 1;
        }
        std::fprintf(stderr, "[gs] bilinear step TBP list:");
        for (std::uint32_t v : g_bilin_tbps) std::fprintf(stderr, " %u", v);
        std::fprintf(stderr, "\n");
    } else {
        g_bilin_tbps.clear();
    }
    // Explicit Texture Filtering=Bilinear must mean real bilinear. The
    // native/writer step and the TBP list are developer overrides from the
    // old pixel-accuracy experiments; they must not turn a user-selected
    // Bilinear setting into nearest/pixelated output.
    if (g_options.filter == 1) {
        // Texture Filtering=Bilinear must stay real bilinear. The "native" mode
        // (every non-rendered texture) is a diagnostic and stays off; the
        // writer criterion above *is* the hardware bilinear for static
        // textures, so it is kept.
        g_bilin_step_native = false;
        std::fprintf(stderr, "[gs] bilinear step: native-all criteria disabled (Bilinear)%s\n",
                     g_bilin_tbps.empty() ? "" : "; explicit TBP list kept");
    }
    if (const char *nc = std::getenv("PS2_NCOV_TBP")) {
        g_ncov_tbps.clear();
        const char *p4 = nc;
        while (*p4) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p4, &end, 0);
            if (end == p4) break;
            g_ncov_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p4 = end + 1;
        }
    }
    if (const char *sm = std::getenv("PS2_SHADOW_MASK_FBP"))
        g_shadow_mask_fbp = static_cast<std::uint32_t>(std::strtoul(sm, nullptr, 0));
    if (const char *sb = std::getenv("PS2_SHADOW_BLUR"))
        g_shadow_blur = std::strcmp(sb, "0") != 0;
    if (const char *sk = std::getenv("PS2_SHADOW_MASK_SKIP"))
        g_shadow_mask_skip = std::strcmp(sk, "0") != 0;
    std::fprintf(stderr, "[gs] cast-shadow mask: fbp %u, C24 composite %s, solidify %s\n",
                 g_shadow_mask_fbp, g_shadow_mask_skip ? "skipped" : "drawn (default)",
                 g_shadow_blur ? "on (default)" : "off");
    std::fprintf(stderr, "[gs] native pixel coverage (GS):");
    for (std::uint32_t v : g_ncov_tbps) std::fprintf(stderr, " %u", v);
    std::fprintf(stderr, "\n");
    if (const char *soft = std::getenv("PS2_SOFT_TEX_TBP")) {
        g_soft_tbps.clear();
        const char *p3 = soft;
        while (*p3) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p3, &end, 0);
            if (end == p3) break;
            g_soft_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p3 = end + 1;
        }
    }
    std::fprintf(stderr, "[gs] soft 2D text/UI: %s; tbps:", g_env_soft_tex ? "on" : "off");
    for (std::uint32_t v : g_soft_tbps) std::fprintf(stderr, " %u", v);
    std::fprintf(stderr, "\n");
    if (const char *ui_sub = std::getenv("PS2_UI_SUB_TBP")) {
        const char *p2 = ui_sub;
        while (*p2) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p2, &end, 0);
            if (end == p2) break;
            g_ui_sub_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p2 = end + 1;
        }
        std::fprintf(stderr, "[gs] UI camera sub-grid TBPs:");
        for (std::uint32_t v : g_ui_sub_tbps) std::fprintf(stderr, " %u", v);
        std::fprintf(stderr, "\n");
    }
    g_native_tbps = {14416u, 14450u, 14928u, 14944u, 15072u, 15136u, 15200u};
    if (const char *native = std::getenv("PS2_NATIVE_TEX_TBP")) {
        g_native_tbps.clear();
        const char *p = native;
        while (*p) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 0);
            if (end == p) break;
            g_native_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p = end + 1;
        }
    }
    if (const char *mx = std::getenv("PS2_NATIVE_MAX_TEX"))
        g_native_max_tex = static_cast<std::uint32_t>(std::strtoul(mx, nullptr, 0));
    if (const char *mg = std::getenv("PS2_NATIVE_MAG"))
        g_native_mag = static_cast<float>(std::atof(mg));
    if (const char *b4 = std::getenv("PS2_BLEND4")) {
        g_blend4_plain = std::strcmp(b4, "plain") == 0 ? 1u : 0u;
        std::fprintf(stderr, "[gs] blend4: %s\n", g_blend4_plain ? "plain bilinear (GS)" : "alpha-weighted");
    }
    if (const char *exc = std::getenv("PS2_RT_SUBGRID_EXCEPT")) {
        g_rt_subgrid_except.clear();
        const char *p2 = exc;
        while (*p2) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p2, &end, 0);
            if (end == p2) break;
            g_rt_subgrid_except.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p2 = end + 1;
        }
    }
    std::fprintf(stderr, "[gs] render-target sub-grid exceptions:");
    for (std::uint32_t v : g_rt_subgrid_except) std::fprintf(stderr, " %u", v);
    std::fprintf(stderr, "\n");
    if (const char *zr = std::getenv("PS2_Z_ROUND")) {
        g_z_round = std::strcmp(zr, "0") != 0 ? 1u : 0u;
        std::fprintf(stderr, "[gs] z interpolation: %s\n", g_z_round ? "nearest" : "floor (GS)");
    }
    {
        // PS2_EDGE_FIX is obsolete (distance-based edge rule always on); the
        // only knob left is the width of the top-left band, in native pixels.
        if (const char *ee = std::getenv("PS2_EDGE_EPS")) g_edge_eps = f2u(static_cast<float>(std::atof(ee)));
        const float eps = g_edge_eps ? u2f(g_edge_eps) : 0.02f;
        std::fprintf(stderr, "[gs] triangle edges: exact distance rule (top-left band %.3f px)\n", eps);
    }
    if (const char *zs = std::getenv("PS2_Z_STRICT")) {
        g_z_strict = std::strcmp(zs, "0") != 0 ? 1u : 0u;
        std::fprintf(stderr, "[gs] z test: %s\n", g_z_strict ? "strict GEQUAL (reject coplanar)" : "GS GEQUAL");
    }
    if (const char *at = std::getenv("PS2_ALPHA_TEST")) {
        g_alpha_test = std::strcmp(at, "0") == 0 ? 0u
                     : std::strcmp(at, "force") == 0 ? 2u
                     : std::strcmp(at, "fixed") == 0 ? 1u
                     : std::strcmp(at, "fade") == 0 ? 4u
                     : std::strcmp(at, "untextured") == 0 ? 5u
                     : std::strcmp(at, "hard") == 0 ? 6u
                     : std::strcmp(at, "shade44") == 0 ? 7u : 3u;
        std::fprintf(stderr, "[gs] alpha test: %s\n",
                     g_alpha_test == 0u ? "legacy (gated on TEST bit 0)"
                     : g_alpha_test == 2u ? "always run, legacy fields"
                     : g_alpha_test == 3u ? "reject ATST=NEVER 3D draws"
                     : g_alpha_test == 4u ? "reject ATST=NEVER 3D draws while fading"
                     : g_alpha_test == 5u ? "reject untextured ATST=NEVER 3D draws"
                     : g_alpha_test == 6u ? "reject hard ATST=NEVER 3D draws (alpha >= 64)"
                     : g_alpha_test == 7u ? "reject shading ATST=NEVER (ALPHA=0x44)" : "GS fields (ATST 0-2, AREF 3-10)");
    }
    if (const char *sb = std::getenv("PS2_SHADOW_BIAS"))
        g_shadow_bias = static_cast<std::uint32_t>(std::strtoul(sb, nullptr, 0));
    if (const char *om = std::getenv("PS2_OUTLINE"))
        g_outline_mode = static_cast<std::uint32_t>(std::strtoul(om, nullptr, 0));
    if (const char *ob = std::getenv("PS2_OUTLINE_BIAS"))
        g_outline_bias = static_cast<std::uint32_t>(std::strtoul(ob, nullptr, 0));
    if (const char *fs = std::getenv("PS2_FADE_SCALE")) g_fade_scale = static_cast<float>(std::atof(fs));
    if (const char *ts = std::getenv("PS2_TEX_SMOOTH"))
        g_tex_smooth = static_cast<float>(std::atof(ts));
    if (const char *oa = std::getenv("PS2_OUTLINE_ALPHA"))
        g_outline_alpha_cap = static_cast<std::uint32_t>(std::strtoul(oa, nullptr, 0));
    std::fprintf(stderr, "[gs] outline hull: %s\n",
                 g_outline_mode == 1u ? "game order" : g_outline_mode == 2u ? "depth biased" : "skipped");
    g_shadow_fade = std::getenv("PS2_SHADOW_FADE") && std::strcmp(std::getenv("PS2_SHADOW_FADE"), "0") != 0;
    if (g_shadow_fade) std::fprintf(stderr, "[gs] shadow overlay: skipped while the body fades\n");
    g_rt_subgrid = std::getenv("PS2_RT_SUBGRID") != nullptr;
    if (g_rt_subgrid)
        std::fprintf(stderr, "[gs] render-target reads: sub-texel grid forced (PS2_RT_SUBGRID)\n");
    // Off by default: sampling the framebuffer layer at the pixel centre
    // shifts the glow half a texel against the scene, which reads as a displaced
    // image. PS2_RT_CENTRE=1 turns it on for experiments.
    g_rt_centre = std::getenv("PS2_RT_CENTRE") && std::strcmp(std::getenv("PS2_RT_CENTRE"), "0") != 0;
    if (g_rt_centre) std::fprintf(stderr, "[gs] framebuffer sprites: pixel-centre convention (PS2_RT_CENTRE=1)\n");
    if (const char *hp = std::getenv("PS2_HALF_PIXEL")) {
        g_half_pixel = static_cast<float>(std::atof(hp));
        std::fprintf(stderr, "[gs] raster half-pixel bias %.3f\n", static_cast<double>(g_half_pixel));
    }
    if (const char *rd = std::getenv("PS2_RT_DIM")) {
        g_rt_dim = static_cast<float>(std::atof(rd));
        std::fprintf(stderr, "[gs] framebuffer composite alpha x%.2f\n", static_cast<double>(g_rt_dim));
    }
    if (const char *rs = std::getenv("PS2_RT_SHIFT")) {
        g_rt_shift = static_cast<float>(std::atof(rs));
        std::fprintf(stderr, "[gs] framebuffer sprite shift %.3f texels\n", static_cast<double>(g_rt_shift));
    }
    g_native_tgt = std::getenv("PS2_NATIVE_TGT") != nullptr;
    if (g_native_tgt)
        std::fprintf(stderr, "[gs] post-effect targets: native scale (PS2_NATIVE_TGT) - EXPERIMENTAL, "
                             "can corrupt other scenes\n");
    g_fba_alpha = std::getenv("PS2_FBA_ALPHA") != nullptr;
    if (g_fba_alpha)
        std::fprintf(stderr, "[gs] framebuffer alpha: fixed 0x80 when FBA=0 (PS2_FBA_ALPHA)\n");
    g_rt_soft = std::getenv("PS2_RT_SOFT") != nullptr;
    if (g_rt_soft)
        std::fprintf(stderr, "[gs] render-target reads: half-footprint average (PS2_RT_SOFT)\n");
    std::fprintf(stderr, "[gs] UI camera sampling: %s\n",
                 (g_env_ui_native && !g_env_no_ui_native) ? "native texel grid (PS2_UI_NATIVE)" : "sub grid (bilinear, default)");
    if (g_native_rt_fbp != 0u)
        std::fprintf(stderr, "[gs] native-scale render target: fbp/tbp %u, read step %s, write step %s\n",
                     g_native_rt_fbp, g_native_rt_read ? "native" : "sub", g_native_rt_write ? "native" : "sub");
    std::fprintf(stderr, "[gs] bilinear native-grid TBP list:");
    for (std::uint32_t v : g_native_tbps) std::fprintf(stderr, " %u", v);
    if (g_native_max_tex) std::fprintf(stderr, " | textures <= %ux%u", g_native_max_tex, g_native_max_tex);
    if (g_native_mag > 0.0f) std::fprintf(stderr, " | magnified >= %.2fx", static_cast<double>(g_native_mag));
    std::fprintf(stderr, "\n");
    if (const char *ex = std::getenv("PS2_BILIN_EXCLUDE")) {
        const char *p = ex;
        while (*p) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 0);
            if (end == p) break;
            g_bilin_exclude.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p = end + 1;
        }
        std::fprintf(stderr, "[gs] bilinear exclude:");
        for (std::uint32_t v : g_bilin_exclude) std::fprintf(stderr, " %u", v);
        std::fprintf(stderr, "\n");
    }
    if (const char *dfb = std::getenv("PS2_DUMP_VRAM_FB")) {
        g_dump_fb = static_cast<std::uint32_t>(std::strtoul(dfb, nullptr, 0));
        std::fprintf(stderr, "[gs] vram fb dump: fbp %u\n", g_dump_fb);
    }
    if (const char *we = std::getenv("PS2_WRITER_EXACT")) {
        g_writer_exact = std::atoi(we) != 0;
        std::fprintf(stderr, "[gs] writer exact pages: %s\n", g_writer_exact ? "on" : "off");
    }
    if (const char *df0 = std::getenv("PS2_DUMP_VRAM_FRAME")) g_dump_frame = std::strtoull(df0, nullptr, 10);
    if (const char *at = std::getenv("PS2_DUMP_VRAM_AT_DRAW")) {
        g_dump_at_draw = std::strtoll(at, nullptr, 10);
        std::fprintf(stderr, "[gs] vram dump at draw %lld\n", static_cast<long long>(g_dump_at_draw));
    }
    if (const char *tint = std::getenv("PS2_DEBUG_STEP_TINT")) {
        g_tint = std::atoi(tint) != 0;
        if (g_tint) std::fprintf(stderr, "[gs] debug step tint ON (25%% magenta on native-step draws)\n");
    }
    if (const char *dt = std::getenv("PS2_DUMP_VRAM_TEX")) {
        const char *p = dt;
        while (*p) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 0);
            if (end == p) break;
            g_dump_tbps.push_back(static_cast<std::uint32_t>(v));
            if (!*end) break;
            p = end + 1;
        }
        g_dump_on = true;
        if (const char *df = std::getenv("PS2_DUMP_VRAM_FRAME")) g_dump_frame = std::strtoull(df, nullptr, 10);
        std::fprintf(stderr, "[gs] vram tex dump: frame %llu, tbpx:", static_cast<unsigned long long>(g_dump_frame));
        for (std::uint32_t v : g_dump_tbps) std::fprintf(stderr, " %u", v);
        std::fprintf(stderr, "\n");
    }
    const auto parse_ranges = [](const char *spec, std::vector<std::pair<std::uint32_t, std::uint32_t>> &out) {
        const char *p = spec;
        while (*p) {
            char *end = nullptr;
            const unsigned long a = std::strtoul(p, &end, 10);
            if (end == p) break;
            unsigned long b = a;
            p = end;
            if (*p == '-') {
                const unsigned long c = std::strtoul(p + 1, &end, 10);
                if (end != p + 1) {
                    b = c;
                    p = end;
                }
            }
            out.emplace_back(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b));
            if (*p == ',') ++p;
        }
    };
    if (const char *v = std::getenv("PS2_DRAW_SKIP")) {
        parse_ranges(v, g_draw_skip);
        std::fprintf(stderr, "[gs] draw skip: %zu ranges\n", g_draw_skip.size());
    }
    if (const char *v = std::getenv("PS2_DRAW_ONLY")) {
        parse_ranges(v, g_draw_only);
        std::fprintf(stderr, "[gs] draw only: %zu ranges\n", g_draw_only.size());
    }
    if (const char *log = std::getenv("PS2_DRAW_LOG")) {
        g_draw_log_on = true;
        g_draw_log_frame = std::strtoull(log, nullptr, 10);
        std::fprintf(stderr, "[gs] draw log: frame %llu -> evidencias/ETAPA_E/T1/draws_%llu.tsv\n",
                     static_cast<unsigned long long>(g_draw_log_frame), static_cast<unsigned long long>(g_draw_log_frame));
    }
    std::fill(std::begin(g_page_writer), std::end(g_page_writer), static_cast<std::int64_t>(-3));
    // The host-side decode cache mirror is only used by the software raster.
    if (!gsdx_ipc::active()) g_cache_copy.assign(kCacheWords, 0);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (g_timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 2;
        g_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_query_resolve = make_buffer(16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_query_read = make_buffer(16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }

    WGPUBindGroupLayoutEntry le[9] = {};
    const WGPUBufferBindingType types[9] = {WGPUBufferBindingType_Storage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Uniform,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage};
    for (int i = 0; i < 9; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = WGPUShaderStage_Compute;
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 2;
        le[i].buffer.minBindingSize = i == 2 ? kParamStride : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 9;
    ld.entries = le;
    g_layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_layout;
    g_pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);

    if (!create_gs_pipelines()) return false;
    ensure_capacity();
    g_mode = m;
    return true;
}

static float present_aspect();
static void init_present_mode();

// Environment switches read by gpu::draw(). std::getenv() walks the whole
// environment block on every call; reading them here (once) instead of per
// draw removes a large fixed cost from the hot GIF sink path.
const bool g_env_fb_native = std::getenv("PS2_FB_NATIVE") != nullptr;
const bool g_env_tex_rect_clamp = std::getenv("PS2_TEX_RECT_CLAMP") != nullptr;
const bool g_env_force_rect = std::getenv("PS2_FORCE_RECT") != nullptr;

void draw(const State &st, const Vertex *vin, int count) {
    // The hardware backend rasterizes from the raw GIF stream; the shadow VRAM
    // still receives image transfers (for GS->EE reads) but no draws.
    if (gsdx_ipc::active()) return;
    if (g_image.active && !g_image.pending.empty()) flush_image();
    if (const char *tr = g_env_draw_raw) {
        std::uint64_t at = st.prim;
        if (!(st.prmodecont & 1u)) at = (st.prim & 7u) | (st.prmode & ~7ull);
        const Context &cc = st.ctx[(at >> 9) & 1u];
        const char *fr = g_env_draw_frame;
        const bool frame_ok = !fr || ps2::frame_count() == std::strtoull(fr, nullptr, 10);
        const bool all = tr[0] == '*';
        if (frame_ok && (all || (cc.tex0 & 0x3FFFu) == std::strtoull(tr, nullptr, 16))) {
            std::fprintf(stderr, "[raw f%llu idx %llu] prim %03llX pmc %llu tex0 %016llX tex1 %016llX tex2 %016llX texa %04llX clamp %016llX test %016llX alpha %016llX pabe %llu frame %016llX fba %llX xyoff %016llX scissor %016llX n %d\n",
                         (unsigned long long)ps2::frame_count(), static_cast<unsigned long long>(g_draw_idx), (unsigned long long)st.prim,
                         (unsigned long long)(st.prmodecont & 1u), (unsigned long long)cc.tex0,
                         (unsigned long long)cc.tex1, (unsigned long long)cc.tex2, (unsigned long long)st.texa,
                         (unsigned long long)cc.clamp, (unsigned long long)cc.test, (unsigned long long)cc.alpha,
                         (unsigned long long)(st.pabe & 1u), (unsigned long long)cc.frame, (unsigned long long)(cc.fba & 1u),
                         (unsigned long long)cc.xyoffset, (unsigned long long)cc.scissor, count);
            std::fprintf(stderr, "      zbuf %016llX\n", (unsigned long long)cc.zbuf);
            for (int i = 0; i < count; ++i)
                std::fprintf(stderr, "      v%d x %u y %u z %u r %u g %u b %u a %u q %f s %f t %f u %u v %u f %u\n",
                             i, vin[i].x, vin[i].y, vin[i].z, vin[i].r, vin[i].g, vin[i].b, vin[i].a, vin[i].q, vin[i].s, vin[i].t, vin[i].u, vin[i].v, vin[i].f);
        }
    }
    ++g_draws_this_frame;
    if (g_cls_on) {
        const std::uint64_t at = (st.prmodecont & 1u) ? st.prim : ((st.prim & 7u) | (st.prmode & ~7ull));
        const Context &cc = st.ctx[(at >> 9) & 1u];
        ++g_cls_draws;
    }
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    if (g_shadow_fade && (c.test & 7u) != 0u && prim >= 3u && prim <= 5u && count > 0)
        g_last_body_alpha = vin[0].a;
    SetupCache &cache = g_setup_cache;
    std::uint64_t sig = attr;
    const auto mix = [&sig](std::uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
    mix(c.test); mix(c.alpha); mix(c.zbuf); mix(c.frame); mix(c.tex0); mix(c.tex1); mix(c.tex2);
    mix(c.clamp); mix(c.fba); mix(c.scissor); mix(c.xyoffset);
    mix(st.pabe); mix(st.colclamp); mix(st.texa); mix(st.scanmsk); mix(st.dimx);
    mix(static_cast<std::uint64_t>(g_clut_slot) | (static_cast<std::uint64_t>(g_clut_slot) << 32));
    if (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot ||
        cache.sig != sig) {
        cache.sig = sig;
        cache.generation = g_setup_generation;
        cache.attr = attr;
        cache.clut = g_clut_slot;
        const std::uint32_t *w = cache.setup;
        cache.flags = make_setup(st, attr, cache.setup);
        cache.key = static_cast<std::uint64_t>(w[1]) | (static_cast<std::uint64_t>(w[2]) << 14) | (static_cast<std::uint64_t>(w[3]) << 20) |
                    (static_cast<std::uint64_t>(w[5]) << 26) | (static_cast<std::uint64_t>(w[6]) << 40);
        if (cache.flags & 2u) {
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const int tex_w = std::max(1 << tw, static_cast<int>(w[18] >> 16) + 1), tex_h = std::max(1 << th, static_cast<int>(w[19] >> 16) + 1);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
        }
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    const bool fst = flags & 16u, iip = flags & 1u;
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
    const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
    const auto sx = [&](const Vertex &p) { return (static_cast<float>(p.x) - static_cast<float>(ofx)) / 16.0f; };
    const auto sy = [&](const Vertex &p) { return (static_cast<float>(p.y) - static_cast<float>(ofy)) / 16.0f; };
    const std::uint32_t draw_tbp = static_cast<std::uint32_t>(c.tex0 & 0x3FFFu);
    const std::uint32_t draw_psm = static_cast<std::uint32_t>((c.tex0 >> 20) & 0x3Fu);
    // PS2_DUMP_VU1=<frame>: dump the VU1 data/code memory at the first draw of
    // that frame (diagnostic; compare against a PCSX2 savestate).
    {
        static const char *const dv = std::getenv("PS2_DUMP_VU1");
        static bool done = false;
        const std::uint64_t df = ps2::frame_count();
        if (dv && !done && df == std::strtoull(dv, nullptr, 10)) {
            done = true;
            if (std::FILE *f = std::fopen("/tmp/vu1_mem_ours.bin", "wb")) {
                std::fwrite(g_vu1_mem, 1, sizeof g_vu1_mem, f);
                std::fclose(f);
            }
            if (std::FILE *f = std::fopen("/tmp/vu1_code_ours.bin", "wb")) {
                std::fwrite(g_vu1_code, 1, sizeof g_vu1_code, f);
                std::fclose(f);
            }
            if (std::FILE *f = std::fopen("/tmp/ee_ram_ours.bin", "wb")) {
                std::fwrite(ps2::g_ram, 1, 0x2000000u, f);
                std::fclose(f);
            }
            std::fprintf(stderr, "[vu1dump] frame %llu -> /tmp/vu1_{mem,code}_ours.bin\n",
                         static_cast<unsigned long long>(df));
        }
    }
    // Toon-outline hull (see g_outline_mode): untextured, alpha-test off,
    // multiply-blended inverted hull emitted with the cel-shading texture id.
    // PS2_OUTLINE=1 restores the exact game order, PS2_OUTLINE=2 keeps it with
    // a relative depth bias; PS2_OUTLINE_ONLY=1 draws only this pass.
    const bool is_outline_hull = prim >= 3u && prim <= 5u && (c.test & 7u) == 0u &&
                                 (flags & 2u) == 0u && (flags & 8u) != 0u &&
                                 ((c.test >> 16) & 1u) != 0u && ((c.test >> 17) & 3u) == 2u &&
                                 draw_tbp == 14272u && (attr & 0xFFu) == 0x44u;
    {
        static const bool hide_holes = std::getenv("PS2_HIDE_SHADOW_HOLES") != nullptr;
        if (hide_holes) {
            cache.setup[30] = 0;
            if ((flags & 2u) != 0u && draw_tbp == 15872u) cache.setup[30] |= 1u;
            if (is_outline_hull) cache.setup[30] |= 2u;
        }
    }
    if (g_outline_mode == 0u && is_outline_hull) return;
    static const bool only_outline = std::getenv("PS2_OUTLINE_ONLY") != nullptr;
    if (only_outline) {
        static int dbg = 0;
        if (dbg < 10) { ++dbg; std::fprintf(stderr, "[only] prim %u tbp %u test %016llX attr %016llX flags %08X hull %d\n",
            prim, draw_tbp, (unsigned long long)c.test, (unsigned long long)attr, flags, is_outline_hull ? 1 : 0); }
        if (!is_outline_hull) return;
    }
    if (draw_tbp == 15360u && draw_psm == 0x13u && count > 0) {
        float px0 = 1e30f, px1 = -1e30f, py0 = 1e30f, py1 = -1e30f;
        for (int i = 0; i < count; ++i) {
            const float x = sx(vin[i]), y = sy(vin[i]);
            px0 = std::min(px0, x); px1 = std::max(px1, x);
            py0 = std::min(py0, y); py1 = std::max(py1, y);
        }
    }
    const float samples = static_cast<float>(g_scale);
    const auto first = [&](float lo) { return static_cast<int>(std::floor(lo)); };

    // 2D overlay (HUD) aspect correction. The game draws the HUD in
    // screen-space pixels; the presentation stretches that buffer by
    // aspect/(4:3). Scaling the HUD's X back by the inverse keeps circles round
    // and icons at their original size, anchored to the nearest screen edge so
    // corner widgets stay in the corner. Only small, screen-space, uploaded
    // (not render-target) draws in the top/bottom bands are touched.
    if (g_hud_xscale_cache < 0.0f) {
        float value = 1.0f;
        const char *off = std::getenv("PS2_HUD_ASPECT");
        const char *ha = off && std::strcmp(off, "0") != 0 ? off : nullptr;
        const char *hs = std::getenv("PS2_HUD_SCALE");
        if (off && std::strcmp(off, "0") == 0) {
            value = 1.0f;
        } else if (ha) {
            // HUD Aspect Ratio is the high-level choice and wins over a manual
            // HUD Scale (otherwise a saved 0.57 made every aspect option look
            // identical).
            const float v = std::atof(ha);
            if (v > 0.3f && v <= 1.0f) value = v;
        } else if (hs) {
            const float v = std::atof(hs);
            if (v > 0.3f && v <= 1.0f) value = v;
        }
        if (value == 1.0f && !(off && std::strcmp(off, "0") == 0) && !ha) {
            const float aspect = present_aspect();
            if (aspect > 0.5f) {
                const float k = aspect / (4.0f / 3.0f);
                value = k > 1.001f ? 1.0f / k : 1.0f;
            }
        }
        g_hud_xscale_cache = value;
    }
    const float hud_xscale = g_hud_xscale_cache;
    Vertex ui[3];
    const Vertex *v = vin;
    // PS2_FORCE_ALPHA=<0..255>: override the vertex alpha of 3D draws
    // (diagnostic for the spawn fade).
    static const int force_alpha = [] { const char *e = std::getenv("PS2_FORCE_ALPHA"); return e ? std::atoi(e) : -1; }();
    // PS2_FADE_SCALE=<k>: scale the vertex alpha of the character body (tbp
    // 15872) and of both cel-shading passes (tbp 14272) by the same factor.
    // Controlled A/B for the per-frame fade scalar.
    const float fade_scale = g_fade_scale;
    Vertex forced[3];
    if (fade_scale != 1.0f && prim >= 3u && prim <= 5u && count > 0 && count <= 3 &&
        (draw_tbp == 15872u || draw_tbp == 14272u)) {
        for (int i = 0; i < count; ++i) forced[i] = vin[i];
        for (int i = 0; i < count; ++i) {
            const float a = static_cast<float>(forced[i].a) * fade_scale;
            forced[i].a = static_cast<std::uint8_t>(a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a + 0.5f);
        }
        v = forced;
    }
    if (force_alpha >= 0 && prim >= 3u && prim <= 5u && count > 0 && count <= 3) {
        for (int i = 0; i < count; ++i) forced[i] = vin[i];
        for (int i = 0; i < count; ++i) forced[i].a = static_cast<std::uint8_t>(force_alpha);
        v = forced;
    }
    bool hud_applied = false;
    int omnx = 1 << 30, omny = 1 << 30, omxx = -(1 << 30), omxy = -(1 << 30);
    const bool ui_prim = prim == 6 || prim == 3 || prim == 4 || prim == 5;
    if (hud_xscale < 1.0f && ui_prim && count > 0 && count <= 3) {
        const bool tme0 = (cache.flags & 2u) != 0;
        const std::uint32_t tbw0 = (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu;
        const std::uint32_t psm0 = (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu;
        const bool strip0 = fst && prim == 6 && tbw0 == 1u && psm0 == 0u &&
                            (setup[15] & 0xFFu) == 6u && ((setup[15] >> 8) & 0xFFu) == 9u;
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (int i = 0; i < count; ++i) {
            const float x = sx(vin[i]), y = sy(vin[i]);
            x0 = std::min(x0, x); x1 = std::max(x1, x);
            y0 = std::min(y0, y); y1 = std::max(y1, y);
        }
        const float w = x1 - x0, h = y1 - y0;
        const bool on_screen = x0 >= -4.0f && x1 <= 516.0f;
        const bool small = w > 2.0f && h > 1.0f && w < 0.8f * 512.0f && h < 0.7f * 448.0f;
        const bool screen_space = ofx == 0 && ofy == 0;
        const bool ortho = v[0].q > 0.99f && v[0].q < 1.01f;
        // HUD art is CLUT (PSMT8/PSMT4); direct-colour screen-space quads are
        // effects (the blue beam/ring) and must keep filling the wide frame.
        const bool clut = psm0 == 0x13u || psm0 == 0x14u || psm0 == 0x1Bu || psm0 == 0x24u || psm0 == 0x2Cu;
        // The save-effect ring is a direct-colour 256x256 screen-space quad with
        // the same 128 px scissor as the HUD; small HUD art is at most 128x128.
        const bool hud_sized = (setup[15] & 0xFFu) <= 7u && ((setup[15] >> 8) & 0xFFu) <= 7u;
        // The health bar and the minimap are 3D UI art drawn through the game's
        // UI camera (xyoff 0x7000). Their texture ids are stable, and the map
        // uses a narrow q range; targeting those avoids touching the world.
        const std::uint32_t ui_tbp = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
        const bool in_g0 = tme0 && rendered(cache.tex);
        // Left HUD: portrait frame/health bar (tbp 15200/15136/14928/14944)
        // and the left-side icons that share tbp 15072 with the minimap.
        // Right HUD: the minimap icons (15072) and the rendered minimap
        // texture (14416). 15424/15360 are NOT corrected: they are also used
        // by nearby world geometry, and moving them left a black triangle in
        // the wall while walking. 15616/15872/16224 are 3D village textures.
        const bool hud_left = ((ui_tbp == 15200u || ui_tbp == 15136u || ui_tbp == 14928u ||
                               ui_tbp == 14944u || ui_tbp == 15072u) &&
                              x1 <= 400.0f);
        const bool ui_map = ui_tbp == 15072u && x0 >= 370.0f;
        const bool ui_map_rt = in_g0 && ui_tbp == 14416u && x0 >= 390.0f && x1 <= 500.0f && y0 >= 50.0f && y1 <= 410.0f;
        const bool edge_2d = (hud_left || (ui_map && !in_g0) || ui_map_rt) && small && on_screen;
        // The game draws the 2D menu/HUD layer through its UI camera (xyoffset
        // 0x7000) and some screen-space quads. Those are the pieces that look
        // stretched when the presentation widens; the perspective 3D world
        // (xyoffset 0, q != 1) must keep filling 16:9/21:9. Scale the whole UI
        // camera layer back to the native 4:3 width, centered. This also fixes
        // large UI (Mode Select signs/text, hit counter, names) that the old
        // small-HUD-only heuristic missed.
        // Only the small screen-space HUD widgets are rescaled here; large 3D
        // UI quads (health bars, signs) must keep their original screen-space
        // geometry, otherwise the wide presentation splits/duplicates them.
        // Mode Select / Master Mode pause are handled by a 4:3 pillarbox in
        // present() instead.
        const bool hud_2d = screen_space && !in_g0 && clut && tme0 && !strip0 && on_screen && small;
        const bool hud_2d_dc = screen_space && !in_g0 && hud_sized && tme0 && !strip0 && on_screen && small;
        if (hud_2d || hud_2d_dc || edge_2d) {
            if (g_env_hud_debug) {
                static int shown_map = 0;
                if (shown_map++ < 200)
                    std::fprintf(stderr, "[hud-map] tbp %u bbox %.1f,%.1f-%.1f,%.1f anchor %s xscale %.4f zte %d zwrite %d ofx %d\n",
                                 ui_tbp, x0, y0, x1, y1,
                                 (ui_map || ui_map_rt) ? "512" : hud_left ? "0" : "auto",
                                 hud_xscale, (c.test & 1u) ? 1 : 0, g_batch.zwrite ? 1 : 0, ofx);
            }
            float anchor;
            if (hud_left) {
                anchor = 0.0f;              // portrait/health at the left edge
            } else if (ui_map || ui_map_rt) {
                anchor = 512.0f;            // minimap on the right edge
            } else if (screen_space) {
                const float gx = 0.5f * (static_cast<float>(scax0) + static_cast<float>(scax1));
                anchor = gx < 0.42f * 512.0f ? 0.0f : gx > 0.58f * 512.0f ? 512.0f : 256.0f;
            } else if (y0 >= 300.0f) {
                anchor = 256.0f;            // bottom text
            } else {
                anchor = 0.0f;              // health bar, left edge
            }
            for (int i = 0; i < count; ++i) {
                ui[i] = vin[i];
                const float x = sx(vin[i]);
                const float nx = anchor + (x - anchor) * hud_xscale;
                const long long fixed = std::llround(static_cast<double>(nx) * 16.0 + static_cast<double>(ofx));
                ui[i].x = static_cast<std::uint32_t>(std::clamp<long long>(fixed, 0, 0xFFFFFFFFll));
            }
            v = ui;
            hud_applied = true;
            // Original sprite footprint, with the exact integer formula used
            // by the raster switch below, so batching/page tracking is unchanged.
            {
                float rx0 = 1e30f, ry0 = 1e30f, rx1 = -1e30f, ry1 = -1e30f;
                for (int i = 0; i < count; ++i) {
                    rx0 = std::min(rx0, sx(vin[i])); ry0 = std::min(ry0, sy(vin[i]));
                    rx1 = std::max(rx1, sx(vin[i])); ry1 = std::max(ry1, sy(vin[i]));
                }
                if (prim == 6) {
                    omnx = std::max(scax0, static_cast<int>(std::ceil(rx0)));
                    omxx = std::min(scax1, static_cast<int>(std::ceil(rx1)) - 1);
                    omny = std::max(scay0, static_cast<int>(std::ceil(ry0)));
                    omxy = std::min(scay1, static_cast<int>(std::ceil(ry1)) - 1);
                } else {
                    omnx = std::max(scax0, static_cast<int>(std::floor(rx0)));
                    omxx = std::min(scax1, static_cast<int>(std::ceil(rx1)) - 1);
                    omny = std::max(scay0, static_cast<int>(std::floor(ry0)));
                    omxy = std::min(scay1, static_cast<int>(std::ceil(ry1)) - 1);
                }
            }
            if (g_env_hud_debug) {
                static int shown = 0;
                if (shown++ < 12)
                    std::fprintf(stderr, "[hud] prim %u tbp %u psm %u tw %u th %u bbox %.1f,%.1f-%.1f,%.1f anchor %.0f xscale %.4f ofx %d ofy %d q %.6f\n",
                                 prim, static_cast<unsigned>(c.tex0 & 0x3FFFu), psm0, 1u << (setup[15] & 0xFFu), 1u << ((setup[15] >> 8) & 0xFFu),
                                 x0, y0, x1, y1, anchor, hud_xscale, ofx, ofy, v[0].q);
            }
        }
    }

    std::uint32_t rec[kPrimWords] = {};
    int minx, miny, maxx, maxy;
    switch (prim) {
    case 3: case 4: case 5: {
        if (count < 3) return;
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]), x2 = sx(v[2]), y2 = sy(v[2]);
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (area == 0.0f) return;
        minx = std::max(scax0, first(std::min({x0, x1, x2})));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))) - 1);
        miny = std::max(scay0, first(std::min({y0, y1, y2})));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))) - 1);
        rec[1] = 0;
        const float xy[6] = {x0, y0, x1, y1, x2, y2};
        for (int i = 0; i < 6; ++i) rec[4 + i] = f2u(xy[i]);
        rec[10] = f2u(1.0f / area);
        const float sg = area > 0.0f ? 1.0f : -1.0f;
        const auto inclusive = [&](float ax, float ay, float bx, float by) {
            const float gx = (ay - by) * sg, gy = (bx - ax) * sg;
            return gx > 0.0f || (gx == 0.0f && gy > 0.0f);
        };
        rec[27] = (inclusive(x1, y1, x2, y2) ? 1u : 0u) | (inclusive(x2, y2, x0, y0) ? 2u : 0u) | (inclusive(x0, y0, x1, y1) ? 4u : 0u);
        for (int i = 0; i < 3; ++i) attrs(rec, i, v[i], fst, iip ? nullptr : &v[2]);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        rec[26] = f2u(static_cast<float>(static_cast<std::int64_t>(v[2].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 6: {
        Vertex va = v[0], vb = v[1];
        if (fst && g_env_round_sprite) round_sprite_offset(va, vb, static_cast<std::uint32_t>(ofx), static_cast<std::uint32_t>(ofy), (flags & 16384u) != 0);
        const float x0 = sx(va), y0 = sy(va), x1 = sx(vb), y1 = sy(vb);
        minx = std::max(scax0, static_cast<int>(std::ceil(std::min(x0, x1))));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) - 1);
        miny = std::max(scay0, static_cast<int>(std::ceil(std::min(y0, y1))));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) - 1);
        rec[1] = 1;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1 - x0);
        rec[7] = f2u(y1 - y0);
        attrs(rec, 0, va, fst, nullptr);
        attrs(rec, 1, vb, fst, nullptr);
        rec[24] = vb.z;
        break;
    }
    case 1: case 2: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
        minx = std::max(scax0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        miny = std::max(scay0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        rec[1] = 2;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1);
        rec[7] = f2u(y1);
        rec[8] = static_cast<std::uint32_t>(steps);
        attrs(rec, 0, v[0], fst, iip ? nullptr : &v[1]);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 0: {
        const int x = static_cast<int>(sx(v[0])), y = static_cast<int>(sy(v[0]));
        minx = maxx = x;
        miny = maxy = y;
        if (x < scax0 || x > scax1 || y < scay0 || y > scay1) return;
        rec[1] = 3;
        rec[4] = static_cast<std::uint32_t>(x);
        rec[5] = static_cast<std::uint32_t>(y);
        attrs(rec, 0, v[0], fst, nullptr);
        rec[24] = v[0].z;
        break;
    }
    default:
        return;
    }
    minx = std::max(minx, 0);
    miny = std::max(miny, 0);
    maxx = std::min(maxx, 2047);
    maxy = std::min(maxy, 2047);
    if (minx > maxx || miny > maxy) return;

    {
        // PS2_PIXEL_LOG=<frame>,<x>,<y>: read-only probe. Lists every triangle
        // of every draw whose coverage contains the pixel centre, with the
        // interpolated texture coordinate, so a visible defect can be traced to
        // a specific draw/pass.
        static const char *pl = std::getenv("PS2_PIXEL_LOG");
        int pf = -1, ppx = 0, ppy = 0;
        if (pl && std::sscanf(pl, "%d,%d,%d", &pf, &ppx, &ppy) == 3 &&
            static_cast<int>(ps2::frame_count()) == pf) {
            const float fx = static_cast<float>(ppx) + 0.5f, fy = static_cast<float>(ppy) + 0.5f;
            int hit = -1;
            float hx[3] = {0, 0, 0}, hy[3] = {0, 0, 0};
            float hu = -1.0f, hv = -1.0f;
            if (prim == 6u && count >= 2) {
                const float ax = sx(v[0]), ay = sy(v[0]), bx = sx(v[1]), by = sy(v[1]);
                if (fx >= std::min(ax, bx) && fx < std::max(ax, bx) && fy >= std::min(ay, by) && fy < std::max(ay, by)) {
                    hit = 0;
                    const float q = (fx - ax) / (bx - ax);
                    hu = static_cast<float>(v[0].u) + (static_cast<float>(v[1].u) - static_cast<float>(v[0].u)) * q;
                    hv = static_cast<float>(v[0].v) + (static_cast<float>(v[1].v) - static_cast<float>(v[0].v)) * q;
                }
            } else if ((prim == 3u && count >= 3) || (prim == 4u && count >= 3) || (prim == 5u && count >= 3)) {
                const int tris = prim == 3u ? 1 : count - 2;
                for (int t = 0; t < tris && hit < 0; ++t) {
                    int a, b, c;
                    if (prim == 3u) { a = 0; b = 1; c = 2; }
                    else if (prim == 4u) { a = t; b = t + 1; c = t + 2; if ((t & 1) == 0) { b = t + 1; } else { a = t + 1; b = t; c = t + 2; } }
                    else { a = 0; b = t + 1; c = t + 2; }
                    const float ax = sx(v[a]), ay = sy(v[a]), bx = sx(v[b]), by = sy(v[b]);
                    const float cx = sx(v[c]), cy = sy(v[c]);
                    const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
                    if (area == 0.0f) continue;
                    const float inv = 1.0f / area;
                    const float w0 = ((bx - fx) * (cy - fy) - (cx - fx) * (by - fy)) * inv;
                    const float w1 = ((cx - fx) * (ay - fy) - (ax - fx) * (cy - fy)) * inv;
                    const float w2 = 1.0f - w0 - w1;
                    if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                        hit = t;
                        hx[0] = ax; hy[0] = ay; hx[1] = bx; hy[1] = by; hx[2] = cx; hy[2] = cy;
                        hu = (static_cast<float>(v[a].u) * w0 + static_cast<float>(v[b].u) * w1 + static_cast<float>(v[c].u) * w2) / 16.0f;
                        hv = (static_cast<float>(v[a].v) * w0 + static_cast<float>(v[b].v) * w1 + static_cast<float>(v[c].v) * w2) / 16.0f;
                    }
                }
            }
            if (hit >= 0)
                std::fprintf(stderr,
                             "[pixel] f%llu idx %llu prim %u tri %d n %d tme %d tbp %u psm %02X %ux%u blend %d alpha %016llX flags %08X z %u,%u,%u bbox %d,%d..%d,%d uv %.2f,%.2f xy %d:%.2f,%.2f -> %d:%.2f,%.2f %d:%.2f,%.2f\n",
                             static_cast<unsigned long long>(ps2::frame_count()),
                             static_cast<unsigned long long>(g_draw_idx), prim, hit, count, (flags & 2u) ? 1 : 0,
                             static_cast<unsigned>(c.tex0) & 0x3FFFu,
                             static_cast<unsigned>(c.tex0 >> 20) & 0x3Fu,
                             1u << (cache.setup[15] & 0xFFu), 1u << (cache.setup[15] >> 8),
                             (flags & 8u) ? 1 : 0, static_cast<unsigned long long>(c.alpha), cache.setup[0],
                             count > 0 ? v[0].z : 0u, count > 1 ? v[1].z : 0u, count > 2 ? v[2].z : 0u,
                             minx, miny, maxx, maxy, hu, hv,
                             0, hx[0], hy[0], 1, hx[1], hy[1], 2, hx[2], hy[2]);
        }
    }

    // --- opt-in instrumentation: PS2_DRAW_LOG / PS2_BILIN_STEP ------------
    std::int64_t draw_id = -4;
    const std::uint64_t frame_now = ps2::frame_count();
    if (frame_now != g_draw_frame_seen) {
        if (g_draw_log_on && frame_now + 10 >= g_draw_log_frame && frame_now <= g_draw_log_frame + 10)
            std::fprintf(stderr, "[gs] draw frame %llu (target %llu)\n", static_cast<unsigned long long>(frame_now),
                         static_cast<unsigned long long>(g_draw_log_frame));
        g_draw_frame_seen = frame_now;
        g_draw_idx = 0;
    }
    const std::uint64_t idx_now = g_draw_idx++;
    if (draw_skipped(idx_now)) return;
    const bool log_now = g_draw_log_on && frame_now == g_draw_log_frame;
    if (log_now) draw_id = static_cast<std::int64_t>(idx_now);

    const bool tme = (cache.flags & 2u) != 0;
    // rendered() scans every 8 KiB page of the texture and is only needed by
    // the native-grid criteria and the draw log. With ordinary Bilinear it was
    // pure overhead on every textured draw (~10k/frame), so PS2_RT_SUBGRID now
    // resolves it lazily (is_rendered) instead of paying it on every draw.
    bool in_g = false;
    const auto is_rendered = [&]() {
        if (!in_g) in_g = rendered(cache.tex);
        return in_g;
    };
    if (tme && (g_bilin_step_native || log_now || g_native_tgt)) in_g = rendered(cache.tex);
    const std::uint32_t tbp0_now = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;

    // Drop the dithered PSMCT24 mask composite (see g_shadow_mask_skip).
    if (g_shadow_mask_skip && tme && cache.setup[14] == 0x01u && tbp0_now == g_shadow_mask_fbp)
        return;
    if (g_dump_at_draw >= 0 && (g_dump_frame == ~0ull || frame_now == g_dump_frame) &&
        static_cast<std::int64_t>(idx_now) == g_dump_at_draw && tme) {
        flush_all();
        submit();
        TexDumpInfo d;
        d.tbp = tbp0_now;
        d.tbw = (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu;
        d.psm = (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu;
        d.tw = 1u << (cache.setup[15] & 0xFFu);
        d.th = 1u << (cache.setup[15] >> 8);
        d.clut = cache.setup[22];
        d.cpsm = cache.setup[16];
        d.csa = cache.setup[17];
        std::fprintf(stderr, "[dump] tbp %u psm %02X %ux%u clut %u\n", d.tbp, d.psm, d.tw, d.th, d.clut);
        int rect[4];
        if (texel_rect(cache.setup, v, count, prim, fst, rect)) {
            d.u0 = rect[0]; d.v0 = rect[1]; d.u1 = rect[2]; d.v1 = rect[3];
        }
        char sfx[32];
        std::snprintf(sfx, sizeof sfx, "at%llu", static_cast<unsigned long long>(idx_now));
        dump_texture(d, sfx);
        g_dump_at_draw = -1;
    }
    // PS2_DUMP_FB_AT_DRAW=<idx>: dump the main framebuffer (fbp 0) at that draw.
    if (const char *fa = std::getenv("PS2_DUMP_FB_AT_DRAW")) {
        static bool done_fb = false;
        if (!done_fb && (g_dump_frame == ~0ull || frame_now == g_dump_frame) &&
            static_cast<std::int64_t>(idx_now) == std::strtoll(fa, nullptr, 10)) {
            flush_all();
            submit();
            char sfx[32];
            std::snprintf(sfx, sizeof sfx, "at%llu", static_cast<unsigned long long>(idx_now));
            const char *tgt = std::getenv("PS2_DUMP_FB_AT_FBP");
            dump_fb(tgt ? static_cast<std::uint32_t>(std::strtoul(tgt, nullptr, 0)) : 0u, sfx);
            if (const char *raw = std::getenv("PS2_DUMP_RAW_BYTES")) {
                unsigned off = 0, bytes = 0;
                char path[256] = {};
                if (std::sscanf(raw, "%u,%u,%255s", &off, &bytes, path) == 3 && bytes) {
                    std::vector<std::uint32_t> words(bytes / 4 + 1);
                    read_back(g_vram, words.size() * 4, words.data(),
                              (static_cast<std::uint64_t>(off) / 4) * g_scale * g_scale * 4);
                    char p2[300];
                    std::snprintf(p2, sizeof p2, "%s%llu.bin", path, static_cast<unsigned long long>(idx_now));
                    if (FILE *f = std::fopen(p2, "wb")) { std::fwrite(words.data(), 4, bytes / 4, f); std::fclose(f);
                        std::fprintf(stderr, "[rawdump] %s %u bytes\n", p2, bytes); }
                }
            }
            done_fb = true;
        }
    }
    // The FMV player uploads each frame as eight 64x512 PSMCT32 strips
    // (tbw 1) and draws them 1:1 as sprites. The native-texel bilinear step is
    // meant for supersampled/magnified textures; on these strips it pulls the
    // texture's wrapped edge column into the last pixel and every strip boundary
    // becomes a vertical line. Keep the native step off that layout.
    const std::uint32_t now_tbw = (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu;
    const std::uint32_t now_psm = (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu;
    const bool video_strip = fst && prim == 6 && now_tbw == 1u && now_psm == 0u &&
                             (cache.setup[15] & 0xFFu) == 6u && ((cache.setup[15] >> 8) & 0xFFu) == 9u;
    // PS2_ALPHA_LOG=1: one line per frame with the character body's vertex
    // alpha and its screen size (distance proxy).
    static const bool alpha_log = std::getenv("PS2_ALPHA_LOG") != nullptr;
    if (alpha_log && prim >= 3u && prim <= 5u && (flags & 2u) != 0u && draw_tbp == 15872u && count > 0 && count <= 3) {
        static std::uint64_t last_f = ~0ull;
        if (frame_now != last_f) {
            last_f = frame_now;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (int i = 0; i < count; ++i) {
                const float x = sx(vin[i]), y = sy(vin[i]);
                x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
            }
            std::fprintf(stderr, "[alpha] f%llu a=%u first-tri-bbox %.0fx%.0f\n",
                         (unsigned long long)frame_now, vin[0].a, x1 - x0, y1 - y0);
        }
    }
    if (g_vu_draw_prog) {
        std::fprintf(stderr, "[vudraw] f%llu idx %llu prim %u tbp %u test %016llX vu1_entry 0x%04X fn %p\n",
                     static_cast<unsigned long long>(frame_now), static_cast<unsigned long long>(idx_now), prim,
                     tbp0_now, static_cast<unsigned long long>(c.test),
                     ps2::vu::current_entry(), ps2::vu::current_fn());
    }
    if (g_z_trace) {
        const std::uint32_t want = static_cast<std::uint32_t>(std::strtoul(g_z_trace, nullptr, 0));
        if (tbp0_now == want)
            std::fprintf(stderr, "[z f%llu idx %llu prim %u tme %d test %016llX zbuf %016llX z0 %08X dz1 %08X dz2 %08X bbox %d,%d..%d,%d\n",
                         static_cast<unsigned long long>(frame_now), static_cast<unsigned long long>(g_draw_idx - 1),
                         prim, tme ? 1 : 0, static_cast<unsigned long long>(c.test), static_cast<unsigned long long>(c.zbuf),
                         cache.setup[24], cache.setup[25], cache.setup[26], minx, miny, maxx, maxy);
    }
    if (g_draw_region) {
        int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        if (std::sscanf(g_draw_region, "%d,%d,%d,%d", &rx0, &ry0, &rx1, &ry1) == 4 &&
            maxx >= rx0 && minx <= rx1 && maxy >= ry0 && miny <= ry1) {
            const int tw = 1 << (cache.setup[15] & 0xFFu), th = 1 << (cache.setup[15] >> 8);
            int sr[4] = {0, 0, -1, -1};
            texel_rect(cache.setup, v, count, prim, fst, sr);
            std::fprintf(stderr,
                "[region] f%d idx %llu prim %u fst %d tme %d tbp %u tbw %u psm %02X %dx%d tcc %d tfx %u "
                "tex1 %016llX clamp %d abe %d alpha %08llX test %08llX zbuf %016llX fba %d fbp %u fbpsm %02X "
                "bbox %d,%d..%d,%d uv %d,%d..%d,%d flags %08X\n",
                static_cast<int>(frame_now), static_cast<unsigned long long>(g_draw_idx - 1), prim, fst ? 1 : 0,
                tme ? 1 : 0, tbp0_now, now_tbw, now_psm, tw, th,
                static_cast<int>((c.tex0 >> 34) & 1u), static_cast<unsigned>((c.tex0 >> 35) & 3u),
                static_cast<unsigned long long>(c.tex1), static_cast<int>(c.clamp & 0xFu),
                (attr & 0x40u) ? 1 : 0, static_cast<unsigned long long>(c.alpha),
                static_cast<unsigned long long>(c.test), static_cast<unsigned long long>(c.zbuf),
                static_cast<int>((c.fba & 1u)), cache.setup[1], static_cast<unsigned>(cache.setup[3]),
                minx, miny, maxx, maxy, sr[0], sr[1], sr[2], sr[3], cache.setup[0]);
        }
    }
    if (g_scaling_log) {
        static int last_frame = -1;
        static std::uint64_t frame_draws = 0, frame_marked = 0, frame_up = 0, frame_down = 0, frame_lines = 0;
        if (last_frame != static_cast<int>(frame_now)) {
            if (last_frame >= 0 && frame_draws)
                std::fprintf(stderr, "[scaling] frame %d: marked %llu/%llu (up %llu, down %llu)\n",
                             last_frame, static_cast<unsigned long long>(frame_marked),
                             static_cast<unsigned long long>(frame_draws),
                             static_cast<unsigned long long>(frame_up), static_cast<unsigned long long>(frame_down));
            last_frame = static_cast<int>(frame_now);
            frame_draws = frame_marked = frame_up = frame_down = 0;
        }
        ++frame_draws;
        int sr[4];
        if (tme && texel_rect(cache.setup, v, count, prim, fst, sr)) {
            const std::uint32_t tw = 1u << (cache.setup[15] & 0xFFu), th = 1u << (cache.setup[15] >> 8);
            const int tex_w = std::min(sr[2] - sr[0] + 1, static_cast<int>(tw));
            const int tex_h = std::min(sr[3] - sr[1] + 1, static_cast<int>(th));
            const int draw_w = maxx - minx + 1, draw_h = maxy - miny + 1;
            const int bpp = now_psm == 0x14u || now_psm == 0x24u || now_psm == 0x2Cu ? 4
                          : now_psm == 0x13u || now_psm == 0x1Bu ? 8
                          : now_psm == 0x02u ? 16 : now_psm == 0x01u ? 24 : 32;
            const bool mmag = ((static_cast<std::uint32_t>(c.tex1) >> 5) & 1u) != 0u;
            const bool abe = (attr & 0x40u) != 0u;
            const std::uint32_t ac = (static_cast<std::uint32_t>(c.alpha) >> 4) & 3u;
            const std::uint32_t afix = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
            const bool disc = (cache.setup[4] & 0xFFFFFFu) != 0u;
            const bool tri = rec_kind_triangle(prim);
            const bool no_resize = std::abs(draw_w - tex_w) <= 1 && std::abs(draw_h - tex_h) <= 1;
            const bool up = now_tbw <= cache.setup[2] && (draw_w / std::max(1, tex_w) >= 4 || draw_h / std::max(1, tex_h) >= 4);
            const bool down = now_tbw >= cache.setup[2] && draw_w <= tex_w * 0.75f && draw_h <= tex_h * 0.75f;
            int kind = 0;
            if (mmag && tri && bpp > 8 && tex_w > 0 && tex_h > 0 && !no_resize) {
                if (up && abe) kind = 2;
                else if (down && (disc || (abe && ac == 2u && afix == 255u))) kind = 1;
            }
            if (kind) {
                ++frame_marked;
                ++g_scaling_marked;
                if (kind == 2) ++frame_up; else ++frame_down;
                if (frame_lines < 40) {
                    ++frame_lines;
                    std::fprintf(stderr,
                        "[scaling] f%d draw %llu prim %u fst %d tbp %u psm %02X %dx%d -> %dx%d dest fbp %u fbw %u "
                        "tbw %u abe %d alpha %08llX kind %d\n",
                        static_cast<int>(frame_now), static_cast<unsigned long long>(g_draw_idx - 1), prim, fst ? 1 : 0,
                        tbp0_now, now_psm, tex_w, tex_h, draw_w, draw_h, cache.setup[1], cache.setup[2], now_tbw,
                        abe ? 1 : 0, static_cast<unsigned long long>(c.alpha), kind);
                }
            }
        }
    }
    bool wants_native = false;
    if (!video_strip && tme) {
        // Texture Filtering=Bilinear: the HUD/minimap camera (xyoff 0x7000/
        // 0x7200) draws text, icons, the life bar and the map. Sampling those
        // on the supersampled grid gives one-subtexel ramps and the enlarged
        // image looks hard/pixelated. Use the native texel grid for the whole
        // Texture Filtering=Bilinear: the HUD/minimap camera (xyoff 0x7000/
        // 0x7200) draws text, icons, the life bar, the name plates and the map.
        // The sub grid (default) keeps them bilinearly magnified/smooth at any
        // internal scale; PS2_UI_NATIVE=1 restores the old native-grid sampling
        // (one flat SCALE x SCALE block per texel, blockier as the scale rises).
        // The 3D world and the FMV strips always use the sub grid.
        const bool ui_camera = ofx == 0x7000 && ofy == 0x7200 &&
                               g_env_ui_native && !g_env_no_ui_native;
        const bool ui_sub = !g_ui_sub_tbps.empty() &&
            std::find(g_ui_sub_tbps.begin(), g_ui_sub_tbps.end(), tbp0_now) != g_ui_sub_tbps.end();
        if (g_options.filter == 1 && ui_camera && !ui_sub) wants_native = true;
        if (g_options.filter == 1 && !wants_native && g_env_fb_native &&
            (now_psm == 0u || now_psm == 1u || now_psm == 2u || now_psm == 3u || now_psm == 0x30u)) {
            // Framebuffer-format textures whose pages the raster wrote this
            // frame are the game's own screen copies (blur / feedback / bloom
            // passes). They hold native-resolution data: on the supersampled
            // grid their sampling offsets get multiplied by the internal scale,
            // which is the displaced "ghost"/shadow PCSX2 fixes with
            // "Half Pixel Offset: Align to Native". Sample them 1:1 instead.
            const std::uint32_t ttw = 1u << (cache.setup[15] & 0xFFu);
            const std::uint32_t tth = 1u << (cache.setup[15] >> 8);
            if (rendered(pages(tbp0_now, now_tbw, now_psm, 0, 0, ttw - 1, tth - 1))) {
                wants_native = true;
                ++g_native_feedback;
            }
        }
        if (g_options.filter == 1 && !ui_sub && !wants_native) {
            wants_native = std::find(g_native_tbps.begin(), g_native_tbps.end(), tbp0_now) != g_native_tbps.end();
            if (!wants_native && g_native_max_tex) {
                const std::uint32_t tw = 1u << (cache.setup[15] & 0xFFu);
                const std::uint32_t th = 1u << (cache.setup[15] >> 8);
                // Small 2D art (icons, text atlases, banners) is meant to stay on
                // the native grid. A small RENDER TARGET is different: the bloom
                // / glow pyramid has 64x64 levels, and sampling those on the
                // native grid copies one sub-texel per texel, which displaces the
                // glow (the "bloom ghost"). Keep render-target reads on the sub
                // grid unless the caller explicitly asked otherwise.
                if (tw <= g_native_max_tex && th <= g_native_max_tex && (g_env_bloom_native || !is_rendered()))
                    wants_native = true;
            }
            if (!wants_native && g_native_mag > 0.0f) {
                int ur[4];
                if (texel_rect(cache.setup, v, count, prim, fst, ur)) {
                    const float uw = static_cast<float>(std::max(1, ur[2] - ur[0] + 1));
                    const float vh = static_cast<float>(std::max(1, ur[3] - ur[1] + 1));
                    const float sw = static_cast<float>(std::max(1, maxx - minx + 1));
                    const float sh = static_cast<float>(std::max(1, maxy - miny + 1));
                    const float mag = std::max(sw / uw, sh / vh);
                    if (mag >= g_native_mag) wants_native = true;
                }
            }
        }
        if (!wants_native && g_bilin_step_native) wants_native = !in_g;
        if (!wants_native && !g_bilin_tbps.empty())
            wants_native = std::find(g_bilin_tbps.begin(), g_bilin_tbps.end(), tbp0_now) != g_bilin_tbps.end();
    }
    const bool rt_except = !g_rt_subgrid_except.empty() &&
        std::find(g_rt_subgrid_except.begin(), g_rt_subgrid_except.end(), tbp0_now) != g_rt_subgrid_except.end();
    if (g_rt_subgrid && wants_native && tme && !rt_except && is_rendered()) wants_native = false;
    if (g_dump_on) {
        static int dbg = 0;
        if (dbg < 6) { ++dbg; std::fprintf(stderr, "[dumpdbg] frame %llu tme %d tbp %u target %llu\n",
            static_cast<unsigned long long>(frame_now), tme ? 1 : 0, tbp0_now, static_cast<unsigned long long>(g_dump_frame)); }
    }
    if (g_dump_on && frame_now >= g_dump_frame && tme &&
        std::find(g_dump_tbps.begin(), g_dump_tbps.end(), tbp0_now) != g_dump_tbps.end() &&
        g_dump_info.find(tbp0_now) == g_dump_info.end()) {
        TexDumpInfo d;
        d.tbp = tbp0_now;
        d.tbw = (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu;
        d.psm = (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu;
        d.tw = 1u << (cache.setup[15] & 0xFFu);
        d.th = 1u << (cache.setup[15] >> 8);
        d.clut = cache.setup[22];
        d.cpsm = cache.setup[16];
        d.csa = cache.setup[17];
        int rect[4];
        if (texel_rect(cache.setup, v, count, prim, fst, rect)) {
            d.u0 = rect[0]; d.v0 = rect[1]; d.u1 = rect[2]; d.v1 = rect[3];
        }
        g_dump_info[tbp0_now] = d;
    }
    const bool excluded = std::find(g_bilin_exclude.begin(), g_bilin_exclude.end(), tbp0_now) != g_bilin_exclude.end();
    if (!video_strip && g_bilin_step_writer && tme && !excluded && !wants_native) {
        int wr[4];
        if (texel_rect(cache.setup, v, count, prim, fst, wr)) {
            const std::uint32_t ntbw = (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu;
            const std::uint32_t ntpsm = (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu;
            if (g_writer_exact) {
                wants_native = pages_static_exact(tbp0_now, ntbw, ntpsm, wr[0], wr[1], wr[2], wr[3]);
            } else {
                const Range used = pages(tbp0_now, ntbw, ntpsm, wr[0], wr[1], wr[2], wr[3]);
                bool stat = true;
                for (std::uint64_t at = used.lo; at < used.hi; at += 8192) {
                    const std::int64_t w = g_page_writer[(at >> 13) & 511u];
                    if (w != -1 && w != -3) {
                        stat = false;
                        break;
                    }
                }
                wants_native = stat;
            }
        }
    }
    if (const char *nd = g_env_native_dump) {
        if (frame_now == std::strtoull(nd, nullptr, 10) && tme) {
            int ur[4] = {-1, -1, -1, -1};
            texel_rect(cache.setup, v, count, prim, fst, ur);
            std::fprintf(stderr,
                         "[nd] idx %llu prim %u fst %u tbp %u tbw %u psm %02X tw %u th %u "
                         "box %d,%d..%d,%d uv %d,%d..%d,%d xy %d,%d native %u\n",
                         static_cast<unsigned long long>(idx_now), prim, fst ? 1u : 0u,
                         tbp0_now, (static_cast<std::uint32_t>(c.tex0) >> 14) & 0x3Fu,
                         (static_cast<std::uint32_t>(c.tex0) >> 20) & 0x3Fu,
                         1u << (cache.setup[15] & 0xFFu), 1u << (cache.setup[15] >> 8),
                         minx, miny, maxx, maxy, ur[0], ur[1], ur[2], ur[3],
                         ofx, ofy, wants_native ? 1u : 0u);
        }
    }

    std::uint32_t tex_flags = cache.setup[0];
    if (std::getenv("PS2_SHADOW_DEBUG2") && tme && tbp0_now == 14336u && frame_now == 20128)
        std::fprintf(stderr, "[shadowdbg] idx %llu psm %u ta0 %u ta1 %u tcc %d dec %u\n",
                     (unsigned long long)idx_now, now_psm, cache.setup[20] & 0xFFu, (cache.setup[20] >> 8) & 0xFFu,
                     (cache.setup[0] & 8192u) ? 1 : 0, cache.setup[24]);
    if (tme && std::find(g_ncov_tbps.begin(), g_ncov_tbps.end(), tbp0_now) != g_ncov_tbps.end())
        tex_flags |= 0x80000000u;
    else tex_flags &= ~0x80000000u;
    // Soft 2D text/UI: the UI camera (subtitle, name plates, HUD text) plus the
    // small text atlases listed in g_soft_tbps.
    if (wants_native) tex_flags |= 0x20000u;
    else tex_flags &= ~0x20000u;
    // PS2_TEX_SMOOTH: only magnified perspective (3D) draws. Screen-space flat
    // draws (HUD, gauges, 2D icons) keep the untouched crisp sampling.
    bool soft_ok = false;
    // Only the narrow textures that carry raster text (banners/signs, 64 px
    // wide). Wider atlases (walls, the 512x256 body) stay on plain bilinear.
    // PS2_TEX_SMOOTH_ALL=1 is a diagnostic A/B: applies the filter to every
    // textured draw (except framebuffer-format copies) so a 2D screen can be
    // compared bilinear x bicubic.
    static const bool smooth_all = std::getenv("PS2_TEX_SMOOTH_ALL") != nullptr;
    const bool fb_fmt = now_psm == 0u || now_psm == 1u || now_psm == 2u || now_psm == 3u || now_psm == 0x30u;
    const std::uint32_t stw = 1u << (cache.setup[15] & 0xFFu);
    const std::uint32_t sth = 1u << (cache.setup[15] >> 8);
    if (smooth_all) {
        soft_ok = g_tex_smooth > 0.0f && g_scale > 1u && tme && !fb_fmt && count > 0;
    } else if (g_tex_smooth > 0.0f && g_scale > 1u && tme && !fst && count > 0 &&
        stw <= 64u && sth > stw && maxx - minx <= 192 && maxy - miny <= 192) {
        // Small on screen (banners, plaques, signage). Large layers that use
        // narrow atlas pages (sky/ground strips) stay on the single-tap path:
        // the filter is only worth its cost on the small text-bearing draws.
        bool flat = true;
        for (int i = 1; i < count && flat; ++i)
            if (v[i].z != v[0].z) flat = false;
        soft_ok = !flat;
    }
    if (soft_ok) tex_flags |= 0x10000u;
    else tex_flags &= ~0x10000u;
    {
        static const char *sl = std::getenv("PS2_SMOOTH_LOG");
        if (sl) {
            const unsigned long long target = std::strtoull(sl, nullptr, 10);
            if (ps2::frame_count() == target && soft_ok)
                std::fprintf(stderr, "[smooth] idx %llu prim %u fst %d tbp %u psm %02X %ux%u bbox %d,%d..%d,%d\n",
                             static_cast<unsigned long long>(g_draw_idx - 1), prim, fst ? 1 : 0,
                             static_cast<unsigned>(c.tex0) & 0x3FFFu,
                             static_cast<unsigned>(c.tex0 >> 20) & 0x3Fu,
                             1u << (cache.setup[15] & 0xFFu), 1u << (cache.setup[15] >> 8),
                             minx, miny, maxx, maxy);
        }
    }
    // A framebuffer read samples texels that are centred on the native pixels
    // (they were written pixel by pixel), so the sprite coordinate has to be
    // the pixel centre, not the pixel edge the GS uses for normal textures.
    // Using the edge shifts every glow/bloom layer half a texel -> "displaced"
    // shadow. Opt-in with PS2_RT_SUBGRID.
    if (g_rt_subgrid && g_rt_centre && tme && is_rendered()) tex_flags |= 0x40000u;
    else tex_flags &= ~0x40000u;
    // ------------------------------------------------------------------
    // PCSX2 GSRendererHW::IsScalingDraw (downscale branch):
    //   is_smaller   = draw <= tex * 0.75 on BOTH axes
    //   is_downscale = TBW >= FBW && is_smaller  (destination discarded)
    // Only those draws get the native-scale post-effect target and the
    // footprint-averaged source (m_downscale_source).
    const bool downscale_flag = [&] {
        if (!(g_native_tgt || g_rt_soft) || !tme || cache.setup[1] == 0u || !is_rendered()) return false;
        int nr[4];
        if (!texel_rect(cache.setup, v, count, prim, fst, nr)) return false;
        const float uw = static_cast<float>(std::max(1, nr[2] - nr[0] + 1));
        const float vh = static_cast<float>(std::max(1, nr[3] - nr[1] + 1));
        const float sw = static_cast<float>(std::max(1, maxx - minx + 1));
        const float sh = static_cast<float>(std::max(1, maxy - miny + 1));
        return (sw <= uw * 0.75f && sh <= vh * 0.75f) && cache.setup[13] >= cache.setup[2];
    }();
    if (g_rt_soft && downscale_flag) tex_flags |= 0x80000u;
    else tex_flags &= ~0x80000u;
    if (tme && g_rt_shift != 0.0f && is_rendered()) tex_flags |= 0x200000u;
    else tex_flags &= ~0x200000u;
    if (tme && cache.setup[1] == 0u && g_rt_dim != 1.0f && is_rendered()) tex_flags |= 0x400000u;
    else tex_flags &= ~0x400000u;
    if (tme && g_half_pixel != 0.0f && is_rendered()) tex_flags |= 0x800000u;
    else tex_flags &= ~0x800000u;
    // Native-scale render target (see g_native_rt_fbp): write one sample per
    // native texel so the additive composite that reads it back has no stipple.
    const bool effect_target = g_native_rt_write && g_native_rt_fbp != 0u && cache.setup[1] == g_native_rt_fbp;
    if (effect_target) g_native_rt_dirty = true;
    if ((downscale_flag && g_native_tgt) || effect_target) {
        const std::uint32_t env_tgt = [] {
            const char *e = std::getenv("PS2_NATIVE_TGT_FBP");
            return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 0)) : 0u;
        }();
        if (env_tgt == 0u || cache.setup[1] == env_tgt) {
            tex_flags |= 0x1000000u;
            if (std::getenv("PS2_NATIVE_TGT_DEBUG")) {
                static int dbg = 0;
                if (dbg < 24) { ++dbg; std::fprintf(stderr, "[ntgt] idx %llu tbp %u fbp %u box %d,%d..%d,%d\n",
                    static_cast<unsigned long long>(idx_now), tbp0_now, cache.setup[1], minx, miny, maxx, maxy); }
            }
        } else {
            tex_flags &= ~0x1000000u;
        }
    } else {
        tex_flags &= ~0x1000000u;
    }
    // Read side of the native-scale target: bilinear between native texel
    // centres (F_NATIVE_STEP), so the 256x256 buffer upscales smoothly instead
    // of as 5x5 blocks.
    const bool native_step_tbp =
        (!g_bilin_tbps.empty() &&
         std::find(g_bilin_tbps.begin(), g_bilin_tbps.end(), tbp0_now) != g_bilin_tbps.end()) ||
        (tme && g_native_rt_read && g_native_rt_fbp != 0u && tbp0_now == g_native_rt_fbp);
    if (native_step_tbp) tex_flags |= 0x2000000u;
    else tex_flags &= ~0x2000000u;
    if (g_fba_alpha) tex_flags |= 0x100000u;
    else tex_flags &= ~0x100000u;
    // Shadow-pass depth bias (PS2_SHADOW_BIAS).
    const bool shadow_draw = (c.test & 7u) == 0u && ((c.test >> 11) & 3u) == 0u && ((c.test >> 17) & 3u) != 1u;
    if (g_shadow_bias && shadow_draw) tex_flags |= 0x8000000u;
    else tex_flags &= ~0x8000000u;
    // PS2_SHADOW_ZLESS: use LESS instead of the game's GEQUAL for the shadow
    // pass, so only the nearest layer survives (diagnostic).
    static const bool shadow_zless = std::getenv("PS2_SHADOW_ZLESS") != nullptr;
    if (shadow_zless && shadow_draw) tex_flags |= 0x10000000u;
    else tex_flags &= ~0x10000000u;
    // PS2_OUTLINE_BIAS: toon-outline hull (untextured ATST=0 multiply pass).
    // Push it back so it only survives where it extends past the silhouette.
    const bool outline_hull = g_outline_mode == 2u && g_outline_bias != 0u && (attr & 7u) >= 3u && (attr & 7u) <= 5u &&
                              (attr & 0x10u) == 0u && (attr & 0x40u) != 0u &&
                              (c.test & 7u) == 0u && ((c.test >> 16) & 1u) != 0u &&
                              ((c.test >> 17) & 3u) == 2u;
    if (outline_hull) tex_flags |= 0x20000000u;
    else tex_flags &= ~0x20000000u;
    // PS2_OUTLINE_ALPHA: cap the blend alpha of the untextured self-shadow hull
    // so it does not multiply the scene behind an NPC to black while the
    // character is fading/ghosting in.
    const bool shadow044 = g_outline_alpha_cap != 0u && (attr & 7u) >= 3u && (attr & 7u) <= 5u &&
                           (attr & 0x10u) == 0u && (attr & 0x40u) != 0u &&
                           (c.test & 7u) == 0u && ((c.test >> 16) & 1u) != 0u &&
                           ((c.test >> 17) & 3u) == 2u && (c.tex0 & 0x3FFFu) == 14272u &&
                           (attr & 0xFFu) == 0x44u;
    if (shadow044) tex_flags |= 0x40000000u;
    else tex_flags &= ~0x40000000u;
    // Shadow overlay while the character body fades in (PS2_SHADOW_FADE).
    if (g_shadow_fade && (c.test & 7u) == 0u && ((c.test >> 11) & 3u) == 0u &&
        ((c.test >> 17) & 3u) != 1u && g_last_body_alpha < 64u)
        tex_flags |= 0x4000000u;
    else
        tex_flags &= ~0x4000000u;
    cache.setup[0] = tex_flags;

    if (log_now) {
        DrawRow r;
        r.idx = static_cast<std::uint64_t>(draw_id);
        r.prim = prim;
        r.fst = fst ? 1u : 0u;
        r.tme = (cache.flags & 2u) ? 1u : 0u;
        const std::uint32_t t0 = static_cast<std::uint32_t>(c.tex0);
        r.tbp0 = t0 & 0x3FFFu;
        r.tbw = (t0 >> 14) & 0x3Fu;
        r.psm = (t0 >> 20) & 0x3Fu;
        r.tw = 1u << (cache.setup[15] & 0xFFu);
        r.th = 1u << (cache.setup[15] >> 8);
        r.tex1 = c.tex1;
        r.clamp_raw = c.clamp;
        r.fbp = cache.setup[1];
        r.fbw = cache.setup[2];
        r.fbpsm = cache.setup[3];
        r.abe = (cache.flags & 8u) ? 1u : 0u;
        r.alpha_raw = c.alpha;
        r.x0 = minx; r.y0 = miny; r.x1 = maxx; r.y1 = maxy;
        int rect[4] = {-1, -1, -1, -1};
        if (cache.flags & 2u) texel_rect(cache.setup, v, count, prim, fst, rect);
        r.u0 = rect[0]; r.v0 = rect[1]; r.u1 = rect[2]; r.v1 = rect[3];
        const int tw = 1 << (cache.setup[15] & 0xFFu), th = 1 << (cache.setup[15] >> 8);
        const auto tex_uv = [&](const Vertex &p, float &uu, float &vv) {
            if (fst) {
                uu = static_cast<float>(p.u) / 16.0f;
                vv = static_cast<float>(p.v) / 16.0f;
                return true;
            }
            const float q = prim == 6 ? v[count - 1].q : p.q;
            if (!(q > 0.0f) || !(v[0].q > 0.0f)) return false;
            uu = p.s / q * static_cast<float>(tw);
            vv = p.t / q * static_cast<float>(th);
            return true;
        };
        float gu = 0.0f, gv = 0.0f;
        if (prim >= 3 && prim <= 5 && count >= 3) {
            float au, av, bu, bv, cu, cv;
            if (tex_uv(v[0], au, av) && tex_uv(v[1], bu, bv) && tex_uv(v[2], cu, cv)) {
                const float ax = sx(v[0]), ay = sy(v[0]), bx = sx(v[1]), by = sy(v[1]), cx = sx(v[2]), cy = sy(v[2]);
                const float det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
                if (det != 0.0f) {
                    gu = ((bu - au) * (cy - ay) - (cu - au) * (by - ay)) / det;
                    gv = ((cv - av) * (bx - ax) - (bv - av) * (cx - ax)) / det;
                }
            }
        } else if (count >= 2) {
            float au, av, bu, bv;
            if (tex_uv(v[0], au, av) && tex_uv(v[count - 1], bu, bv)) {
                const float dx = sx(v[count - 1]) - sx(v[0]), dy = sy(v[count - 1]) - sy(v[0]);
                if (dx != 0.0f) gu = (bu - au) / dx;
                if (dy != 0.0f) gv = (bv - av) / dy;
            }
        }
        r.dudx = std::fabs(gu);
        r.dvdy = std::fabs(gv);
        r.flags = cache.flags;
        r.f_bilinear = (cache.flags & 16384u) ? 1u : 0u;
        r.flags_final = tex_flags;
        r.step_native = wants_native ? 1u : 0u;
        r.in_g_rendered = in_g ? 1u : 0u;
        if (cache.flags & 2u) {
            char wb[32];
            std::int64_t found = -5;
            bool mixed = false;
            for (std::uint64_t at = cache.tex.lo; at < cache.tex.hi; at += 8192) {
                const std::int64_t w = g_page_writer[(at >> 13) & 511u];
                if (found == -5) found = w;
                else if (w != found) mixed = true;
            }
            r.last_writer = mixed ? "mixed" : found == -5 ? "-" : writer_name(found, wb);
        } else {
            r.last_writer = "-";
        }
        g_rows.push_back(r);
        ++g_batch.rows;
    }
    // ---------------------------------------------------------------------

    Batch &b = g_batch;
    const bool zte = flags & 512u;
    const std::uint64_t key = cache.key;
    if (b.key != ~0ull && b.key != key) emit_all();
    const Range &tex = cache.tex;
    if (flags & 2u) {
        if (!b.prims.empty()) {
            batch_ranges();
            const auto written = [&](const Range &t) { return t.overlaps(b.fb_range.lo, b.fb_range.hi) || (b.zwrite && t.overlaps(b.z_range.lo, b.z_range.hi)); };
            int rect[4];
            if (written(tex)) {
                if (!texel_rect(setup, v, count, prim, fst, rect)) {
                    emit_all();
                } else {
                    const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
                    const bool small = rect[2] - rect[0] < 64 && rect[3] - rect[1] < 64;
                    const bool cached = !g_env_flush_rt && b.texflushes == g_texflushes && small && shares_frame(setup, b);
                    const bool frame = !cached && (shares_frame(setup, b) ? drawn_under(b, rect) : used.overlaps(b.fb_range.lo, b.fb_range.hi));
                    if (frame || (b.zwrite && used.overlaps(b.z_range.lo, b.z_range.hi))) emit_all();
                }
            }
        }
    }
    if (b.prims.empty()) {
        b.texflushes = g_texflushes;
        b.key = key;
        b.fbp = setup[1];
        b.fbw = setup[2];
        b.fpsm = setup[3];
        b.zbp = setup[5];
        b.zpsm = setup[6];
        b.zte = false;
        b.zwrite = false;
        b.rx1 = -2;
    }
    b.zte = b.zte || zte;
    b.zwrite = b.zwrite || (zte && !(flags & 32u));
    // Coverage rect of the texture area this draw samples. Only worth computing
    // for the small draws (sprites, icons, cutscene cut-outs); the big background
    // batches keep "no clamp" so page tiling is untouched.
    cache.setup[25] = 0xFFFFFFFFu;
    cache.setup[26] = 0xFFFFFFFFu;
    if (tme && count <= 16 && g_env_tex_rect_clamp) {
        int r[4];
        if (g_env_force_rect) { r[0] = 0; r[1] = 0; r[2] = 2; r[3] = 2;
            cache.setup[25] = 0u | (0u << 16); cache.setup[26] = 2u | (2u << 16);
        } else if (texel_rect(cache.setup, v, count, prim, fst, r)) {
            const auto pack = [](int a) { return static_cast<std::uint32_t>(std::clamp(a, 0, 0xFFFF)); };
            cache.setup[25] = pack(r[0]) | (pack(r[1]) << 16);
            cache.setup[26] = pack(r[2]) | (pack(r[3]) << 16);
        }
    }
    const std::size_t setups = b.setups.size() / kSetupWords;
    std::uint32_t setup_index;
    if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0) {
        setup_index = static_cast<std::uint32_t>(setups - 1);
    } else {
        setup_index = static_cast<std::uint32_t>(setups);
        b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
    }
    if (flags & 2u) {
        if (g_batch_reads.empty() || g_batch_reads.back().lo != tex.lo || g_batch_reads.back().hi != tex.hi) {
            bool known = false;
            for (const Range &t : g_batch_reads) known = known || (t.lo <= tex.lo && tex.hi <= t.hi);
            if (!known) g_batch_reads.push_back(tex);
        }
    }
    if (!hud_applied) {
        omnx = minx; omny = miny; omxx = maxx; omxy = maxy;
    }
    // PS2_SKIP_UNTEXTURED diagnostic: drop every untextured draw (the black
    // outline/shadow passes) to see what the textured character looks like.
    if (!tme && std::getenv("PS2_SKIP_UNTEXTURED")) return;
    rec[0] = setup_index;
    rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
    rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
    b.prims.insert(b.prims.end(), rec, rec + kPrimWords);
    g_batch_tme = tme;
    if (b.rows == 1) g_rows_start = g_rows.size() - 1;
    g_batch_writer = draw_id;
    b.boxes.push_back(static_cast<std::uint32_t>(omnx) | (static_cast<std::uint32_t>(omny) << 16));
    b.boxes.push_back(static_cast<std::uint32_t>(omxx) | (static_cast<std::uint32_t>(omxy) << 16));
    b.minx = std::min(b.minx, omnx);
    b.miny = std::min(b.miny, omny);
    b.maxx = std::max(b.maxx, omxx);
    b.maxy = std::max(b.maxy, omxy);
    // Native-scale target: the draws wrote one sample per native texel, so
    // replicate sub-texel 0 to the rest before this draw samples it. The
    // dispatch is queued after the batch that holds those draws (the batch is
    // flushed on the state change) and before this draw's own dispatch.
    if (g_native_rt_write && tme && g_native_rt_read && g_native_rt_fbp != 0u && tbp0_now == g_native_rt_fbp && g_native_rt_dirty) {
        const std::uint32_t tw = 1u << (cache.setup[15] & 0xFFu), th = 1u << (cache.setup[15] >> 8);
        const Range r = pages(tbp0_now, now_tbw, now_psm, 0, 0, static_cast<int>(tw) - 1, static_cast<int>(th) - 1);
        const std::uint32_t lo = static_cast<std::uint32_t>(r.lo / 4);
        const std::uint32_t words = r.hi > r.lo ? static_cast<std::uint32_t>((r.hi - r.lo) / 4) : 0u;
        if (words) dispatch_linear(kReplicate, words, push_params({lo, lo + words}));
        g_native_rt_dirty = false;
    }
    if (b.prims.size() >= kPrimWords * 65536) emit_all();
}

void image_begin(const State &s) {
    // The backend owns VRAM; the local shadow uploads are not used to render.
    // Keep only the CPU-side shadow (feed_image) for state files/readbacks.
    if (gsdx_ipc::active()) return;
    flush_image();
    Image &im = g_image;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    im = Image{};
    im.dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    im.dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    im.dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    im.dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    im.dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    im.rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    im.total = im.rrw * (static_cast<std::uint32_t>(reg >> 32) & 0xFFFu);
    im.bpp = bits_per_pixel(im.dpsm);
    im.id = ++g_image_ids ? g_image_ids : ++g_image_ids;
    im.active = im.total != 0;
}

void image_data(const std::uint8_t *data, std::size_t bytes) {
    if (gsdx_ipc::active()) return;
    Image &im = g_image;
    if (!im.active) return;
    if (im.pending.empty() && !im.lead_bits) {
        const std::uint64_t used = queue_upload(data, bytes, 0);
        const std::size_t whole = static_cast<std::size_t>(used / 8);
        if (im.done < im.total && whole < bytes) im.pending.assign(data + whole, data + bytes);
        im.lead_bits = static_cast<std::uint32_t>(used % 8);
        finish_image_if_done();
        return;
    }
    im.pending.insert(im.pending.end(), data, data + bytes);
}

void local_copy(const State &s) {
    if (gsdx_ipc::active()) return;
    flush_all();
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return;
    const Range dst_pages = pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                  static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                                  (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1);
    mark_rendered(dst_pages);
    mark_written(dst_pages, -2);
    if (trace_hit(dst_pages.lo, dst_pages.hi))
        std::fprintf(stderr, "[trace cp] f%llu src tbp %u tbw %u psm %02X (%u,%u) -> dbp %u dbw %u psm %02X (%u,%u) %ux%u\n",
                     (unsigned long long)ps2::frame_count(),
                     static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                     static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu,
                     static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                     static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h);
    const std::uint32_t read = push_params({static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                                            static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu, w, h});
    const std::uint32_t write = push_params({static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                             static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h,
                                             static_cast<std::uint32_t>(pos >> 59) & 3u});
    if (const char *tr = g_env_cp_trace) {
        if (ps2::frame_count() == std::strtoull(tr, nullptr, 10))
            std::fprintf(stderr, "[cp f%llu] src tbp %u tbw %u psm %02X (%u,%u) -> dst dbp %u dbw %u psm %02X (%u,%u) %ux%u dir %u\n",
                         (unsigned long long)ps2::frame_count(),
                         static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                         static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu,
                         static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                         static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu,
                         w, h, static_cast<std::uint32_t>(pos >> 59) & 3u);
    }
    dispatch_linear(kCopyRead, w * h * g_scale * g_scale, read);
    dispatch_linear(kCopyWrite, w * h * g_scale * g_scale, write);
}

void load_clut(std::uint64_t tex0, std::uint64_t texclut) {
    if (gsdx_ipc::active()) return;
    flush_image();
    if (g_clut_loads + 2 >= kClutSlots) {
        emit_all();
        submit();
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = (static_cast<std::uint32_t>(tex0 >> 51) & 0xFu) == 0 ? PSMCT32 : static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t next = (g_clut_slot + 1) % kClutSlots;
    std::uint32_t tc = static_cast<std::uint32_t>(texclut);
    // Diagnostic: the game's TEXCLUT (CBW/COU/COV) is read from GS reg 0x1C.
    // If forcing it to zero fixes a wrong palette, the register write is being
    // misparsed.
    if (std::getenv("PS2_TEXCLUT_ZERO")) tc = 0;
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu, csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t cbw = tc & 0x3Fu, cou = (tc >> 6) & 0x3Fu, cov = (tc >> 12) & 0x3FFu;
    PreOp op;
    op.clut = true;
    const std::uint32_t rec[10] = {g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, (psm == PSMT8 || psm == PSMT8H) ? 1u : 0u, cbw, cou, cov};
    std::memcpy(op.rec, rec, sizeof rec);
    op.range = csm ? region(cbp, cbw, cpsm, static_cast<int>(cou * 16), static_cast<int>(cov), static_cast<int>(cou * 16 + 255), static_cast<int>(cov))
                   : region(cbp, 1, cpsm, 0, 0, 15, 15);
    if (trace_hit(op.range.lo, op.range.hi))
        std::fprintf(stderr, "[trace clut] f%llu cbp %u cpsm %u csa %u cou %u cov %u slot %u\n",
                     (unsigned long long)ps2::frame_count(), cbp, cpsm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, cou, cov, g_clut_slot);
    queue_pre(op);
    g_clut_slot = next;
    ++g_clut_loads;
    // PS2_CLUT_SYNC diagnostic: execute the palette copy before any draw that
    // could reference this slot. If the black triangles disappear with this
    // on, the artifact is a CLUT load racing the draw.
    if (std::getenv("PS2_CLUT_SYNC")) { emit_all(); submit(); }
}

void texflush() { ++g_texflushes; }

void flush() {
    if (g_mode == Mode::off) return;
    flush_all();
    submit();
}

void wait_idle() {
    flush_all();
    submit();
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
}

struct PendingDownload {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint8_t *memory = nullptr;
    std::uint32_t offset = 0, bytes = 0, serial = 0;
    bool busy = false, ready = false;
} g_pending;

void collect_download() {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    if (!g_pending.busy || !g_pending.ready) return;
    const void *mapped = wgpuBufferGetConstMappedRange(g_pending.buffer, 0, g_pending.bytes);
    if (mapped) std::memcpy(g_pending.memory + g_pending.offset, mapped, g_pending.bytes);
    wgpuBufferUnmap(g_pending.buffer);
    g_pending.busy = g_pending.ready = false;
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial) {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    collect_download();
    if (g_pending.busy) return false;
    if (g_pending.capacity < bytes) {
        if (g_pending.buffer) wgpuBufferRelease(g_pending.buffer);
        g_pending.capacity = bytes;
        g_pending.buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    flush_all();
    if (g_scale != 1) dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_scale == 1 ? g_vram : g_scratch, offset, g_pending.buffer, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_pending.memory = memory;
    g_pending.offset = offset;
    g_pending.bytes = bytes;
    g_pending.serial = serial;
    g_pending.busy = true;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
        if (status == WGPUMapAsyncStatus_Success) g_pending.ready = true;
        else g_pending.busy = false;
    };
    wgpuBufferMapAsync(g_pending.buffer, WGPUMapMode_Read, 0, bytes, cb);
    return true;
}

bool finish_download(std::uint32_t serial) {
    std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
    if (!g_pending.busy || g_pending.serial != serial) return false;
    while (g_pending.busy && !g_pending.ready) pump();
    const bool done = g_pending.ready;
    collect_download();
    return done;
}

void download(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes) {
    flush_all();
    if (g_scale == 1) {
        submit();
        read_back(g_vram, bytes, memory + offset, offset);
        return;
    }
    dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    read_back(g_scratch, bytes, memory + offset, offset);
}

void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut) {
    std::lock_guard<std::recursive_mutex> drain_lock(g_drain_mtx);
    flush_all();
    submit();
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    clut.resize(kClutEntries);
    read_back(g_clut, kClutEntries * 4, clut.data(), static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4);
}

void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut) {
    std::lock_guard<std::recursive_mutex> drain_lock(g_drain_mtx);
    wait_idle();
    const std::size_t words = kMemorySize / 4;
    const std::uint32_t from = scale * scale, to = g_scale * g_scale;
    std::fill(std::begin(g_rendered), std::end(g_rendered), from == to && to > 1);
    std::fill(std::begin(g_page_writer), std::end(g_page_writer), static_cast<std::int64_t>(-3));
    if (from == to && vram.size() == words * to) {
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, vram.data(), vram.size() * 4);
    } else {
        std::vector<std::uint32_t> layers(words * to);
        for (std::size_t w = 0; w < words; ++w)
            for (std::uint32_t k = 0; k < to; ++k) layers[w * to + k] = vram[w * from];
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, layers.data(), layers.size() * 4);
    }
    if (std::getenv("PS2_CLUT_DEBUG")) {
        // Diagnostic: paint every CLUT slot magenta, then restore the saved
        // slot. Any pixel that turns magenta is sampling a slot that was never
        // loaded in this session (state load loses the CLUT slot cache).
        std::vector<std::uint32_t> fill(static_cast<std::size_t>(kClutSlots) * kClutEntries, 0xFFFF00FFu);
        wgpuQueueWriteBuffer(g_queue, g_clut, 0, fill.data(), fill.size() * 4);
    }
    if (clut.size() >= kClutEntries) wgpuQueueWriteBuffer(g_queue, g_clut, static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4, clut.data(), kClutEntries * 4);
    wait_idle();
}

void rebuild_blit_group();

std::uint32_t preferred_scale(std::uint32_t width) { return auto_scale(width); }
std::uint32_t preferred_scale_for_size(std::uint32_t width, std::uint32_t height) {
    return auto_scale(width, height);
}

bool set_scale(std::uint32_t new_scale) {
    new_scale = std::clamp<std::uint32_t>(new_scale, 1u, 8u);
    // The backend owns the internal resolution; the software buffers stay at
    // native even if the menu/store code asks for a larger scale.
    if (gsdx_ipc::active()) new_scale = 1;
    if (!g_device || new_scale == g_scale) return new_scale == g_scale;
    // Rewrites g_vram/g_scratch/g_readback and the pipelines: the GS drain must
    // not be using them (a resolution change from the menu used to race with it).
    std::lock_guard<std::recursive_mutex> drain_lock(g_drain_mtx);

    // Preserve the GS VRAM (textures/framebuffer) across the layout change. The
    // save-state path already knows how to convert between scales.
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t old_scale = g_scale;
    read_state(vram, old_scale, clut);
    wait_idle();

    g_scale = new_scale;
    g_copy_words = (1u << 20) * g_scale * g_scale;
    g_tiles_per_row = (2048 * static_cast<int>(g_scale) + 15) / 16;
    g_tile_count.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_tile_fill.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_field_words = (1u << 19) * g_scale * g_scale;

    if (g_vram) wgpuBufferRelease(g_vram);
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale,
                         WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    if (g_scratch) wgpuBufferRelease(g_scratch);
    g_scratch = make_buffer(scratch_bytes(), WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    if (g_readback) wgpuBufferRelease(g_readback);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4,
                             WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);

    if (!create_gs_pipelines()) return false;
    rebuild_group();
    rebuild_blit_group();

    std::fill(std::begin(g_rendered), std::end(g_rendered), false);
    std::fill(std::begin(g_page_writer), std::end(g_page_writer), static_cast<std::int64_t>(-1));
    g_decoded_used = 0;
    g_field = 0;
    g_have_previous = false;
    g_last_width = g_last_height = 0;
    g_present_vw = g_present_vh = 0.0f;

    write_state(vram, old_scale, clut);
    wait_idle();
    if (g_env_gs_debug)
        std::fprintf(stderr, "[gpu] scale %u -> %u (internal %ux%u)\n", old_scale, g_scale,
                     g_scale * 512u, g_scale * 512u);
    return true;
}

std::uint32_t scale() { return g_scale; }

std::uint32_t internal_width() { return g_last_src_w ? g_last_src_w * g_scale : 512u * g_scale; }
std::uint32_t internal_height() { return g_last_src_h ? g_last_src_h * g_scale : 512u * g_scale; }

std::uint32_t present_width() {
    return g_present_vw > 0.0f ? static_cast<std::uint32_t>(g_present_vw) : g_surface_width;
}

std::uint32_t present_height() {
    return g_present_vh > 0.0f ? static_cast<std::uint32_t>(g_present_vh) : g_surface_height;
}

void set_texture_grid(bool sub) {
    const std::uint32_t next = sub ? 1u : 0u;
    if (next == g_tex_grid) return;
    g_tex_grid = next;
    std::fprintf(stderr, "[gs] texture sampling: %s\n", sub ? "sub (supersampled grid)" : "native (bilinear)");
}

void refresh_hud_scale() { g_hud_xscale_cache = -1.0f; }

void stats() {
    if (g_mode == Mode::off) return;
    if (g_batch_stats)
        std::fprintf(stderr, "[batch] flushes %llu prims %llu avg %.2f | spans %.1f ms plan %.1f ms fill %.1f ms snapshot %.1f ms\n",
                     (unsigned long long)g_flush_calls, (unsigned long long)g_flush_prims,
                     g_flush_calls ? static_cast<double>(g_flush_prims) / static_cast<double>(g_flush_calls) : 0.0,
                     g_batch_t_spans * 1000.0, g_batch_t_plan * 1000.0,
                     g_batch_t_fill * 1000.0, g_batch_t_snap * 1000.0);
    if (g_hw_prefix_on)
        std::fprintf(stderr, "[hwcrit] potential(nofb+tri+tex+noblend) %llu decoded %llu\n",
                     (unsigned long long)g_hw_c_pot, (unsigned long long)g_hw_c_pot_dec);
        std::fprintf(stderr, "[hwcrit] nofb %llu tri %llu tex %llu noblend %llu decoded %llu (of %llu batches)\n",
                     (unsigned long long)g_hw_c_nofb, (unsigned long long)g_hw_c_tri,
                     (unsigned long long)g_hw_c_tex, (unsigned long long)g_hw_c_blend,
                     (unsigned long long)g_hw_c_dec, (unsigned long long)g_st_batches);
        std::fprintf(stderr, "[hwprefix] prefix %llu batches %llu tiles | eligible %llu batches %llu prims %llu tiles (%.1f%% tiles) in %llu runs | total %llu/%llu/%llu\n",
                     (unsigned long long)g_prefix_batches, (unsigned long long)g_prefix_tiles,
                     (unsigned long long)g_hw_elig_batches, (unsigned long long)g_hw_elig_prims,
                     (unsigned long long)g_hw_elig_tiles,
                     g_st_tiles ? 100.0 * static_cast<double>(g_hw_elig_tiles) / static_cast<double>(g_st_tiles) : 0.0,
                     (unsigned long long)g_hw_runs, (unsigned long long)g_st_batches,
                     (unsigned long long)g_flush_prims, (unsigned long long)g_st_tiles);
    if (g_cls_on)
        std::fprintf(stderr, "[drawclass] draws %llu | batches %llu prims %llu textured %llu paletted %llu feedback %llu\n",
                     (unsigned long long)g_cls_draws, (unsigned long long)g_cls_batches,
                     (unsigned long long)g_flush_prims, (unsigned long long)g_cls_textured,
                     (unsigned long long)g_cls_paletted, (unsigned long long)g_cls_feedback_batches);
    std::fprintf(stderr, "[gpu] raster: %llu batches, %llu tiles (%.1f/batch), %llu list entries (%.1f/tile), %llu prim-lane iterations\n",
                 (unsigned long long)g_st_batches, (unsigned long long)g_st_tiles,
                 g_st_batches ? static_cast<double>(g_st_tiles) / static_cast<double>(g_st_batches) : 0.0,
                 (unsigned long long)g_st_total,
                 g_st_tiles ? static_cast<double>(g_st_total) / static_cast<double>(g_st_tiles) : 0.0,
                 (unsigned long long)(g_st_total * 64ull));
    std::fprintf(stderr, "[gpu] timestamps %d measured %llu passes %llu ns %llu -> avg pass %.3f ms, %.2f ms/frame\n",
                 g_timestamps ? 1 : 0, (unsigned long long)g_measured, (unsigned long long)g_total_passes,
                 (unsigned long long)g_measured_ns,
                 g_measured ? static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) / 1e6 : 0.0,
                 g_submits ? static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) * static_cast<double>(g_total_passes) / 1e6 / static_cast<double>(g_submits) : 0.0);
    for (int i = 0; i < kPipelines; ++i) std::fprintf(stderr, " %s %llu", kEntryPoints[i], static_cast<unsigned long long>(g_dispatches[i]));
    std::fprintf(stderr, "\n");
}

void configure_surface() {
    std::lock_guard<std::recursive_mutex> surface_lock(g_surface_mtx);
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = g_device;
    config.format = g_surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = std::max(g_surface_width, 1u);
    config.height = std::max(g_surface_height, 1u);
    config.presentMode = g_present_mode;
    config.alphaMode = WGPUCompositeAlphaMode_Auto;
    wgpuSurfaceConfigure(g_surface, &config);
}

void rebuild_blit_group() {
    if (!g_blit_layout || !g_blit_params || !g_menu_view) return;
    if (g_blit_group) wgpuBindGroupRelease(g_blit_group);
    WGPUBindGroupEntry be[4] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
                                WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 0;
    be[0].buffer = g_scratch;
    be[0].size = WGPU_WHOLE_SIZE;
    be[1].binding = 1;
    be[1].buffer = g_blit_params;
    be[1].size = 32;
    be[2].binding = 2;
    be[2].textureView = g_menu_view;
    be[3].binding = 3;
    be[3].sampler = g_menu_sampler;
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = g_blit_layout;
    bd.entryCount = 4;
    bd.entries = be;
    g_blit_group = wgpuDeviceCreateBindGroup(g_device, &bd);
}

void create_menu_texture(std::uint32_t w, std::uint32_t h) {
    if (g_menu_view) { wgpuTextureViewRelease(g_menu_view); g_menu_view = nullptr; }
    if (g_menu_tex) { wgpuTextureRelease(g_menu_tex); g_menu_tex = nullptr; }
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    td.dimension = WGPUTextureDimension_2D;
    td.size = WGPUExtent3D{std::max(w, 1u), std::max(h, 1u), 1};
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    g_menu_tex = wgpuDeviceCreateTexture(g_device, &td);
    g_menu_view = g_menu_tex ? wgpuTextureCreateView(g_menu_tex, nullptr) : nullptr;
    g_menu_w = std::max(w, 1u);
    g_menu_h = std::max(h, 1u);
    g_overlay_kind = 0;
    g_overlay_key = 0;
    rebuild_blit_group();
}

// Fixed-size render target for the heavy blit. It is then scaled to the
// window by the cheap fs_up pass so a maximized 4K window does not run FXAA
// and the 8-tap source filter at 4K.
void ensure_present_texture(std::uint32_t w, std::uint32_t h) {
    w = std::max(w, 1u);
    h = std::max(h, 1u);
    if (g_present_tex && g_present_tex_w == w && g_present_tex_h == h && g_up_group) return;
    if (g_up_group) { wgpuBindGroupRelease(g_up_group); g_up_group = nullptr; }
    if (g_present_tex_view) { wgpuTextureViewRelease(g_present_tex_view); g_present_tex_view = nullptr; }
    if (g_present_tex) { wgpuTextureRelease(g_present_tex); g_present_tex = nullptr; }
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding |
               WGPUTextureUsage_CopySrc;
    td.dimension = WGPUTextureDimension_2D;
    td.size = WGPUExtent3D{w, h, 1};
    td.format = g_surface_format;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    g_present_tex = wgpuDeviceCreateTexture(g_device, &td);
    g_present_tex_view = g_present_tex ? wgpuTextureCreateView(g_present_tex, nullptr) : nullptr;
    g_present_tex_w = w;
    g_present_tex_h = h;
    if (!g_present_tex_view || !g_up_layout || !g_menu_sampler) return;
    WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 4;
    be[0].textureView = g_present_tex_view;
    be[1].binding = 5;
    be[1].sampler = g_menu_sampler;
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = g_up_layout;
    bd.entryCount = 2;
    bd.entries = be;
    g_up_group = wgpuDeviceCreateBindGroup(g_device, &bd);
}

void ensure_ext_texture(std::uint32_t w, std::uint32_t h) {
    w = std::max(w, 1u);
    h = std::max(h, 1u);
    if (!g_ext_tex || g_ext_tex_w != w || g_ext_tex_h != h || !g_ext_tex_view) {
        if (g_ext_group) { wgpuBindGroupRelease(g_ext_group); g_ext_group = nullptr; }
        if (g_ext_tex_view) { wgpuTextureViewRelease(g_ext_tex_view); g_ext_tex_view = nullptr; }
        if (g_ext_tex) { wgpuTextureRelease(g_ext_tex); g_ext_tex = nullptr; }
        g_last_ext_tex = false;
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        td.dimension = WGPUTextureDimension_2D;
        td.size = WGPUExtent3D{w, h, 1};
        td.format = WGPUTextureFormat_RGBA8Unorm;
        td.mipLevelCount = 1;
        td.sampleCount = 1;
        g_ext_tex = wgpuDeviceCreateTexture(g_device, &td);
        g_ext_tex_view = g_ext_tex ? wgpuTextureCreateView(g_ext_tex, nullptr) : nullptr;
        g_ext_tex_w = w;
        g_ext_tex_h = h;
    }
    if (!g_ext_group && g_ext_tex_view && g_ext_layout && g_menu_sampler) {
        WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
        be[0].binding = 0;
        be[0].textureView = g_ext_tex_view;
        be[1].binding = 1;
        be[1].sampler = g_menu_sampler;
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = g_ext_layout;
        bd.entryCount = 2;
        bd.entries = be;
        g_ext_group = wgpuDeviceCreateBindGroup(g_device, &bd);
    }
}

// The overlay is generated at the presentation viewport aspect, capped at
// 2560x1440 so a 4K menu costs at most a 1440p upload. The UI canvas itself
// keeps a 16:9 design and is letterboxed, so text never stretches.
bool update_overlay() {
    auto &m = menu::menu();
    const bool open = m.is_open();
    // Master Mode has no on-screen button/hint; its menu opens only with
    // Select+Start. The Mode Select hint is kept.
    const bool hint = !open && ps2::mode_select_active();
    const int kind = open ? 1 : hint ? 2 : 0;
    if (kind == 0) {
        g_overlay_kind = 0;
        return false;
    }
    // Fixed 1920x1080 canvas. The shader fits it into the viewport, so the
    // CPU never has to rescale the overlay (that pass was ~20 ms at 720p).
    const std::uint32_t tw = 1920, th = 1080;
    if (tw != g_menu_w || th != g_menu_h) {
        create_menu_texture(tw, th);
    }
    const std::uint64_t key = open ? m.revision() : 1u;
    if (kind != g_overlay_kind || key != g_overlay_key) {
        const auto render_start = std::chrono::steady_clock::now();
        if (open) menu::render_overlay(g_menu_pixels, static_cast<int>(tw), static_cast<int>(th));
        else menu::render_hint(g_menu_pixels, static_cast<int>(tw), static_cast<int>(th), ps2::mode_select_active());
        const auto render_end = std::chrono::steady_clock::now();
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = g_menu_tex;
        dst.mipLevel = 0;
        dst.origin = WGPUOrigin3D{0, 0, 0};
        dst.aspect = WGPUTextureAspect_All;
        WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        layout.offset = 0;
        layout.bytesPerRow = tw * 4u;
        layout.rowsPerImage = th;
        WGPUExtent3D extent{tw, th, 1};
        wgpuQueueWriteTexture(g_queue, &dst, g_menu_pixels.data(),
                              static_cast<std::size_t>(tw) * th * 4u, &layout, &extent);
        const auto upload_end = std::chrono::steady_clock::now();
        if (std::getenv("PS2_MENU_STATS")) {
            const double render_ms = std::chrono::duration<double, std::milli>(render_end - render_start).count();
            const double upload_ms = std::chrono::duration<double, std::milli>(upload_end - render_end).count();
            std::fprintf(stderr, "[menu] %s %ux%u render %.2f ms upload %.2f ms\n",
                         open ? "menu" : "hint", tw, th, render_ms, upload_ms);
        }
        g_overlay_kind = kind;
        g_overlay_key = key;
    }
    return true;
}

// Read by the GS thread when it prepares a frame: only the cached state, so the
// menu object is touched by one thread (the main thread) exclusively.
bool overlay_visible() { return g_overlay_kind != 0; }
bool overlay_menu_open() { return g_overlay_kind == 1; }

void set_vsync(bool on) {
    g_options.vsync = on;
    if (!g_surface) return;
    WGPUPresentMode mode = WGPUPresentMode_Fifo;
    if (!on) {
        if (g_caps_mailbox) mode = WGPUPresentMode_Mailbox;
        else if (g_caps_immediate) mode = WGPUPresentMode_Immediate;
    }
    if (mode == g_present_mode) return;
    g_present_mode = mode;
    configure_surface();
}

bool attach_surface(const SurfaceTarget &target) {
    if (g_mode != Mode::primary || !g_device) return false;
    std::lock_guard<std::recursive_mutex> surface_lock(g_surface_mtx);
    if (g_surface) detach_surface();
    WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef __EMSCRIPTEN__
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = view(target.selector ? target.selector : "#canvas");
    sd.nextInChain = &canvas.chain;
#else
#if defined(_WIN32)
    WGPUSurfaceSourceWindowsHWND hwnd = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
    if (target.kind != SurfaceTarget::Windows) return false;
    hwnd.hinstance = target.display;
    hwnd.hwnd = reinterpret_cast<void *>(static_cast<std::uintptr_t>(target.window));
    sd.nextInChain = &hwnd.chain;
#elif defined(__ANDROID__)
    WGPUSurfaceSourceAndroidNativeWindow android = WGPU_SURFACE_SOURCE_ANDROID_NATIVE_WINDOW_INIT;
    if (target.kind != SurfaceTarget::Android) return false;
    android.window = target.surface;
    sd.nextInChain = &android.chain;
#else
    WGPUSurfaceSourceXlibWindow xlib = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    WGPUSurfaceSourceWaylandSurface wayland = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    if (target.kind == SurfaceTarget::X11) {
        xlib.display = target.display;
        xlib.window = target.window;
        sd.nextInChain = &xlib.chain;
    } else if (target.kind == SurfaceTarget::Wayland) {
        wayland.display = target.display;
        wayland.surface = target.surface;
        sd.nextInChain = &wayland.chain;
    } else {
        return false;
    }
#endif
#endif
    g_surface = wgpuInstanceCreateSurface(g_instance, &sd);
    if (!g_surface) return false;
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g_surface, g_adapter, &caps) != WGPUStatus_Success || !caps.formatCount) {
        wgpuSurfaceRelease(g_surface);
        g_surface = nullptr;
        return false;
    }
    g_surface_format = caps.formats[0];
    for (std::size_t i = 0; i < caps.formatCount; ++i)
        if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            g_surface_format = caps.formats[i];
            break;
        }
    g_caps_fifo = false;
    g_caps_immediate = false;
    g_caps_mailbox = false;
    for (std::size_t i = 0; i < caps.presentModeCount; ++i) {
        if (caps.presentModes[i] == WGPUPresentMode_Fifo) g_caps_fifo = true;
        if (caps.presentModes[i] == WGPUPresentMode_Immediate) g_caps_immediate = true;
        if (caps.presentModes[i] == WGPUPresentMode_Mailbox) g_caps_mailbox = true;
    }
    if (!g_caps_fifo) g_caps_fifo = true;  // Fifo is mandatory in WebGPU
    g_present_mode = WGPUPresentMode_Fifo;
#ifdef __ANDROID__
    // Android's FIFO swapchain blocks on the compositor's frame pacing and
    // throttled the whole emulation (a 60 Hz display left the menu at 8-10
    // fps because each vkQueuePresentKHR waited ~100 ms). Mailbox is exposed
    // by Adreno/Mali and never stalls the game thread; the compositor still
    // shows one complete frame per vsync.
    if (g_caps_mailbox) g_present_mode = WGPUPresentMode_Mailbox;
    else if (g_caps_immediate) g_present_mode = WGPUPresentMode_Immediate;
#else
    if (!g_options.vsync) {
        if (g_caps_mailbox) g_present_mode = WGPUPresentMode_Mailbox;
        else if (g_caps_immediate) g_present_mode = WGPUPresentMode_Immediate;
    }
#endif
    // PS2_PRESENT_MODE=immediate|mailbox|fifo: diagnose the surface present
    // path (which modes the compositor throttles). Android's WSI often only
    // reports FIFO even though the driver accepts immediate/mailbox.
    std::fprintf(stderr, "[gpu] surface present modes: fifo=%d mailbox=%d immediate=%d\n",
                 g_caps_fifo ? 1 : 0, g_caps_mailbox ? 1 : 0, g_caps_immediate ? 1 : 0);
    if (const char *pm = std::getenv("PS2_PRESENT_MODE")) {
        if (!std::strcmp(pm, "immediate")) g_present_mode = WGPUPresentMode_Immediate;
        else if (!std::strcmp(pm, "mailbox")) g_present_mode = WGPUPresentMode_Mailbox;
        else if (!std::strcmp(pm, "fifo")) g_present_mode = WGPUPresentMode_Fifo;
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    g_surface_width = target.width;
    g_surface_height = target.height;
    configure_surface();

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kBlitShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    WGPUBindGroupLayoutEntry le[4] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
                                      WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 0;
    le[0].visibility = WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    le[1].binding = 1;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_Uniform;
    le[2].binding = 2;
    le[2].visibility = WGPUShaderStage_Fragment;
    le[2].texture.sampleType = WGPUTextureSampleType_Float;
    le[2].texture.viewDimension = WGPUTextureViewDimension_2D;
    le[3].binding = 3;
    le[3].visibility = WGPUShaderStage_Fragment;
    le[3].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 4;
    ld.entries = le;
    WGPUBindGroupLayout layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &layout;
    WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = g_surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view("fs");
    fragment.targetCount = 1;
    fragment.targets = &color;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = pipeline_layout;
    rd.vertex.module = module;
    rd.vertex.entryPoint = view("vs");
    rd.fragment = &fragment;
    g_blit = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    // Cheap upscale pipeline: samples the fixed-size blit texture, no FXAA
    // and no multi-tap source filtering.
    WGPUBindGroupLayoutEntry ue[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
                                      WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    ue[0].binding = 4;
    ue[0].visibility = WGPUShaderStage_Fragment;
    ue[0].texture.sampleType = WGPUTextureSampleType_Float;
    ue[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    ue[1].binding = 5;
    ue[1].visibility = WGPUShaderStage_Fragment;
    ue[1].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor uld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    uld.entryCount = 2;
    uld.entries = ue;
    g_up_layout = wgpuDeviceCreateBindGroupLayout(g_device, &uld);
    WGPUPipelineLayoutDescriptor upl = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    upl.bindGroupLayoutCount = 1;
    upl.bindGroupLayouts = &g_up_layout;
    WGPUPipelineLayout up_layout = wgpuDeviceCreatePipelineLayout(g_device, &upl);
    WGPUColorTargetState ucolor = WGPU_COLOR_TARGET_STATE_INIT;
    ucolor.format = g_surface_format;
    WGPUFragmentState ufrag = WGPU_FRAGMENT_STATE_INIT;
    ufrag.module = module;
    ufrag.entryPoint = view("fs_up");
    ufrag.targetCount = 1;
    ufrag.targets = &ucolor;
    WGPURenderPipelineDescriptor urd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    urd.layout = up_layout;
    urd.vertex.module = module;
    urd.vertex.entryPoint = view("vs");
    urd.fragment = &ufrag;
    g_up_pipeline = wgpuDeviceCreateRenderPipeline(g_device, &urd);
    wgpuPipelineLayoutRelease(up_layout);
    wgpuShaderModuleRelease(module);
    wgpuPipelineLayoutRelease(pipeline_layout);
    g_blit_params = make_buffer(32, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    WGPUSamplerDescriptor smd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    smd.addressModeU = WGPUAddressMode_ClampToEdge;
    smd.addressModeV = WGPUAddressMode_ClampToEdge;
    smd.addressModeW = WGPUAddressMode_ClampToEdge;
    smd.magFilter = WGPUFilterMode_Linear;
    smd.minFilter = WGPUFilterMode_Linear;
    smd.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    smd.maxAnisotropy = 1;
    g_menu_sampler = wgpuDeviceCreateSampler(g_device, &smd);
    // Fast ext (GSdx) presentation pipeline: hardware bilinear sample from an
    // RGBA8 texture uploaded with writeTexture. The heavy blit shader above
    // does four storage-buffer reads per pixel and is costly at 3x + aniso on
    // a thermally capped GPU.
    {
        WGPUShaderSourceWGSL esrc = WGPU_SHADER_SOURCE_WGSL_INIT;
        esrc.code = view(kExtBlitShader);
        WGPUShaderModuleDescriptor emd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        emd.nextInChain = &esrc.chain;
        WGPUShaderModule emodule = wgpuDeviceCreateShaderModule(g_device, &emd);
        WGPUBindGroupLayoutEntry xe[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
        xe[0].binding = 0;
        xe[0].visibility = WGPUShaderStage_Fragment;
        xe[0].texture.sampleType = WGPUTextureSampleType_Float;
        xe[0].texture.viewDimension = WGPUTextureViewDimension_2D;
        xe[1].binding = 1;
        xe[1].visibility = WGPUShaderStage_Fragment;
        xe[1].sampler.type = WGPUSamplerBindingType_Filtering;
        WGPUBindGroupLayoutDescriptor xld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        xld.entryCount = 2;
        xld.entries = xe;
        g_ext_layout = wgpuDeviceCreateBindGroupLayout(g_device, &xld);
        WGPUPipelineLayoutDescriptor xpld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        xpld.bindGroupLayoutCount = 1;
        xpld.bindGroupLayouts = &g_ext_layout;
        WGPUPipelineLayout xlayout = wgpuDeviceCreatePipelineLayout(g_device, &xpld);
        WGPUColorTargetState xcolor = WGPU_COLOR_TARGET_STATE_INIT;
        xcolor.format = g_surface_format;
        WGPUFragmentState xfrag = WGPU_FRAGMENT_STATE_INIT;
        xfrag.module = emodule;
        xfrag.entryPoint = view("fs_ext");
        xfrag.targetCount = 1;
        xfrag.targets = &xcolor;
        WGPURenderPipelineDescriptor xrd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        xrd.layout = xlayout;
        xrd.vertex.module = emodule;
        xrd.vertex.entryPoint = view("vs");
        xrd.fragment = &xfrag;
        g_ext_pipeline = wgpuDeviceCreateRenderPipeline(g_device, &xrd);
        if (g_ext_group) { wgpuBindGroupRelease(g_ext_group); g_ext_group = nullptr; }
        wgpuPipelineLayoutRelease(xlayout);
        wgpuShaderModuleRelease(emodule);
    }
    // The layout must outlive the pipeline: the overlay texture is recreated
    // when the window resizes, which means rebuilding the bind group.
    g_blit_layout = layout;
    create_menu_texture(1, 1);
    std::fprintf(stderr, "[gpu] present mode %s (vsync %s)\n",
                 g_present_mode == WGPUPresentMode_Fifo ? "fifo" :
                 g_present_mode == WGPUPresentMode_Mailbox ? "mailbox" : "immediate",
                 g_options.vsync ? "on" : "off");
    init_present_mode();
    return g_blit != nullptr;
}

void resize_surface(std::uint32_t width, std::uint32_t height) {
    std::lock_guard<std::recursive_mutex> surface_lock(g_surface_mtx);
    if (!g_surface || (width == g_surface_width && height == g_surface_height)) return;
    g_surface_width = width;
    g_surface_height = height;
    configure_surface();
}

std::uint32_t surface_width() { return g_surface_width; }
std::uint32_t surface_height() { return g_surface_height; }

bool has_surface() { return g_surface != nullptr; }

// Android: release the swapchain when the activity goes to the background.
// The SurfaceView's ANativeWindow is destroyed on pause; presenting to it
// afterwards made Adreno lose the Vulkan device ("Parent device is lost").
// attach_surface() builds a fresh surface when the activity returns.
void detach_surface() {
    std::lock_guard<std::recursive_mutex> surface_lock(g_surface_mtx);
    if (!g_surface) return;
    wgpuSurfaceUnconfigure(g_surface);
    wgpuSurfaceRelease(g_surface);
    g_surface = nullptr;
}

// Vertical averaging at presentation, in fractions of a native line. The
// framebuffer holds two half-line-interleaved fields; leaving this at 0 makes
// every element the game draws per field appear twice, half a line apart.
static std::uint32_t vert_blur() {
    static const std::uint32_t v = [] {
        const char *e = std::getenv("PS2_PRESENT_VBLUR");
        const double d = e ? std::atof(e) : 0.0;
        return static_cast<std::uint32_t>(std::clamp(d, 0.0, 1.0) * 256.0 + 0.5);
    }();
    return v;
}

// Target presentation aspect. PS2_PRESENT_AR accepts the named ratios, a
// "W:H" pair (e.g. 2560:1080) or a plain float (1.891); without it the old
// --widescreen / 4:3 defaults apply.
static float present_aspect() {
    float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    if (const char *ar = std::getenv("PS2_PRESENT_AR")) {
        if (std::strcmp(ar, "Auto") == 0) {
            const char *dev = std::getenv("PS2_DEVICE_AR");
            const float v = dev ? static_cast<float>(std::atof(dev)) : 0.0f;
            return v > 0.5f && v < 4.0f ? v : 16.0f / 9.0f;
        }
        if (std::strcmp(ar, "4:3") == 0) aspect = 4.0f / 3.0f;
        else if (std::strcmp(ar, "16:9") == 0) aspect = 16.0f / 9.0f;
        else if (std::strcmp(ar, "21:9") == 0) aspect = 21.0f / 9.0f;
        else if (std::strcmp(ar, "32:9") == 0) aspect = 32.0f / 9.0f;
        else if (std::strcmp(ar, "fit") == 0) return 1.0f;
        else {
            float a = 0.0f, b = 0.0f;
            if (std::sscanf(ar, "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f) aspect = a / b;
            else {
                const float v = std::atof(ar);
                if (v > 0.5f && v < 8.0f) aspect = v;
            }
        }
    }
    return aspect;
}

namespace {
std::string g_screenshot_request;
const char *g_vram_dump_spec = std::getenv("PS2_DUMP_VRAM_ADDR");
const unsigned long long g_vram_dump_at = [] {
    const char *e = std::getenv("PS2_DUMP_VRAM_AT");
    return e ? std::strtoull(e, nullptr, 10) : 0ull;
}();
bool g_vram_dump_done = false;
}

static void dump_vram_range(const char *spec);
void request_screenshot(const std::string &path) { g_screenshot_request = path; }
void request_vram_dump(const char *spec) { dump_vram_range(spec); }
static void maybe_dump_vram() {
    if (!g_vram_dump_spec || g_vram_dump_done) return;
    if (ps2::frame_count() < g_vram_dump_at) return;
    g_vram_dump_done = true;
    dump_vram_range(g_vram_dump_spec);
}
std::string take_screenshot() {
    std::string out;
    out.swap(g_screenshot_request);
    return out;
}
void set_shadow_fade(bool on) { g_shadow_fade = on; }
void set_outline_alpha(std::uint32_t cap) { g_outline_alpha_cap = cap; }

// PS2_DUMP_VRAM_ADDR=<word>,<words>: dump a raw VRAM range to a .bin file.
// Diagnostic to compare a CLUT/texture page between the recomp and a GS dump.
static void dump_vram_range(const char *spec) {
    unsigned long long at = 0, words = 0;
    if (std::sscanf(spec, "%llu,%llu", &at, &words) != 2 || !words) return;
    words = std::min<unsigned long long>(words, 1u << 20);
    // VRAM holds SCALE*SCALE sub-texels per native word; dump one (k=0) per
    // native word so the values are comparable across different scales.
    const unsigned long long mul = static_cast<unsigned long long>(g_scale) * g_scale;
    std::vector<std::uint32_t> raw(words * mul);
    read_back(g_vram, raw.size() * 4, raw.data(), at * mul * 4);
    std::vector<std::uint32_t> buf(words);
    for (unsigned long long i = 0; i < words; ++i) buf[i] = raw[i * mul];
    char path[256];
    std::snprintf(path, sizeof path, "evidencias/ETAPA_F/vram_%llu_%llu.bin", at, words);
    if (std::FILE *f = std::fopen(path, "wb")) { std::fwrite(buf.data(), 4, words, f); std::fclose(f);
        std::fprintf(stderr, "[gs] vram dump %s (%llu words)\n", path, words); }
}

void set_alpha_test(unsigned mode) { g_alpha_test = mode; }

// Acquire a swapchain image, blit into it and present. Safe to run on the
// presenter thread: the encode+submit is serialised with the render thread's
// submit through g_present_mtx, but the (possibly blocking) image acquire and
// the present itself are not.
static void surface_present_now(bool already_locked = false, bool ext_fast = false) {
    std::lock_guard<std::recursive_mutex> surface_lock(g_surface_mtx);
    if (!g_surface) return;
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    const auto acq_t0 = std::chrono::steady_clock::now();
    wgpuSurfaceGetCurrentTexture(g_surface, &st);
    g_present_acq_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acq_t0).count();
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        std::unique_lock<std::mutex> lock(g_present_mtx, std::defer_lock);
        if (!already_locked) lock.lock();
        submit();
        configure_surface();
        return;
    }
    WGPUTextureView target = wgpuTextureCreateView(st.texture, nullptr);
    const auto sub_t0 = std::chrono::steady_clock::now();
    if (already_locked) {
        if (g_gs_threaded) submit_blit_only(target, g_present_upscale);
        else submit(target, g_present_upscale, ext_fast);
    } else {
        std::lock_guard<std::mutex> lock(g_present_mtx);
        if (g_gs_threaded) submit_blit_only(target, g_present_upscale);
        else submit(target, g_present_upscale, ext_fast);
    }
    g_present_submit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sub_t0).count();
#ifndef __EMSCRIPTEN__
    const auto pres_t0 = std::chrono::steady_clock::now();
    wgpuSurfacePresent(g_surface);
    g_present_surf_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pres_t0).count();
#endif
    wgpuTextureViewRelease(target);
    wgpuTextureRelease(st.texture);
}

// PS2_PRESENT_THREAD=1: experimental. Off by default: the wait for a swapchain
// image (wgpuSurfaceGetCurrentTexture) is what serialises the GS drain with the
// compositor, and moving it to its own thread removes that stall (it took the
// frame from 23.4 to 16.4 ms here). It is opt-in because the Wayland/Vulkan
// swapchain is not safe to drive from two threads: testing it on some Vulkan drivers lost the
// device after a few frames.
static bool present_thread_enabled() {
#ifdef __EMSCRIPTEN__
    return false;
#elif defined(__ANDROID__)
    // Adreno loses the Vulkan device when one thread submits while another
    // thread acquires/presents the swapchain. On Android all wgpu work stays
    // on the render thread (PS2_PRESENT_THREAD=1 re-enables the experiment).
    if (const char *e = std::getenv("PS2_PRESENT_THREAD")) return e[0] != '0';
    return false;
#else
    return std::getenv("PS2_PRESENT_THREAD") != nullptr;
#endif
}

bool gs_threaded() { return g_gs_threaded; }

// Held by the GS drain and by the operations that rewrite VRAM/resources.
std::recursive_mutex &state_mutex() { return g_drain_mtx; }
// Serialises queue submits and maps (see g_gpu_mtx).
std::recursive_mutex &queue_mutex() { return g_gpu_mtx; }

// Main thread: wait up to timeout_ms for a prepared frame and present it.
// Returns true when a frame was presented. Requests coalesce: if the GS thread
// prepared several frames while we waited for an image, the newest one is
// presented and the older ones are simply dropped (they are already covered by
// the display texture).
bool present_surface_wait(int timeout_ms) {
    if (!g_gs_threaded || !g_surface) return false;
    std::unique_lock<std::mutex> lock(g_present_mtx);
    if (g_present_req == g_present_ack) {
        g_present_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                              [] { return g_present_req != g_present_ack || g_present_stop; });
        if (g_present_req == g_present_ack) return false;
    }
    const std::uint64_t serial = g_present_req;
    // PS2_PRESENT_SERIALIZE=1: keep the lock across the image acquire too, so
    // the GS thread cannot submit while the compositor holds us. Diagnostic for
    // the "two frames in flight" hazard.
    static const bool serialize = std::getenv("PS2_PRESENT_SERIALIZE") != nullptr;
    if (!serialize) lock.unlock();
    surface_present_now(serialize);
    if (!serialize) lock.lock();
    g_present_ack = serial;
    return true;
}

// Re-present the last prepared frame without waiting for a new one. Used by
// the fixed-cadence presenter: when the emulation is slower than the display,
// the spare slots repeat the previous frame so the present cadence stays at
// 60 Hz instead of juddering between 3 ms and 46 ms.
bool present_surface_repeat() {
    if (!g_gs_threaded || !g_surface) return false;
    std::lock_guard<std::mutex> lock(g_present_mtx);
    if (g_present_req == 0) return false;
    surface_present_now(true);
    return true;
}

std::uint64_t present_backlog() {
    return g_present_req > g_present_ack ? g_present_req - g_present_ack : 0;
}

// Decided once at init: PS2_GS_THREAD=0 restores the single-threaded path
// (GS drain + present on the render thread); PS2_PRESENT_THREAD=1 keeps the
// experimental all-in-one presenter thread.
static void init_present_mode() {
    g_present_async = present_thread_enabled();
    const char *gs = std::getenv("PS2_GS_THREAD");
    g_gs_threaded = !std::getenv("PS2_ONE_THREAD") && !(gs && !std::strcmp(gs, "0"));
#ifdef __ANDROID__
    // Single wgpu thread by default on Android (see present_thread_enabled).
    if (!gs && !g_present_async) g_gs_threaded = false;
#endif
#ifdef __EMSCRIPTEN__
    g_gs_threaded = false;
    g_present_async = false;
#endif
    if (g_present_async) g_gs_threaded = false;
    std::fprintf(stderr, "[gpu] present: %s\n",
                 g_present_async ? "presenter thread (experimental)" : g_gs_threaded ? "GS thread + main-thread surface" : "single thread");
}

static void start_present_thread() {
    if (g_present_thread.joinable() || !g_present_async) return;
    g_present_thread = std::thread([] {
        ps2::gs::queue::role() = ps2::gs::queue::Role::Render;
        for (;;) {
            std::unique_lock<std::mutex> lock(g_present_mtx);
            g_present_cv.wait(lock, [] { return g_present_stop || g_present_req != g_present_ack; });
            if (g_present_stop) return;
            const std::uint64_t serial = g_present_req;
            lock.unlock();
            surface_present_now();
            lock.lock();
            g_present_ack = serial;
        }
    });
}

static bool ensure_hw_pipeline() {
    if (g_hw_ready) return g_hw_pipe && g_hw_group;
    if (!g_device || !g_decoded) return false;
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kHwShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    if (!module) return false;
    WGPUBindGroupLayoutEntry le[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 2;
    le[0].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_Uniform;
    le[0].buffer.minBindingSize = 256;
    le[1].binding = 7;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 2;
    ld.entries = le;
    g_hw_layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_hw_layout;
    g_hw_pl = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    bd.size = 256;
    g_hw_params = wgpuDeviceCreateBuffer(g_device, &bd);
    WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 2;
    be[0].buffer = g_hw_params;
    be[0].offset = 0;
    be[0].size = 256;
    be[1].binding = 7;
    be[1].buffer = g_decoded;
    be[1].offset = 0;
    be[1].size = static_cast<std::uint64_t>(g_decoded_capacity + kShadowHistWords) * 4;
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = g_hw_layout;
    bgd.entryCount = 2;
    bgd.entries = be;
    g_hw_group = wgpuDeviceCreateBindGroup(g_device, &bgd);
    WGPUColorTargetState ct = WGPU_COLOR_TARGET_STATE_INIT;
    ct.format = WGPUTextureFormat_RGBA8Unorm;
    ct.writeMask = WGPUColorWriteMask_All;
    WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
    fs.module = module;
    fs.entryPoint = view("hw_fs");
    fs.targetCount = 1;
    fs.targets = &ct;
    WGPUVertexState vs = WGPU_VERTEX_STATE_INIT;
    vs.module = module;
    vs.entryPoint = view("hw_vs");
    WGPUPrimitiveState ps = WGPU_PRIMITIVE_STATE_INIT;
    ps.topology = WGPUPrimitiveTopology_TriangleList;
    ps.cullMode = WGPUCullMode_None;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = g_hw_pl;
    rd.vertex = vs;
    rd.fragment = &fs;
    rd.primitive = ps;
    rd.multisample.count = 1;
    g_hw_pipe = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    // Triangle pipeline with a vertex buffer (pos, uv, color).
    WGPUVertexAttribute attrs[3] = {WGPU_VERTEX_ATTRIBUTE_INIT, WGPU_VERTEX_ATTRIBUTE_INIT, WGPU_VERTEX_ATTRIBUTE_INIT};
    attrs[0].format = WGPUVertexFormat_Float32x2; attrs[0].offset = 0; attrs[0].shaderLocation = 0;
    attrs[1].format = WGPUVertexFormat_Float32x2; attrs[1].offset = 8; attrs[1].shaderLocation = 1;
    attrs[2].format = WGPUVertexFormat_Float32x4; attrs[2].offset = 16; attrs[2].shaderLocation = 2;
    WGPUVertexBufferLayout vbl = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vbl.arrayStride = 32;
    vbl.stepMode = WGPUVertexStepMode_Vertex;
    vbl.attributeCount = 3;
    vbl.attributes = attrs;
    WGPUVertexState tvs = WGPU_VERTEX_STATE_INIT;
    tvs.module = module; tvs.entryPoint = view("hw_tri_vs");
    tvs.bufferCount = 1; tvs.buffers = &vbl;
    WGPUFragmentState tfs = WGPU_FRAGMENT_STATE_INIT;
    tfs.module = module; tfs.entryPoint = view("hw_tri_fs");
    tfs.targetCount = 1; tfs.targets = &ct;
    WGPURenderPipelineDescriptor trd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    trd.layout = g_hw_pl; trd.vertex = tvs; trd.fragment = &tfs; trd.primitive = ps;
    trd.multisample.count = 1;
    g_hw_tri_pipe = wgpuDeviceCreateRenderPipeline(g_device, &trd);
    WGPUBufferDescriptor vbd = WGPU_BUFFER_DESCRIPTOR_INIT;
    vbd.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst;
    vbd.size = sizeof g_probe_verts;
    g_hw_vb = wgpuDeviceCreateBuffer(g_device, &vbd);
    wgpuShaderModuleRelease(module);
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    td.dimension = WGPUTextureDimension_2D;
    td.size = WGPUExtent3D{512, 512, 1};
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    g_hw_tex = wgpuDeviceCreateTexture(g_device, &td);
    g_hw_view = g_hw_tex ? wgpuTextureCreateView(g_hw_tex, nullptr) : nullptr;
    g_hw_ready = g_hw_pipe && g_hw_group && g_hw_view;
    std::fprintf(stderr, "[hw] pipeline %s\n", g_hw_ready ? "ready" : "FAILED");
    return g_hw_ready;
}

void run_hw_probe() {
    if (!g_probe_pending) return;
    g_probe_pending = false;
    if (!ensure_hw_pipeline()) return;
    std::uint32_t p[64] = {};
    p[0] = g_probe_off; p[1] = g_probe_tw; p[2] = g_probe_th;
    std::memcpy(&p[3], &g_probe_cx, 4);
    std::memcpy(&p[4], &g_probe_cy, 4);
    std::memcpy(&p[5], &g_probe_half, 4);
    wgpuQueueWriteBuffer(g_queue, g_hw_params, 0, p, sizeof p);
    if (g_probe_tri) wgpuQueueWriteBuffer(g_queue, g_hw_vb, 0, g_probe_verts, sizeof g_probe_verts);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = g_hw_view;
    ca.loadOp = WGPULoadOp_Clear;
    ca.storeOp = WGPUStoreOp_Store;
    ca.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
    WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rp.colorAttachmentCount = 1;
    rp.colorAttachments = &ca;
    WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rp);
    if (g_probe_tri) {
        wgpuRenderPassEncoderSetPipeline(pass, g_hw_tri_pipe);
        wgpuRenderPassEncoderSetBindGroup(pass, 0, g_hw_group, 0, nullptr);
        wgpuRenderPassEncoderSetVertexBuffer(pass, 0, g_hw_vb, 0, WGPU_WHOLE_SIZE);
        wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    } else {
        wgpuRenderPassEncoderSetPipeline(pass, g_hw_pipe);
        wgpuRenderPassEncoderSetBindGroup(pass, 0, g_hw_group, 0, nullptr);
        wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    }
    wgpuRenderPassEncoderEnd(pass);
    wgpuRenderPassEncoderRelease(pass);
    const std::uint32_t w = 512, h = 512, bpr = w * 4;
    WGPUBuffer buf = make_buffer(static_cast<std::uint64_t>(bpr) * h,
                                 WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = g_hw_tex;
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = buf;
    dst.layout.bytesPerRow = bpr;
    dst.layout.rowsPerImage = h;
    WGPUExtent3D ext{w, h, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    bool mapped = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &mapped;
    wgpuBufferMapAsync(buf, WGPUMapMode_Read, 0, static_cast<std::uint64_t>(bpr) * h, cb);
    wait_until(mapped);
    const void *px = wgpuBufferGetConstMappedRange(buf, 0, static_cast<std::uint64_t>(bpr) * h);
    const char *out = std::getenv("PS2_HW_PROBE_OUT");
    const char *path = out ? out : "/tmp/hw_probe.ppm";
    if (px) {
        if (std::FILE *f = std::fopen(path, "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", w, h);
            std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * 3);
            const auto *bytes = static_cast<const std::uint8_t *>(px);
            for (std::uint32_t y = 0; y < h; ++y) {
                const std::uint8_t *q = bytes + static_cast<std::size_t>(y) * bpr;
                for (std::uint32_t x = 0; x < w; ++x) {
                    row[x * 3 + 0] = q[x * 4 + 0];
                    row[x * 3 + 1] = q[x * 4 + 1];
                    row[x * 3 + 2] = q[x * 4 + 2];
                }
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
            std::fprintf(stderr, "[hw] probe dumped %s (%s texture %ux%u offset %u)\n", path, g_probe_tri ? "triangle" : "texture", g_probe_tw, g_probe_th, g_probe_off);
        }
    }
    wgpuBufferUnmap(buf);
    wgpuBufferRelease(buf);
}

// Frame uploaded by the GSdx backend for the present() call in progress.
static const std::uint32_t *g_ext_pixels = nullptr;
static std::uint32_t g_ext_w = 0, g_ext_h = 0;
static bool g_ext_upload = true;

void present_target_size(std::uint32_t &width, std::uint32_t &height) {
    float aspect = present_aspect();
    if (!(aspect > 0.0f)) aspect = 4.0f / 3.0f;
    float vw, vh;
    // PS2_NO_PRESENT_CAP requests the full configured resolution even when the
    // window/desktop is smaller (developer/debug path). The default caps the
    // request to the window below so the backend only rasterizes visible
    // pixels.
    if (g_options.out_width > 0 && g_options.out_height > 0) {
        vw = static_cast<float>(g_options.out_width);
        vh = vw / aspect;
        if (vh > static_cast<float>(g_options.out_height)) {
            vh = static_cast<float>(g_options.out_height);
            vw = vh * aspect;
        }
    } else if (g_surface_width && g_surface_height) {
        const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
        vw = std::min(sw, sh * aspect);
        vh = vw / aspect;
    } else {
        vw = 1920.0f;
        vh = vw / aspect;
    }
    // The backend only needs to rasterize the pixels that will be shown. When
    // the window is smaller than the configured Resolution, requesting the
    // window-sized rectangle saves a full readback/upload pass (~27% at 1440p
    // in a 1230p window) and avoids downscaling twice; the internal GSdx
    // resolution is unchanged.
    if (!g_env_no_present_cap && g_surface_width && g_surface_height) {
        const float fit = std::min(static_cast<float>(g_surface_width) / vw,
                                   static_cast<float>(g_surface_height) / vh);
        if (fit < 1.0f) {
            vw *= fit;
            vh *= fit;
        }
    }
    width = static_cast<std::uint32_t>(std::lround(vw));
    height = static_cast<std::uint32_t>(std::lround(vh));
    width = std::max(width, 1u);
    height = std::max(height, 1u);
    // wgpuQueueWriteTexture needs a 256-byte row pitch (64 RGBA pixels). The
    // 1440p/4K presets are capped to the 2340-pixel-wide phone surface, which
    // made the fast texture-blit path fall back to the slow storage-buffer
    // shader (4 reads/pixel). Round the captured width down to a 64-pixel
    // multiple and keep the aspect; the loss is ~1% and the presenter scales
    // it into the full surface.
    if (width > 64u && (width % 64u) != 0u) {
        const std::uint32_t aligned = (width / 64u) * 64u;
        height = std::max(1u, static_cast<std::uint32_t>(std::lround(
            static_cast<double>(height) * static_cast<double>(aligned) / static_cast<double>(width))));
        width = aligned;
    }
}

int effective_upscale_height() {
    if (g_options.out_height <= 0 || g_options.out_width <= 0) return g_options.out_height;
    float aspect = present_aspect();
    if (!(aspect > 0.0f)) aspect = 4.0f / 3.0f;
    float vw = static_cast<float>(g_options.out_width);
    float vh = vw / aspect;
    if (vh > static_cast<float>(g_options.out_height)) {
        vh = static_cast<float>(g_options.out_height);
        vw = vh * aspect;
    }
    float fit = 1.0f;
    if (!g_env_no_present_cap && g_surface_width && g_surface_height) {
        const float sw = static_cast<float>(g_surface_width);
        const float sh = static_cast<float>(g_surface_height);
        fit = std::min(sw / std::max(vw, 1.0f), sh / std::max(vh, 1.0f));
    }
    if (fit < 1.0f)
        return std::max(1, static_cast<int>(std::lround(static_cast<double>(g_options.out_height) * fit)));
    return g_options.out_height;
}

bool present_external(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, bool upload) {
    if (!rgba || !width || !height) return false;
    if (static_cast<std::uint64_t>(width) * height * 4ull > scratch_bytes()) {
        std::fprintf(stderr, "[gpu] external frame %ux%u exceeds the scratch buffer\n", width, height);
        return false;
    }
    g_ext_pixels = rgba;
    g_ext_w = width;
    g_ext_h = height;
    g_ext_upload = upload;
    // PS2_EXT_DUMP=<path> PS2_EXT_DUMP_AT=<frame>: write the raw backend frame
    // (before the presentation blit) for A/B comparisons.
    if (const char *dump = std::getenv("PS2_EXT_DUMP")) {
        const char *at_env = std::getenv("PS2_EXT_DUMP_AT");
        unsigned long long at = at_env ? std::strtoull(at_env, nullptr, 10) : 0, at_hi = at;
        bool range = false;
        if (at_env && std::strchr(at_env, '-')) {
            const char *dash = std::strchr(at_env, '-');
            at = std::strtoull(at_env, nullptr, 10);
            at_hi = std::strtoull(dash + 1, nullptr, 10);
            range = true;
        }
        const unsigned long long fc = static_cast<unsigned long long>(ps2::frame_count());
        if (fc >= at && fc <= at_hi) {
            char path[512];
            if (range) std::snprintf(path, sizeof path, "%s_%llu.ppm", dump, fc);
            else std::snprintf(path, sizeof path, "%s", dump);
            if (std::FILE *f = std::fopen(path, "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", width, height);
                std::vector<std::uint8_t> row(static_cast<std::size_t>(width) * 3u);
                for (std::uint32_t y = 0; y < height; ++y) {
                    for (std::uint32_t x = 0; x < width; ++x) {
                        const std::uint32_t c = rgba[static_cast<std::size_t>(y) * width + x];
                        row[x * 3 + 0] = static_cast<std::uint8_t>(c);
                        row[x * 3 + 1] = static_cast<std::uint8_t>(c >> 8);
                        row[x * 3 + 2] = static_cast<std::uint8_t>(c >> 16);
                    }
                    std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
                std::fprintf(stderr, "[gsdx] raw frame dumped %s (%ux%u)\n", path, width, height);
            }
        }
    }
    const DisplaySource src{0, 0, 0, 0, 0, width, height, false, false, 0};
    const bool ok = present(src, 0);
    g_ext_pixels = nullptr;
    g_ext_w = g_ext_h = 0;
    g_ext_upload = true;
    return ok;
}

#ifdef __ANDROID__
// Display-phased present pacing. The Android swapchain uses mailbox mode: a
// buffer presented at a jittery time can miss the compositor's latch slot,
// showing one frame for 50 ms and the next for 16 ms (visible stutter even
// when the emulator reports 30/30 fps). Choreographer supplies the display
// vsync timestamps. Every present is scheduled at a fixed phase inside the
// vsync interval (far from the compositor latch boundary), which keeps the
// main/render thread on a stable cadence instead of chasing the game's
// preparation jitter.
struct AndroidPresentPacer {
    bool disabled = false;
    bool init = false;
    bool debug = false;
    std::uint64_t epoch = 0;
    bool has_ref = false;
    std::uint64_t ref_phase = 0;
    double diffs[15] = {};
    int sample_count = 0;
    bool calibrated = false;
    bool wrap_deadline = false;
    std::uint64_t deadline_phase_ns = 0;
    std::uint64_t safe_hi_ns = 0;
    bool logged_first = false;

    static std::uint64_t norm_phase(std::int64_t v, std::uint64_t period) {
        std::int64_t p = static_cast<std::int64_t>(period);
        std::int64_t r = v % p;
        if (r < 0) r += p;
        return static_cast<std::uint64_t>(r);
    }
    static std::int64_t signed_diff(std::uint64_t a, std::uint64_t b, std::uint64_t period) {
        std::uint64_t d = a >= b ? a - b : a + period - b;
        if (d > period / 2u) return static_cast<std::int64_t>(d) - static_cast<std::int64_t>(period);
        return static_cast<std::int64_t>(d);
    }
    void reset_grid(std::uint64_t new_epoch) {
        epoch = new_epoch;
        has_ref = false;
        sample_count = 0;
        calibrated = false;
        wrap_deadline = false;
        deadline_phase_ns = 0;
        safe_hi_ns = 0;
        logged_first = false;
    }
    void present(const std::function<void()> &do_present) {
        if (!init) {
            init = true;
            if (const char *e = std::getenv("PS2_PRESENT_PACER"); e && e[0] == '0' && e[1] == '\0')
                disabled = true;
            debug = std::getenv("PS2_PACE_DEBUG") != nullptr;
        }
        if (disabled) {
            do_present();
            return;
        }
        const std::uint64_t last = g_android_vsync_valid_last_ns.load(std::memory_order_relaxed);
        const std::uint64_t period = g_android_vsync_period_ns.load(std::memory_order_relaxed);
        const std::uint64_t grid_epoch = g_android_vsync_epoch.load(std::memory_order_relaxed);
        const std::uint64_t now = android_mono_now_ns();
        const bool stale = last == 0 || period < 15000000ull || period > 18000000ull ||
                           now > last + 120000000ull || last > now + 2u * period;
        if (stale) {
            if (calibrated || sample_count != 0) reset_grid(grid_epoch);
            do_present();
            return;
        }
        if (grid_epoch != epoch) reset_grid(grid_epoch);
        const std::uint64_t phase = norm_phase(static_cast<std::int64_t>(now - last), period);
        if (!calibrated) {
            if (!has_ref) {
                has_ref = true;
                ref_phase = phase;
                sample_count = 0;
            }
            double d = static_cast<double>(signed_diff(phase, ref_phase, period));
            if (sample_count < 15) diffs[sample_count++] = d;
            if (sample_count >= 15) {
                std::sort(diffs, diffs + 15);
                const double med = diffs[6] * 0.5 + diffs[8] * 0.5;
                const std::uint64_t med_phase = norm_phase(static_cast<std::int64_t>(ref_phase) + static_cast<std::int64_t>(med), period);
                const double spread = std::max(std::abs(diffs[0] - med), std::abs(diffs[14] - med));
                double jitter = spread * 1.25 + 750000.0;
                jitter = std::max(1500000.0, std::min(5000000.0, jitter));
                const double after_margin = 2000000.0;
                // Keep a generous margin before the latch boundary: under
                // thermal/power-saver CPU and GPU throttling, wake-up plus GPU
                // present work can occasionally take 10+ ms. A 12 ms margin
                // makes the deadline fall to the next vsync interval (phase
                // after_margin), leaving ~14.7 ms before the latch.
                const double before_margin = 12000000.0;
                const double safe_lo = after_margin;
                const double safe_hi = std::max(safe_lo + 100000.0, static_cast<double>(period) - before_margin);
                const double guard = jitter + 750000.0;
                double phi = 0.0;
                wrap_deadline = false;
                if (static_cast<double>(med_phase) + guard <= safe_hi) {
                    phi = std::max(safe_lo, static_cast<double>(med_phase) + guard);
                } else {
                    phi = safe_lo;
                    wrap_deadline = true;
                }
                deadline_phase_ns = static_cast<std::uint64_t>(phi);
                safe_hi_ns = static_cast<std::uint64_t>(safe_hi);
                calibrated = true;
                if (debug) {
                    std::fprintf(stderr,
                                 "[pace] vsync period %.3f ms | phase med %.3f ms spread %.3f ms jitter %.3f ms | safe %.3f..%.3f ms | deadline phase %.3f ms%s\n",
                                 period / 1e6, med_phase / 1e6, spread / 1e6, jitter / 1e6,
                                 safe_lo / 1e6, safe_hi / 1e6, deadline_phase_ns / 1e6,
                                 wrap_deadline ? " (next interval)" : "");
                }
            } else {
                do_present();
                return;
            }
        }
        const std::uint64_t phase_now = norm_phase(static_cast<std::int64_t>(now - last), period);
        std::uint64_t target = now;
        if (phase_now < deadline_phase_ns) {
            target = now + (deadline_phase_ns - phase_now);
        } else if (!wrap_deadline && phase_now <= safe_hi_ns) {
            // Preparation took slightly longer than usual but is still safely
            // before the next vsync: present now for the same latch slot.
            target = now;
        } else {
            target = now + (period - phase_now) + deadline_phase_ns;
        }
        if (target > now) android_mono_sleep_until(target);
        do_present();
        if (debug && !logged_first) {
            logged_first = true;
            const std::uint64_t t = android_mono_now_ns();
            const std::uint64_t ph = norm_phase(static_cast<std::int64_t>(t - last), period);
            std::fprintf(stderr, "[pace] first paced present: phase %.3f ms (target %.3f ms, period %.3f ms)\n",
                         ph / 1e6, deadline_phase_ns / 1e6, period / 1e6);
        }
    }
};

AndroidPresentPacer &android_present_pacer() {
    static AndroidPresentPacer pacer;
    return pacer;
}
#endif

bool present(const DisplaySource &src, int mode) {
    const bool ext = g_ext_pixels != nullptr;
    maybe_dump_vram();
    // The windowed path goes through present() (not display()), so the
    // read-only diagnostics have to be finalised here too.
    finalize_draw_log();
    finalize_vram_dump();
    g_last_src_w = ext ? g_ext_w : src.width;
    g_last_src_h = ext ? g_ext_h : src.height;
    g_menu_screen = ps2::menu_screen_native_aspect();
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::fprintf(stderr, "[gpu] window scale %u internal %ux%u surface %ux%u\n",
                     g_scale, src.width * g_scale, src.height * g_scale, g_surface_width, g_surface_height);
    }
    if (!g_surface) return false;
    static const bool present_thread_init = [] {
        start_present_thread();
        return true;
    }();
    (void)present_thread_init;
    if (mode == 2 && g_field == 0) mode = 0;
    flush_all();
    // A debug-menu screenshot must not include the overlay: take the request
    // before compositing and hide the menu for that one presented frame.
    const std::string shot = take_screenshot();
    const bool menu_visible = overlay_visible() && shot.empty();
    const bool menu_dim = menu_visible && overlay_menu_open();
    bool fast_ext = ext && !g_gs_threaded && !g_present_async && shot.empty() && !menu_visible &&
                    !g_env_present_dump && !g_env_present_nearest && g_options.aa == 0 &&
                    g_ext_w && g_ext_h && ((g_ext_w * 4u) % 256u) == 0 &&
                    g_ext_pipeline && g_ext_layout && g_menu_sampler;
    if (fast_ext) {
        ensure_ext_texture(g_ext_w, g_ext_h);
        if (!g_ext_tex_view || !g_ext_group) fast_ext = false;
    }
    if (ext && (fast_ext || g_ext_upload || !g_last_ext_tex)) {
        if (fast_ext) {
            // The backend reuses the previous capture when nothing new was
            // drawn (or when a slow frame was not re-captured). The texture
            // already holds those pixels: skip the full-frame upload and just
            // re-present it.
            if (g_ext_upload || !g_last_ext_tex) {
                WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
                dst.texture = g_ext_tex;
                dst.mipLevel = 0;
                dst.origin = WGPUOrigin3D{0, 0, 0};
                dst.aspect = WGPUTextureAspect_All;
                WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
                layout.offset = 0;
                layout.bytesPerRow = g_ext_w * 4u;
                layout.rowsPerImage = g_ext_h;
                WGPUExtent3D extent{g_ext_w, g_ext_h, 1};
                wgpuQueueWriteTexture(g_queue, &dst, g_ext_pixels,
                                      static_cast<std::size_t>(g_ext_w) * g_ext_h * 4u, &layout, &extent);
                g_last_ext_tex = true;
            }
        } else {
            // Straight RGBA upload to the storage-buffer blit shader.
            std::lock_guard<std::recursive_mutex> queue_lock(g_gpu_mtx);
            wgpuQueueWriteBuffer(g_queue, g_scratch, 0, g_ext_pixels,
                                 static_cast<std::uint64_t>(g_ext_w) * g_ext_h * 4ull);
            g_last_ext_tex = false;
        }
    }
    // mode 0: normal. mode 1: new game frame, present the half-way blend of the
    // previous and current frame. mode 2: no new game frame, show the frame
    // already blended/presented by mode 1.
    const bool draw = mode == 0 || mode == 1;
    // Reading the field buffer we are about to overwrite can catch a framebuffer
    // that is still being updated (one field written, the other from the previous
    // frame), which shows up as a duplicated/offset image. PS2_PRESENT_DELAY=1
    // shows the last *completed* field buffer instead.
    static const bool delay_present = std::getenv("PS2_PRESENT_DELAY") != nullptr;
    std::uint32_t current = draw ? field_base(g_field) : field_base(g_field - 1);
    std::uint32_t previous = draw ? field_base(g_field + 1) : field_base(g_field - 2);
    if (ext) {
        current = 0;
        previous = 0;
    }
    if (delay_present && g_have_previous) {
        current = field_base(g_field - 1);
        previous = field_base(g_field - 2);
    }
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    if (g_env_gs_debug) {
        const DisplayRegs dr = display_regs();
        static int once = 0;
        if (once < 6) std::fprintf(stderr, "[display] pmode %04llX smode2 %04llX dispfb %016llX %016llX display %016llX %016llX\n",
            (unsigned long long)dr.pmode, (unsigned long long)dr.smode2, (unsigned long long)dr.dispfb[0],
            (unsigned long long)dr.dispfb[1], (unsigned long long)dr.display[0], (unsigned long long)dr.display[1]);
        if (once++ < 6) std::fprintf(stderr, "[present] %ux%u halved %d scale %u dbx %u dby %u fbp %04X fbw %u psm %02X out %ux%u\n",
            src.width, src.height, src.halved ? 1 : 0, g_scale, src.dbx, src.dby, src.fbp / 32u, src.fbw, src.psm, g_surface_width, g_surface_height);
    }
    if (g_env_gs_debug) {
        static int last = -1;
        const int st = (src.halved ? 1 : 0) | (src.bob ? 2 : 0) | (g_have_previous ? 4 : 0);
        if (st != last) { last = st; std::fprintf(stderr, "[present] halved %d bob %d prev %d\n", src.halved ? 1 : 0, src.bob ? 1 : 0, g_have_previous ? 1 : 0); }
    }
    const bool native_blend = src.halved && g_have_previous && g_last_width == src.width && g_last_height == src.height && !weave_off;
    const bool blend = (mode == 1 || mode == 3) ? g_have_previous : native_blend;
    if (draw && !ext) {
        const std::uint32_t dpmode = src.halved ? 1u : (src.bob ? 2u : 0u);
        const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, dpmode, current, src.field});
        if (!g_ablate_display) g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
    }
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    float aspect = present_aspect();
    if (const char *ar = g_env_present_ar; ar && std::strcmp(ar, "fit") == 0)
        aspect = static_cast<float>(src.width) / static_cast<float>(src.height);
    // 2D menus (Mode Select / Master Mode pause) are native 4:3; pillarbox
    // them instead of stretching their signs, icons and text to 21:9/32:9.
    // With the recomp overlay open, use the chosen aspect so the menu itself
    // can use the full window.
    if (g_menu_screen && !menu::menu().is_open()) aspect = 4.0f / 3.0f;
    // The backend already produced the final, aspect-corrected image; only
    // scale it into the configured Resolution.
    if (ext) aspect = static_cast<float>(g_ext_w) / static_cast<float>(g_ext_h);
    float vw, vh;
    if (g_options.out_width > 0 && g_options.out_height > 0 && !g_env_no_present_cap) {
        // The Resolution from Recomp Settings is the presentation (and internal
        // raster) target. The window only stretches this image: a 720p setting
        // stays 720p on a 4K fullscreen window. Center it when the aspect does
        // not fill the configured height.
        vw = static_cast<float>(g_options.out_width);
        vh = vw / aspect;
        if (vh > static_cast<float>(g_options.out_height)) {
            vh = static_cast<float>(g_options.out_height);
            vw = vh * aspect;
        }
    } else {
        // No Resolution configured (developer path): fit the window.
        vw = std::min(sw, sh * aspect);
        vh = vw / aspect;
    }
    g_present_vw = vw;
    g_present_vh = vh;
    // Actual rectangle inside the surface (letterbox/pillarbox included).
    // The direct blit path must use this, not the configured resolution: when
    // the window is smaller than the Resolution, using vw/vh as the viewport
    // made the negative offset clip the frame to a center crop.
    const float fit = std::min(sw / std::max(vw, 1.0f), sh / std::max(vh, 1.0f));
    g_present_dw = vw * fit;
    g_present_dh = vh * fit;
    // The presenter thread reads g_present_tex_view/g_up_group/g_blit_group and
    // the blit params, so the (rare) texture recreation and the param upload
    // are serialised with it. The lock is released before the hand-off (which
    // takes it again) and is never held across the blocking image acquire.
    std::unique_lock<std::mutex> present_lock(g_present_mtx, std::defer_lock);
    if (g_present_async || g_gs_threaded) present_lock.lock();
    // Any mismatch between the configured presentation size and the window
    // goes through the fixed-size texture + cheap scale pass. The heavy blit
    // always samples at the configured Resolution, never at the window size.
    // AA mode 4 = SSAA 2x: the heavy blit renders at twice the presentation
    // size and the cheap fs_up downscales it. This is a real supersampling AA
    // (unlike FXAA, which only filters the final image) and visibly smooths 2D
    // edges, at ~4x the presentation cost.
    const bool ssaa = g_options.aa == 4;
    const std::uint32_t pres_w = ssaa ? static_cast<std::uint32_t>(vw) * 2u : static_cast<std::uint32_t>(vw);
    const std::uint32_t pres_h = ssaa ? static_cast<std::uint32_t>(vh) * 2u : static_cast<std::uint32_t>(vh);
    // The external (GSdx) frame is already at the configured resolution; the
    // window only scales it. Rendering the blit straight into the surface
    // avoids the fixed-size intermediate and its extra pass.
    const bool need_upscale = ssaa || (!ext &&
        (g_surface_width + 1u < pres_w || g_surface_width > pres_w + 1u ||
         g_surface_height + 1u < pres_h || g_surface_height > pres_h + 1u));
    if (need_upscale)
        ensure_present_texture(pres_w, pres_h);
    g_present_upscale = need_upscale && g_present_tex_view && g_up_group;
    // When the blit draws straight into the swapchain (no present texture) the
    // pixel grid it is sampling for is the surface, not the configured output
    // size. Using vw/vh there makes every sampling footprint and the FXAA step
    // wrong, which softens the image whenever the window is not exactly the
    // configured resolution.
    const std::uint32_t out_w = g_present_upscale ? pres_w : static_cast<std::uint32_t>(std::lround(std::max(g_present_dw, 1.0f)));
    const std::uint32_t out_h = g_present_upscale ? pres_h : static_cast<std::uint32_t>(std::lround(std::max(g_present_dh, 1.0f)));
    const std::uint32_t aa = ssaa ? 0u : static_cast<std::uint32_t>(g_options.aa);
    const bool smaa_on = g_options.aa == 5;
    const std::uint32_t blit[8] = {ext ? g_ext_w : src.width * g_scale, ext ? g_ext_h : src.height * g_scale,
                                   current, previous, (blend && !ext) ? 1u : 0u,
                                   out_w, out_h,
                                   (g_env_present_nearest ? 1u : 0u) | ((ext ? 1u : g_scale) << 8) |
                                       ((ext ? 0u : vert_blur()) << 16) |
                                       (menu_visible ? (1u << 24) : 0u) | (menu_dim ? (1u << 25) : 0u) |
                                       ((aa >= 1u && aa <= 3u) ? (1u << 26) : 0u) |
                                       ((aa == 5u) ? (1u << 29) : 0u) |
                                       (((aa & 3u) << 27))};
    if (ext && std::getenv("PS2_GS_DEBUG")) {
        static int ext_log = 0;
        if (ext_log++ < 3)
            std::fprintf(stderr, "[gsdx] blit w %u h %u cur %u prev %u blend %u out %ux%u pad %08X surface %ux%u up %d tex %ux%u vw %.0f vh %.0f scale %u\n",
                         blit[0], blit[1], blit[2], blit[3], blit[4], blit[5], blit[6], blit[7], g_surface_width,
                         g_surface_height, g_present_upscale ? 1 : 0, g_present_tex_w, g_present_tex_h,
                         g_present_vw, g_present_vh, g_scale);
    }
    static const bool aa_debug = std::getenv("PS2_AA_DEBUG") != nullptr;
    if (aa_debug)
        std::fprintf(stderr, "[aa] aa=%d smaa=%d ssaa=%d pad=%08X out=%ux%u\n", g_options.aa,
                     smaa_on ? 1 : 0, ssaa ? 1 : 0, blit[7], out_w, out_h);
    if (g_gs_threaded) {
        // Uploaded by whoever submits the blit (submit()/submit_blit_only), so
        // the uniform write and the draw stay in the same submit.
        std::memcpy(g_blit_pending, blit, sizeof blit);
    } else {
        wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, blit, sizeof blit);
    }
    if (draw) {
        ++g_field;
        g_have_previous = true;
        g_last_width = src.width;
        g_last_height = src.height;
    }
    // Opt-in: render the exact presentation pass to an offscreen texture and
    // write it as PPM. The X11 window capture is stale with the Vulkan
    // swapchain, so this is the only reliable way to see what is presented.
    if (const char *dump = shot.empty() ? g_env_present_dump : shot.c_str()) {
        // PS2_PRESENT_DUMP_FRAME accepts "a" (one frame) or "a-b" (range: one
        // file per frame, "<dump>_<frame>.ppm"). The range mode is what makes
        // it possible to catch a one-second artifact in the presented image.
        static bool range_init = false;
        static std::uint64_t range_lo = 0, range_hi = 0;
        static std::uint64_t last_dumped = ~0ull;
        if (!range_init) {
            range_init = true;
            if (const char *ff = std::getenv("PS2_PRESENT_DUMP_FRAME")) {
                const unsigned long long a = std::strtoull(ff, nullptr, 10);
                const char *dash = std::strchr(ff, '-');
                const unsigned long long b = dash ? std::strtoull(dash + 1, nullptr, 10) : a;
                range_lo = a;
                range_hi = std::max(a, b);
            }
        }
        const bool has_range = shot.empty() && std::getenv("PS2_PRESENT_DUMP_FRAME") != nullptr;
        const std::uint64_t fc = ps2::frame_count();
        bool want = !shot.empty();
        if (has_range && shot.empty()) {
            want = fc >= range_lo && fc <= range_hi && fc != last_dumped;
            if (!want && !std::strchr(std::getenv("PS2_PRESENT_DUMP_FRAME"), '-'))
                want = std::getenv("PS2_PRESENT_DUMP_LATE") ? fc >= range_lo : fc == range_lo;
        }
        if (want) {
            last_dumped = fc;
            char dump_path[640];
            if (has_range && std::strchr(std::getenv("PS2_PRESENT_DUMP_FRAME"), '-'))
                std::snprintf(dump_path, sizeof dump_path, "%s_%llu.ppm", dump, static_cast<unsigned long long>(fc));
            else
                std::snprintf(dump_path, sizeof dump_path, "%s", dump);
            const std::uint32_t w = g_surface_width, h = g_surface_height;
            WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
            td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
            td.dimension = WGPUTextureDimension_2D;
            td.size = WGPUExtent3D{w, h, 1};
            td.format = g_surface_format;
            td.mipLevelCount = 1;
            td.sampleCount = 1;
            WGPUTexture tex = wgpuDeviceCreateTexture(g_device, &td);
            WGPUTextureView view = wgpuTextureCreateView(tex, nullptr);
            submit(view, false);
            const std::uint32_t bpr = ((w * 4u + 255u) / 256u) * 256u;
            WGPUBuffer buf = make_buffer(static_cast<std::uint64_t>(bpr) * h,
                                         WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
            WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
            WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
            src.texture = tex;
            WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
            dst.buffer = buf;
            dst.layout.bytesPerRow = bpr;
            dst.layout.rowsPerImage = h;
            WGPUExtent3D ext{w, h, 1};
            wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            wgpuQueueSubmit(g_queue, 1, &cmd);
            wgpuCommandBufferRelease(cmd);
            wgpuCommandEncoderRelease(enc);
            bool mapped = false;
            WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
            cb.mode = WGPUCallbackMode_AllowProcessEvents;
            cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
                if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[present] dump map failed %d\n", static_cast<int>(status));
                *static_cast<bool *>(flag) = true;
            };
            cb.userdata1 = &mapped;
            wgpuBufferMapAsync(buf, WGPUMapMode_Read, 0, static_cast<std::uint64_t>(bpr) * h, cb);
            wait_until(mapped);
            const void *pixels = wgpuBufferGetConstMappedRange(buf, 0, static_cast<std::uint64_t>(bpr) * h);
            if (pixels) {
                if (std::FILE *f = std::fopen(dump_path, "wb")) {
                    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                    const bool bgra = g_surface_format == WGPUTextureFormat_BGRA8Unorm;
                    std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * 3u);
                    const auto *bytes = static_cast<const std::uint8_t *>(pixels);
                    for (std::uint32_t y = 0; y < h; ++y) {
                        const std::uint8_t *p = bytes + static_cast<std::size_t>(y) * bpr;
                        for (std::uint32_t x = 0; x < w; ++x) {
                            row[x * 3 + 0] = p[x * 4 + (bgra ? 2 : 0)];
                            row[x * 3 + 1] = p[x * 4 + 1];
                            row[x * 3 + 2] = p[x * 4 + (bgra ? 0 : 2)];
                        }
                        std::fwrite(row.data(), 1, row.size(), f);
                    }
                    std::fclose(f);
                    std::fprintf(stderr, "[present] dumped %s (%ux%u)\n", dump, w, h);
                }
            }
            wgpuBufferUnmap(buf);
            wgpuBufferRelease(buf);
            wgpuTextureViewRelease(view);
            wgpuTextureRelease(tex);
            return true;
        }
    }
    if (g_present_async) {
        // Hand the finished frame to the presenter thread: submit the frame's
        // commands now (the blit is a separate submit) and let it wait for an
        // image without stalling the GS drain.
        submit();
        ++g_present_req;
        present_lock.unlock();
        g_present_cv.notify_one();
    } else if (g_gs_threaded) {
        // PS2_GS_THREAD: this runs on the GS worker thread. Prepare the frame
        // (display pass + blit params) and submit; the surface itself stays on
        // the main thread, which waits for the image and blits it. Splitting
        // here is what keeps the surface single-threaded: on Wayland the
        // swapchain cannot be driven from two threads, but submitting compute
        // work from another thread is fine.
        submit();
        ++g_present_req;
        present_lock.unlock();
        g_present_cv.notify_one();
    } else {
#ifdef __ANDROID__
        const bool use_fast = fast_ext;
        android_present_pacer().present([use_fast] { surface_present_now(false, use_fast); });
#else
        surface_present_now(false, fast_ext);
#endif
    }
    if (g_draws_this_frame) {
        g_draws_last_frame = g_draws_this_frame;
        g_draws_this_frame = 0;
    }
    return true;
}

void present_stats(double &acq, double &submit_ms, double &surf) {
    acq = g_present_acq_ms;
    submit_ms = g_present_submit_ms;
    surf = g_present_surf_ms;
}

double busy_ms() {
    if (!g_measured) return 0.0;
    return static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) * static_cast<double>(g_total_passes) / 1e6;
}

struct Copy {
    WGPUBuffer buffer = nullptr;
    std::uint64_t size = 0, order = 0;
    std::uint32_t width = 0, height = 0;
    bool busy = false, ready = false;
};
Copy g_copies[3];
std::uint64_t g_copy_order = 0;

bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    device_poll(false);
#endif
    Copy *newest = nullptr;
    for (Copy &c : g_copies)
        if (c.ready && (!newest || c.order > newest->order)) newest = &c;
    if (newest) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(newest->width) * newest->height * 4;
        const void *mapped = wgpuBufferGetConstMappedRange(newest->buffer, 0, bytes);
        if (mapped) {
            rgba.resize(static_cast<std::size_t>(newest->width) * newest->height);
            std::memcpy(rgba.data(), mapped, bytes);
            width = newest->width;
            height = newest->height;
        }
        for (Copy &c : g_copies)
            if (c.ready && c.order <= newest->order) {
                wgpuBufferUnmap(c.buffer);
                c.ready = c.busy = false;
            }
        if (!mapped) newest = nullptr;
    }
    Copy *slot = nullptr;
    for (Copy &c : g_copies)
        if (!c.busy) slot = &c;
    if (slot) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(src.width) * src.height * g_scale * g_scale * 4;
        if (slot->size < bytes) {
            if (slot->buffer) wgpuBufferRelease(slot->buffer);
            slot->size = bytes;
            slot->buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
        }
        flush_all();
        const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : (src.bob ? 2u : 0u), 0u, src.field});
        if (!g_ablate_display) g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
        submit();
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_scratch, 0, slot->buffer, 0, bytes);
        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
        wgpuQueueSubmit(g_queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
        wgpuCommandEncoderRelease(enc);
        slot->busy = true;
        slot->order = ++g_copy_order;
        slot->width = src.width * g_scale;
        slot->height = src.height * g_scale;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *copy, void *) {
            Copy &c = *static_cast<Copy *>(copy);
            if (status == WGPUMapAsyncStatus_Success) c.ready = true;
            else c.busy = false;
        };
        cb.userdata1 = slot;
        wgpuBufferMapAsync(slot->buffer, WGPUMapMode_Read, 0, bytes, cb);
    }
    return newest != nullptr;
}

bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    ps2::gs::adc_log_tick();
    maybe_dump_vram();
    g_menu_screen = ps2::menu_screen_native_aspect();
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::fprintf(stderr, "[gpu] headless scale %u internal %ux%u\n", g_scale, src.width * g_scale, src.height * g_scale);
    }
    flush_all();
    finalize_draw_log();
    finalize_vram_dump();
    log_bleeds();
    const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : (src.bob ? 2u : 0u), 0u, src.field});
    if (!g_ablate_display) g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
    submit();
    width = src.width * g_scale;
    height = src.height * g_scale;
    rgba.resize(static_cast<std::size_t>(width) * height);
    read_back(g_scratch, rgba.size() * 4, rgba.data());
    return true;
}

}
