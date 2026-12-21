// Android production build: the internal WebGPU compute GS is compiled out.
// GSdx in its own :gs Service process renders and presents directly on the
// SurfaceView. If GSdx cannot start, the CPU software GS in gs.cpp is used.
#include "gpu.hpp"

#include <algorithm>

namespace ps2::gs::gpu {

namespace {
Mode g_mode = Mode::off;
std::uint32_t g_scale = 1;
std::recursive_mutex g_state_mtx;
std::recursive_mutex g_queue_mtx;
}

Mode mode() { return g_mode; }
bool init(Mode m) { g_mode = m; return false; }
void draw(const State &, const Vertex *, int) {}
void image_begin(const State &) {}
void image_data(const std::uint8_t *, std::size_t) {}
void local_copy(const State &) {}
void load_clut(std::uint64_t, std::uint64_t) {}
void flush() {}
void texflush() {}
void wait_idle() {}
void download(std::uint8_t *, std::uint32_t, std::uint32_t) {}
bool download_async(std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t) { return false; }
bool finish_download(std::uint32_t) { return false; }
void read_state(std::vector<std::uint32_t> &, std::uint32_t &scale, std::vector<std::uint32_t> &) { scale = 1; }
void write_state(const std::vector<std::uint32_t> &, std::uint32_t, const std::vector<std::uint32_t> &) {}
bool display(const DisplaySource &, std::vector<std::uint32_t> &, std::uint32_t &, std::uint32_t &) { return false; }
bool display_async(const DisplaySource &, std::vector<std::uint32_t> &, std::uint32_t &, std::uint32_t &) { return false; }
bool attach_surface(const SurfaceTarget &) { return false; }
void detach_surface() {}
void resize_surface(std::uint32_t, std::uint32_t) {}
bool has_surface() { return false; }
std::uint32_t surface_width() { return 0; }
std::uint32_t surface_height() { return 0; }
bool present(const DisplaySource &, int) { return false; }
bool present_external(const std::uint32_t *, std::uint32_t, std::uint32_t, bool) { return false; }
void present_target_size(std::uint32_t &width, std::uint32_t &height) {
    width = static_cast<std::uint32_t>(std::max(1, g_options.out_width));
    height = static_cast<std::uint32_t>(std::max(1, g_options.out_height));
}
int effective_upscale_height() { return g_options.out_height; }
void request_screenshot(const std::string &) {}
std::string take_screenshot() { return {}; }
void set_shadow_fade(bool) {}
void set_outline_alpha(std::uint32_t) {}
void set_alpha_test(unsigned) {}
void request_vram_dump(const char *) {}
void set_vsync(bool) {}
double busy_ms() { return 0.0; }
void present_stats(double &acq, double &submit_ms, double &surf) { acq = submit_ms = surf = 0.0; }
bool gs_threaded() { return false; }
bool present_surface_wait(int) { return false; }
bool present_surface_repeat() { return false; }
std::uint64_t present_backlog() { return 0; }
std::recursive_mutex &state_mutex() { return g_state_mtx; }
std::recursive_mutex &queue_mutex() { return g_queue_mtx; }
bool update_overlay() { return false; }
bool overlay_visible() { return false; }
std::uint32_t scale() { return g_scale; }
std::uint32_t internal_width() { return 512u * g_scale; }
std::uint32_t internal_height() { return 448u * g_scale; }
std::uint32_t present_width() { return g_options.out_width > 0 ? static_cast<std::uint32_t>(g_options.out_width) : 0; }
std::uint32_t present_height() { return g_options.out_height > 0 ? static_cast<std::uint32_t>(g_options.out_height) : 0; }
bool set_scale(std::uint32_t scale_in) { g_scale = std::clamp<std::uint32_t>(scale_in ? scale_in : 1u, 1u, 8u); return true; }
std::uint32_t preferred_scale(std::uint32_t) { return 1; }
std::uint32_t preferred_scale_for_size(std::uint32_t, std::uint32_t) { return 1; }
void set_texture_grid(bool) {}
void refresh_hud_scale() {}
void stats() {}

} // namespace ps2::gs::gpu

// Android frame pacing bridge (previously provided by gpu.cpp).
extern "C" double ps2_vsync_period_ms() {
    return 1000.0 / 60.0;
}
extern "C" void ps2_note_vsync(long long) {}
