#pragma once

#include "../gs.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace ps2::gs::gpu {

enum class Mode { off, mirror, primary };

struct DisplaySource {
    std::uint32_t fbp, fbw, psm, dbx, dby, width, height;
    bool halved;  // FFMD: the framebuffer holds a half-height field
    bool bob;     // interlaced frame: present a single field (stride 2)
    std::uint32_t field;
};

struct SurfaceTarget {
    enum Kind { X11, Wayland, Canvas, Windows, Android } kind;
    void *display;
    std::uint64_t window;
    void *surface;
    const char *selector;
    std::uint32_t width, height;
};

Mode mode();
bool init(Mode m);
void draw(const State &s, const Vertex *v, int count);
void image_begin(const State &s);
void image_data(const std::uint8_t *data, std::size_t bytes);
void local_copy(const State &s);
void load_clut(std::uint64_t tex0, std::uint64_t texclut);
void flush();
void texflush();
void wait_idle();
void download(std::uint8_t *memory, std::uint32_t offset = 0, std::uint32_t bytes = kMemorySize);
bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial);
bool finish_download(std::uint32_t serial);
void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut);
void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut);
bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool attach_surface(const SurfaceTarget &target);
void detach_surface();
void resize_surface(std::uint32_t width, std::uint32_t height);
bool has_surface();
std::uint32_t surface_width();
std::uint32_t surface_height();
bool present(const DisplaySource &src, int mode = 0);
// Presents an already-rendered RGBA frame from the hardware backend (GSdx).
bool present_external(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, bool upload = true);
// Size the hardware backend should rasterize at: the configured Resolution
// constrained by the presentation aspect.
void present_target_size(std::uint32_t &width, std::uint32_t &height);
// Configured resolution height after capping to the actual surface; used to
// choose the internal PCSX2 upscale without rendering 4x/6x for a 1080p screen.
int effective_upscale_height();

// Debug menu: dump the next presented frame to a PPM file.
void request_screenshot(const std::string &path);
std::string take_screenshot();
// Live diagnostics toggles (debug menu).
void set_shadow_fade(bool on);
void set_outline_alpha(std::uint32_t cap);
void set_alpha_test(unsigned mode);
void request_vram_dump(const char *spec);
void set_vsync(bool on);
double busy_ms();
void present_stats(double &acq, double &submit_ms, double &surf);
bool gs_threaded();
bool present_surface_wait(int timeout_ms);
bool present_surface_repeat();
std::uint64_t present_backlog();
std::recursive_mutex &state_mutex();
std::recursive_mutex &queue_mutex();
bool update_overlay();
bool overlay_visible();
std::uint32_t scale();
// True when the Master Mode pause overlay was drawn in the last few frames.
// Effective internal raster size of the last presented frame (source * scale).
std::uint32_t internal_width();
std::uint32_t internal_height();
// Size actually shaded/presented (capped to the configured Resolution when
// the window is maximized larger).
std::uint32_t present_width();
std::uint32_t present_height();
// Changes the internal supersampling scale live, preserving the GS VRAM.
bool set_scale(std::uint32_t scale);
std::uint32_t preferred_scale(std::uint32_t width);
std::uint32_t preferred_scale_for_size(std::uint32_t width, std::uint32_t height);
// Selects the bilinear sampling domain. `sub` keeps the supersampled grid
// (sharp, experimental); `native` is the standard hardware bilinear over the
// native texel grid and avoids the hard/blocky look when magnified.
void set_texture_grid(bool sub);
void refresh_hud_scale();
void stats();

}
