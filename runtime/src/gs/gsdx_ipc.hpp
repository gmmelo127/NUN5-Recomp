#pragma once

// GSdx hardware backend (GPL-3.0), run as a separate process.
//
// The rest of the recomp (MIT) talks to it only through this pipe protocol: raw
// GIF packets, privileged GS register writes, vsync, and one RGBA frame per
// present. Keeping it out of process avoids linking the non-PIC PCSX2 core and
// its Host/Config/VMManager symbols into the recomp executable.
//
// GSdx is tried by default on Linux and Windows. PS2_GS_BACKEND=software
// forces the internal renderer; PS2_GS_BACKEND=gsdx forces the backend. When
// the pcsx2-gsrunner binary is not installed the software/WebGPU path keeps
// running.

#include <cstdint>
#include <vector>

namespace ps2::gs::gsdx_ipc {

struct Config {
    int upscale = 0; // 0 = derive from out_height
    int out_width = 0;
    int out_height = 0;
    bool widescreen = false;
    // PCSX2 BiFiltering: 0 nearest, 1 forced bilinear, 2 PS2, 3 forced but sprites.
    int filter = 2;
    int aniso = 0;
};

// True when PS2_GS_BACKEND selects the GSdx backend.
bool wanted();

// Spawn the backend (idempotent). Returns false if it could not be started and
// the caller should keep the software renderer.
bool start(const Config &cfg);

// Ask the backend to render and return the current RGBA frame (r,g,b,a bytes,
// little-endian u32). On failure the backend is disabled and false is returned.
// Blocking: used by the headless paths.
bool frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

// Pipelined presentation: request a frame without waiting, then present the
// most recently completed one. The frame is one vblank old, which hides the
// GPU download behind the next frame's emulation.
void request_frame(std::uint32_t width, std::uint32_t height);
// upload is false when the backend reused the previous capture (static frame):
// the caller can re-present the last texture without re-uploading it.
bool latest_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height, bool &upload);
// Backpressure counters for adaptive internal upscale: skipped counts frame
// requests refused because the previous GPU capture was still in flight.
struct FramePressure {
    std::uint64_t requests = 0;
    std::uint64_t skipped = 0;
};
FramePressure frame_pressure();

// Hardware GPU timings measured by the GSdx backend (Vulkan timestamp queries)
// and published through gs_stats.txt; valid=false when the backend is inactive
// or the device has no working timestamp queries.
struct GpuStats {
    bool valid = false;
    float gpu_usage = 0.0f; // percent of the last measurement window
    float gpu_ms = 0.0f;    // average GPU time per presented frame
};
GpuStats gpu_stats();

void stop();

bool active();

// Android experimental direct presentation: the backend library runs in the
// app process and presents on the app's SurfaceView through its own GSdx
// Vulkan swapchain (no WebGPU presenter, no GPU->CPU readback).
bool direct_present();
void set_android_surface(void* window, int width, int height);
void set_screen_size(int width, int height);
int max_upscale_for_screen();
void set_upscale_preference(int multiplier);
int upscale_preference();

// Sends one raw GIF transfer (path 1..3) exactly as it arrived from the game.
void send_gif(int path, const std::uint8_t *data, std::uint32_t qwc);
// Self-contained synthetic packet: the backend processes it on a clean GIF
// path and flushes around it so it cannot merge with a game primitive.
void send_gif_atomic(int path, const std::uint8_t *data, std::uint32_t qwc);

// Direct host->local image upload. Bypasses the GIF transfer path so a large
// (e.g. 512x448) texture does not have to be parsed as thousands of GIF
// packets. Used by the FMV reassembly.
void send_image(std::uint32_t dbp, std::uint32_t dbw, std::uint32_t w, std::uint32_t h,
                const std::uint8_t *data, std::uint32_t bytes);

// Generic opt-in suppression of the game's FMV strip uploads/draws while the
// recomp draws its reassembled texture on top.
void set_fmv_suppression(bool on, std::uint32_t dbp);

// End of a movie / new PSS: drop the synthetic scratch from the GSdx texture
// cache so the game can reuse that VRAM region without a stale source.
void fmv_end();

// Changes the PCSX2 internal upscale multiplier at runtime (Resolution menu).
void flush();
void set_upscale(int multiplier);
// Current GSdx internal upscale (0 when the backend is inactive).
int active_upscale();
// Texture filtering (PCSX2 BiFiltering value) and anisotropic filtering.
void set_filter(int filter, int aniso);
// PCSX2 AspectRatioType code + custom ratio for 32:9 (code 8).
void set_aspect(int code, float custom_ratio);

// Mirrors a privileged GS register write (PMODE, DISPFB, DISPLAY, ...).
void send_priv(std::uint32_t address, std::uint64_t value);

// End of a rendered frame. odd_field is the interlaced field bit.
void send_vsync(bool odd_field);

// Full GS reset (clears local memory) / GIF path soft reset.
void send_reset();
void dump_cache();
void clear_current();
void state_reset();
void env_reset();
void vert_reset();
void env_dump(std::uint64_t frame);
void env_mask(std::uint32_t mask);
void send_soft_reset();

// Local memory (4 MB VRAM) upload/download, used when a save state crosses
// the process boundary.
void send_vram(const std::uint8_t *data, std::uint32_t bytes);
bool fetch_vram(std::vector<std::uint8_t> &out);

} // namespace ps2::gs::gsdx_ipc
