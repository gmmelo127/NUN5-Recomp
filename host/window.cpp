#include "window.hpp"

#include "ps2/system.hpp"
#include "vu_micro.hpp"
#include "menu/game_settings.hpp"
#include "menu/recomp_menu.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/gsdx_ipc.hpp"

#include <SDL.h>
#include <SDL_syswm.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <dirent.h>
#endif
#ifdef __ANDROID__
#include <jni.h>
// runtime/src/gs/gpu/gpu.cpp: measured panel refresh period in ms (0 if not
// available yet). Used to pace NTSC fields to the display vsync.
extern "C" double ps2_vsync_period_ms();
#endif
#ifndef _WIN32
// runtime/src/gs/gsdx_ipc.cpp: GSdx helper PID (0 if inactive).
extern "C" long ps2_gsdx_child_pid();
#endif

namespace {
#ifdef _WIN32
void env_set(const char *name, const char *value) { _putenv_s(name, value); }
void env_unset(const char *name) { _putenv_s(name, ""); }
#else
void env_set(const char *name, const char *value) { setenv(name, value, 1); }
void env_unset(const char *name) { unsetenv(name); }
#endif
extern "C" unsigned long long ps2_scene_updates();

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

struct KeyBinding {
    SDL_Scancode key;
    std::uint16_t button;
};

constexpr KeyBinding kKeys[] = {
    {SDL_SCANCODE_UP, kUp},         {SDL_SCANCODE_DOWN, kDown},     {SDL_SCANCODE_LEFT, kLeft},
    {SDL_SCANCODE_RIGHT, kRight},   {SDL_SCANCODE_Z, kCross},       {SDL_SCANCODE_X, kCircle},
    {SDL_SCANCODE_A, kSquare},      {SDL_SCANCODE_S, kTriangle},    {SDL_SCANCODE_Q, kL1},
    {SDL_SCANCODE_W, kR1},          {SDL_SCANCODE_1, kL2},          {SDL_SCANCODE_2, kR2},
    {SDL_SCANCODE_RETURN, kStart},  {SDL_SCANCODE_BACKSPACE, kSelect},
};

struct PadBinding {
    SDL_GameControllerButton button;
    std::uint16_t mask;
};

constexpr PadBinding kPadButtons[] = {
    {SDL_CONTROLLER_BUTTON_A, kCross},          {SDL_CONTROLLER_BUTTON_B, kCircle},
    {SDL_CONTROLLER_BUTTON_X, kSquare},         {SDL_CONTROLLER_BUTTON_Y, kTriangle},
    {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kL1},  {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kR1},
    {SDL_CONTROLLER_BUTTON_LEFTSTICK, kL3},     {SDL_CONTROLLER_BUTTON_RIGHTSTICK, kR3},
    {SDL_CONTROLLER_BUTTON_BACK, kSelect},      {SDL_CONTROLLER_BUTTON_START, kStart},
    {SDL_CONTROLLER_BUTTON_DPAD_UP, kUp},       {SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown},
    {SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft},   {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight},
};

SDL_Window *g_window = nullptr;
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
SDL_AudioDeviceID g_audio = 0;
// the keyboard drives the first controller port along with the first game controller, a second one is player 2
SDL_GameController *g_pads[2] = {};
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
int g_display_hz = 60;
std::atomic<std::uint64_t> g_presents{0};
std::mutex g_speed_mutex;
// Compact performance text shown by the Android overlay (MainActivity polls it
// through the nativePerf() JNI bridge). Guarded because the UI thread reads it.
std::mutex g_perf_mutex;
std::string g_perf_text;
// Virtual on-screen touch controls (MainActivity's TouchControlsView writes
// here through nativeVirtualPad). Port 0 merges them with keyboard/gamepad.
std::atomic<std::uint32_t> g_vpad_buttons{0};
std::atomic<std::uint8_t> g_vpad_lx{0x80};
std::atomic<std::uint8_t> g_vpad_ly{0x80};
std::atomic<std::uint8_t> g_vpad_rx{0x80};
std::atomic<std::uint8_t> g_vpad_ry{0x80};
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;
std::atomic<bool> g_app_paused{false};
bool g_need_reattach = false;
bool parse_size(const std::string &v, int &w, int &h) {
    return std::sscanf(v.c_str(), "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200;
}

static float selected_aspect();

// A windowed surface cannot be larger than the desktop work area; Windows
// compositors (and Vulkan/D3D swapchains) corrupt the image when the window
// exceeds the display. Keep the internal Resolution (and its 3x GSdx scale)
// but clamp the window itself; the presentation scales the final image.
static void clamp_window_to_display(int &w, int &h, int display) {
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(display, &usable) != 0 || usable.w <= 0 || usable.h <= 0) return;
    const float aspect = selected_aspect();
    if (w > usable.w) {
        w = usable.w;
        h = std::max(1, static_cast<int>(std::lround(static_cast<double>(w) / aspect)));
    }
    if (h > usable.h) {
        h = usable.h;
        w = std::max(1, static_cast<int>(std::lround(static_cast<double>(h) * aspect)));
    }
}

void apply_screen_mode(const std::string &mode, int w, int h) {
    if (!g_window) return;
    const Uint32 flags = SDL_GetWindowFlags(g_window);
    if (mode == "Windowed") {
        if (flags & SDL_WINDOW_FULLSCREEN) SDL_SetWindowFullscreen(g_window, 0);
        if (flags & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(g_window);
        if (w > 0 && h > 0) {
            clamp_window_to_display(w, h, SDL_GetWindowDisplayIndex(g_window));
            SDL_SetWindowSize(g_window, w, h);
        }
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        SDL_ShowCursor(SDL_ENABLE);
    } else if (mode == "Borderless") {
        SDL_SetWindowFullscreen(g_window, SDL_WINDOW_FULLSCREEN_DESKTOP);
        SDL_ShowCursor(SDL_DISABLE);
    } else {
        SDL_DisplayMode dm{};
        const int display = SDL_GetWindowDisplayIndex(g_window);
        if (SDL_GetDesktopDisplayMode(display, &dm) == 0) {
            if (w > 0 && h > 0) { dm.w = w; dm.h = h; }
            dm.refresh_rate = 0;
            dm.format = SDL_PIXELFORMAT_RGBA8888;
            SDL_SetWindowDisplayMode(g_window, &dm);
        }
        SDL_SetWindowFullscreen(g_window, SDL_WINDOW_FULLSCREEN);
        SDL_ShowCursor(SDL_DISABLE);
    }
}

// The configured Resolution owns the internal raster scale. The window may be
// smaller (the compositor can cap it, or --window-size can request a smaller
// frame), but that must not silently lower the internal resolution: a 1080p
// setting renders at the 1080p scale even in a 720p window.
void refresh_internal_scale() {
    int pw = 0, ph = 0;
    if (g_window) SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
    unsigned width = ps2::g_options.out_width > 0
                         ? static_cast<unsigned>(ps2::g_options.out_width)
                         : static_cast<unsigned>(pw);
    unsigned height = ps2::g_options.out_height > 0
                          ? static_cast<unsigned>(ps2::g_options.out_height)
                          : static_cast<unsigned>(ph);
    // The Resolution in Recomp Settings is the single source of truth for the
    // internal raster and the presentation area. The window only stretches that
    // image (up or down); it must never raise the internal resolution. A 720p
    // setting stays 720p on a 4K fullscreen window.
    if (width > 0) ps2::set_render_scale_for_size(width, height);
}

// Keep save states next to the settings file, not in whatever directory the
// launcher happened to use.
std::string state_file_path() {
    const std::filesystem::path settings(ps2::menu::settings_path());
    const std::filesystem::path dir = settings.has_parent_path() ? settings.parent_path()
                                                                 : std::filesystem::path(".");
    return (dir / "states" / "naruto.ps2").string();
}

// The API/renderer restart saves the live machine here; main() re-executes the
// game with --load-state and the new environment.
std::string restart_state_path() {
    const std::filesystem::path settings(ps2::menu::settings_path());
    const std::filesystem::path dir = settings.has_parent_path() ? settings.parent_path()
                                                                 : std::filesystem::path(".");
    return (dir / "states" / "recomp_restart.ps2").string();
}

const ps2::menu::Item *menu_find(const char *id) {
    for (const ps2::menu::Section &s : ps2::menu::menu().sections())
        for (const ps2::menu::Item &it : s.items)
            if (it.id == id) return &it;
    return nullptr;
}

// Applies every staged Display setting atomically. This is only called when
// the player presses X/Apply, which is also the only moment the ini is written.

static float display_aspect() {
    if (g_window) {
        const int display = SDL_GetWindowDisplayIndex(g_window);
        SDL_DisplayMode dm{};
        if (SDL_GetCurrentDisplayMode(display, &dm) == 0 && dm.w > 0 && dm.h > 0)
            return static_cast<float>(dm.w) / static_cast<float>(dm.h);
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(display, &usable) == 0 && usable.w > 0 && usable.h > 0)
            return static_cast<float>(usable.w) / static_cast<float>(usable.h);
    }
    return 16.0f / 9.0f;
}

// Publish the device/monitor aspect for the runtime FOV (PS2_PRESENT_AR=Auto).
static void publish_device_aspect() {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6f", display_aspect());
    env_set("PS2_DEVICE_AR", buf);
}

static float selected_aspect() {
    const char *ar = std::getenv("PS2_PRESENT_AR");
    if (ar && std::strcmp(ar, "Auto") != 0) {
        if (std::strcmp(ar, "4:3") == 0) return 4.0f / 3.0f;
        if (std::strcmp(ar, "16:9") == 0) return 16.0f / 9.0f;
        if (std::strcmp(ar, "21:9") == 0) return 21.0f / 9.0f;
        if (std::strcmp(ar, "32:9") == 0) return 32.0f / 9.0f;
        float a = 0.0f, b = 0.0f;
        if (std::sscanf(ar, "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f) return a / b;
        const float v = static_cast<float>(std::atof(ar));
        if (v > 0.5f && v < 8.0f) return v;
    }
    // Auto (default): read the monitor's aspect, fall back to 16:9.
    const float a = display_aspect();
    return std::max(1.0f, std::min(4.0f, a));
}

// Keep a windowed game at the selected presentation aspect. Maximized and
// fullscreen windows are left free; internal rendering stays locked to the
// configured Resolution. SDL2 has no window aspect-ratio constraint, so the
// height is adjusted on resize.
static bool g_aspect_resizing = false;
static void apply_window_aspect(bool resize) {
    if (!g_window || g_aspect_resizing) return;
    const Uint32 flags = SDL_GetWindowFlags(g_window);
    const bool free = (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED)) != 0;
    if (free || !resize) return;
    int w = 0, h = 0;
    SDL_GetWindowSize(g_window, &w, &h);
    if (w <= 0) return;
    const int old_w = w;
    const float aspect = selected_aspect();
    int target = std::max(1, static_cast<int>(std::lround(static_cast<double>(w) / aspect)));
    // Aspect correction must never grow the window past the usable desktop:
    // a surface larger than the display is exactly what corrupts the >1080p
    // image. Shrink both dimensions proportionally instead.
    const int display = SDL_GetWindowDisplayIndex(g_window);
    SDL_Rect usable{};
    const bool have_usable = SDL_GetDisplayUsableBounds(display, &usable) == 0 && usable.w > 0 && usable.h > 0;
    if (std::getenv("PS2_WINDOW_DEBUG")) {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
        std::fprintf(stderr, "[window] aspect resize: logical %dx%d pixel %dx%d usable %dx%d (display %d)\n",
                     w, h, pw, ph, usable.w, usable.h, display);
    }
    if (have_usable) {
        if (w > usable.w) {
            w = usable.w;
            target = std::max(1, static_cast<int>(std::lround(static_cast<double>(w) / aspect)));
        }
        if (target > usable.h) {
            target = usable.h;
            w = std::max(1, static_cast<int>(std::lround(static_cast<double>(target) * aspect)));
        }
    }
    if (w != old_w || target != h) {
        g_aspect_resizing = true;
        SDL_SetWindowSize(g_window, w, target);
        g_aspect_resizing = false;
    }
}

void apply_menu_all() {
    const ps2::menu::Item *res = menu_find("resolution");
    const ps2::menu::Item *mode = menu_find("screen_mode");
    const int old_out_height = ps2::g_options.out_height;
    int w = ps2::g_options.out_width, h = ps2::g_options.out_height;
    if (res) parse_size(res->current(), w, h);
    if (w > 0 && h > 0) {
        ps2::g_options.out_width = w;
        ps2::g_options.out_height = h;
    }
    if (mode) {
        apply_screen_mode(mode->current(), w, h);
    } else if (g_window && w > 0 && h > 0) {
        SDL_SetWindowSize(g_window, w, h);
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    if (const ps2::menu::Item *it = menu_find("aspect")) {
        env_set("PS2_PRESENT_AR", it->current().c_str());
        ps2::apply_fov();
        ps2::refresh_hud_scale();
        apply_window_aspect(true);
    }
    if (const ps2::menu::Item *it = menu_find("invert_camera"))
        ps2::g_options.invert_camera = it->current() == "On";
    if (const ps2::menu::Item *it = menu_find("retime"))
        ps2::set_retime(it->current() == "On", 0.5f);
    refresh_internal_scale();
    if (const ps2::menu::Item *it = menu_find("anti_aliasing"))
        ps2::g_options.aa = it->current() == "SMAA" ? 5
                           : it->current() == "SSAA 2x" ? 4
                           : it->current() == "FXAA Ultra" ? 3
                           : it->current() == "FXAA HQ" ? 2
                           : it->current() == "FXAA" ? 1 : 0;
    if (const ps2::menu::Item *it = menu_find("texture_filter"))
        ps2::set_texture_filter(it->current() == "Nearest" ? 0 : it->current() == "Bilinear" ? 1 : -1);
    if (const ps2::menu::Item *it = menu_find("aniso")) {
        const std::string v = it->current();
        ps2::g_options.aniso = (v == "On" || v == "on") ? 16 : std::atoi(v.c_str());
    }
    if (const ps2::menu::Item *it = menu_find("draw_distance"))
        ps2::g_options.draw_distance = it->current() == "Very Far" ? 2 : it->current() == "Far" ? 1 : 0;
    if (const ps2::menu::Item *it = menu_find("mtvu")) {
#ifdef __ANDROID__
        // Keep the dedicated VU1 thread on Android even if the row was toggled
        // Off; Master Mode needs it to hold 30 fps.
        (void)it;
        ps2::g_options.mtvu = true;
        env_unset("PS2_NO_VU_THREAD");
        ps2::menu::menu().set_value("recomp", "mtvu", "On");
#else
        ps2::g_options.mtvu = it->current() == "On";
        if (ps2::g_options.mtvu) env_unset("PS2_NO_VU_THREAD");
        else env_set("PS2_NO_VU_THREAD", "1");
#endif
    }
    if (const ps2::menu::Item *it = menu_find("hud_aspect")) {
        const std::string v = it->current();
        if (v == "Auto") env_unset("PS2_HUD_ASPECT");
        else if (v == "Off") env_set("PS2_HUD_ASPECT", "0");
        else if (v == "4:3") env_set("PS2_HUD_ASPECT", "1.0");
        else if (v == "16:9") env_set("PS2_HUD_ASPECT", "0.75");
        else if (v == "21:9") env_set("PS2_HUD_ASPECT", "0.571429");
        else if (v == "32:9") env_set("PS2_HUD_ASPECT", "0.375");
        ps2::refresh_hud_scale();
    }
    if (const ps2::menu::Item *it = menu_find("vsync")) ps2::set_vsync(it->current() == "On");
    if (const ps2::menu::Item *it = menu_find("fps")) {
        int cap = std::atoi(it->current().c_str());
        if (cap > 0) {
            if (ps2::g_options.vsync && g_display_hz > 0) cap = std::min(cap, g_display_hz);
            ps2::g_options.hz = cap;
            ps2::menu::menu().set_value("recomp", "fps", std::to_string(cap));
        }
    }
    if (const ps2::menu::Item *it = menu_find("hud_scale")) {
        if (it->current() == "Auto") env_unset("PS2_HUD_SCALE");
        else env_set("PS2_HUD_SCALE", it->current().c_str());
        ps2::refresh_hud_scale();
    }
    // Renderer/API changes need a new backend process. Apply the new choice to
    // the environment, persist it and ask the emulation thread to save a state
    // and hand control back to main(), which re-executes the game with
    // --load-state. Everything else in this menu applies live.
    const bool backend_changed = ps2::menu::apply_backend_now();
    ps2::menu::settings_save();
    if (backend_changed) {
        std::fprintf(stderr, "[menu] renderer/API changed; restarting with the state\n");
        ps2::request_restart(restart_state_path());
    }
}

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
#ifdef __ANDROID__
    // The activity may deliver a final surfaceChanged right after SDL creates
    // its window. Creating the Vulkan surface while the ANativeWindow is being
    // replaced makes Adreno return ERROR_NATIVE_WINDOW_IN_USE_KHR (and wgpu
    // aborts). Wait until the drawable size is stable and landscape.
    int last_w = 0, last_h = 0;
    for (int i = 0; i < 20; ++i) {
        SDL_PumpEvents();
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(g_window, &w, &h);
        if (w > 0 && w == last_w && h == last_h && w > h) break;
        last_w = w;
        last_h = h;
        SDL_Delay(10);
    }
#endif
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) return false;
    ps2::WindowTarget target;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    std::fprintf(stderr, "[window] attach drawable %dx%d\n", w, h);
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
    switch (info.subsystem) {
#if defined(SDL_VIDEO_DRIVER_X11)
    case SDL_SYSWM_X11:
        target.kind = ps2::WindowTarget::X11;
        target.display = info.info.x11.display;
        target.window = static_cast<std::uint64_t>(info.info.x11.window);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
    case SDL_SYSWM_WAYLAND:
        target.kind = ps2::WindowTarget::Wayland;
        target.display = info.info.wl.display;
        target.surface = info.info.wl.surface;
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
    case SDL_SYSWM_WINDOWS:
        target.kind = ps2::WindowTarget::Windows;
        target.display = info.info.win.hinstance;
        target.window = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(info.info.win.window));
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_ANDROID)
    case SDL_SYSWM_ANDROID:
        target.kind = ps2::WindowTarget::Android;
        target.surface = info.info.android.window;
        break;
#endif
    default: return false;
    }
    return ps2::attach_window(target);
}

std::uint8_t axis(SDL_GameController *pad, SDL_GameControllerAxis a) {
    const int v = SDL_GameControllerGetAxis(pad, a);
    return static_cast<std::uint8_t>(std::clamp((v + 32768) >> 8, 0, 255));
}

void rumble(int port) {
    static double last_strong[2] = {};
    static bool last_weak[2] = {};
    static Uint32 sent[2] = {};
    SDL_GameController *pad = g_pads[port];
    if (!pad) return;
    const std::uint16_t motors = ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint32 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    SDL_GameControllerRumble(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
}

// a new controller takes the first free port, the second one plugs in player 2
void open_pad(int device) {
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device);
    for (SDL_GameController *pad : g_pads)
        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) return;
    for (int port = 0; port < 2; ++port)
        if (!g_pads[port]) {
            g_pads[port] = SDL_GameControllerOpen(device);
            if (g_pads[port])
                std::fprintf(stderr, "[input] controller %d: %s\n", port, SDL_GameControllerName(g_pads[port]));
            else
                std::fprintf(stderr, "[input] controller %d: open failed (%s)\n", port, SDL_GetError());
            return;
        }
}

void poll_port(int port) {
    static bool plugged[2] = {};
    SDL_GameController *pad = g_pads[port];
    if (pad && !SDL_GameControllerGetAttached(pad)) {
        std::fprintf(stderr, "[input] controller %d disconnected\n", port);
        SDL_GameControllerClose(pad);
        g_pads[port] = pad = nullptr;
    }
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    if (port == 0) {
        const Uint8 *keys = SDL_GetKeyboardState(nullptr);
        for (const KeyBinding &b : kKeys)
            if (keys[b.key]) pressed |= b.button;
        // Opt-in diagnostic: pulse Start at emulated frames. Used to
        // reproduce FMV skip/transition bugs without a real controller.
        // PS2_TEST_START_FRAME accepts a comma-separated list.
        static const std::vector<unsigned long long> test_starts = [] {
            std::vector<unsigned long long> frames;
            const char *e = std::getenv("PS2_TEST_START_FRAME");
            while (e && *e) {
                char *end = nullptr;
                const unsigned long long f = std::strtoull(e, &end, 10);
                if (end == e) break;
                frames.push_back(f);
                e = end;
                while (*e == ',' || *e == ' ' || *e == ';') ++e;
            }
            return frames;
        }();
        static const unsigned long long test_hold = [] {
            const char *e = std::getenv("PS2_TEST_START_HOLD");
            return e ? std::strtoull(e, nullptr, 10) : 8ull;
        }();
        const unsigned long long frame = ps2::frame_count();
        for (const unsigned long long start : test_starts)
            if (frame >= start && frame < start + test_hold) pressed |= kStart;
        if (keys[SDL_SCANCODE_LEFT]) lx = 0x00;
        if (keys[SDL_SCANCODE_RIGHT]) lx = 0xFF;
        if (keys[SDL_SCANCODE_UP]) ly = 0x00;
        if (keys[SDL_SCANCODE_DOWN]) ly = 0xFF;
    }
    if (pad) {
        for (const PadBinding &b : kPadButtons)
            if (SDL_GameControllerGetButton(pad, b.button)) pressed |= b.mask;
        const auto trigger = [&](SDL_GameControllerAxis a, std::uint16_t bit, std::uint8_t &pressure) {
            const int v = SDL_GameControllerGetAxis(pad, a);
            if (v <= 2000 || (pressed & bit)) return;
            pressed |= bit;
            pressure = static_cast<std::uint8_t>(std::max(1, v * 255 / 32767));
        };
        trigger(SDL_CONTROLLER_AXIS_TRIGGERLEFT, kL2, l2);
        trigger(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, kR2, r2);
        if (lx == 0x80) lx = axis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        if (ly == 0x80) ly = axis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        rx = axis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
        ry = axis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
    }
    if (port == 0) {
        // Virtual on-screen buttons/sticks. Mask bits match the Button enum.
        pressed |= static_cast<std::uint16_t>(g_vpad_buttons.load(std::memory_order_relaxed) & 0xFFFFu);
        const std::uint8_t vlx = g_vpad_lx.load(std::memory_order_relaxed);
        const std::uint8_t vly = g_vpad_ly.load(std::memory_order_relaxed);
        const std::uint8_t vrx = g_vpad_rx.load(std::memory_order_relaxed);
        const std::uint8_t vry = g_vpad_ry.load(std::memory_order_relaxed);
        if (vlx != 0x80) lx = vlx;
        if (vly != 0x80) ly = vly;
        if (vrx != 0x80) rx = vrx;
        if (vry != 0x80) ry = vry;
    }
    // While the recomp menu is open it owns the controls: do not also feed the
    // game, or Square/arrows would scroll the Mode Select list underneath.
    static bool masked[2] = {};
    const bool menu_open = ps2::menu::menu().is_open();
    if (masked[port] != menu_open) {
        masked[port] = menu_open;
        std::fprintf(stderr, "[input] pad %d %s\n", port, menu_open ? "masked by recomp menu" : "released");
    }
    if (menu_open) {
        pressed = 0;
        l2 = r2 = 0xFF;
        lx = ly = rx = ry = 0x80;
    }
    rumble(port);
    static std::uint64_t last[2] = {~0ull, ~0ull};
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    if (ps2::g_options.invert_camera) {
        rx = static_cast<std::uint8_t>(255 - rx);
        ry = static_cast<std::uint8_t>(255 - ry);
    }
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

// Touch overlay buttons are merged into pad 0 as a raw button mask rather than
// SDL key/controller events, so the Recomp Settings hotkeys need their own
// edge detector. Mirror the physical controller bindings: Square opens the
// menu in Mode Select and closes it while open; Select+Start opens it in
// Master Mode; d-pad/L1/R1/Cross/Circle navigate/apply/back while it is open.
void poll_virtual_menu() {
    static std::uint32_t previous = 0;
    const std::uint32_t current = g_vpad_buttons.load(std::memory_order_relaxed) & 0xFFFFu;
    const std::uint32_t pressed = current & ~previous;
    previous = current;
    if (!pressed) return;
    auto &menu = ps2::menu::menu();
    constexpr std::uint32_t kCombo = kSelect | kStart;
    if (!menu.is_open()) {
        if ((pressed & kCombo) && (current & kCombo) == kCombo) {
            if (ps2::master_mode_active() && g_gpu_present) menu.open();
            return;
        }
        if ((pressed & kSquare) && ps2::mode_select_active() && g_gpu_present) {
            menu.open();
        }
        return;
    }
    if (pressed & kUp) menu.up();
    if (pressed & kDown) menu.down();
    if (pressed & kLeft) menu.left();
    if (pressed & kRight) menu.right();
    if (pressed & kL1) menu.prev_section();
    if (pressed & kR1) menu.next_section();
    if (pressed & kCross) menu.confirm();
    if (pressed & (kCircle | kSquare)) menu.back();
}

// The compositor can cap the window after SDL created the swapchain, leaving
// the wgpu surface taller/wider than the real drawable; every present is then
// rescaled by the compositor (a visible softening). Keep the surface on the
// actual pixel size.
static void sync_drawable_size() {
    if (!g_window) return;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
    static int lw = 0, lh = 0;
    if (pw <= 0 || ph <= 0 || (pw == lw && ph == lh)) return;
    lw = pw;
    lh = ph;
    std::fprintf(stderr, "[window] drawable now %dx%d\n", pw, ph);
    ps2::resize_window(static_cast<std::uint32_t>(pw), static_cast<std::uint32_t>(ph));
    refresh_internal_scale();
}

void poll() {
    auto &menu = ps2::menu::menu();
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) ps2::halt("window closed");
        if (e.type == SDL_APP_WILLENTERBACKGROUND || e.type == SDL_APP_DIDENTERBACKGROUND) {
#ifdef __ANDROID__
            // The SurfaceView's ANativeWindow is destroyed with the activity;
            // release the swapchain before Android tears it down, or Adreno
            // loses the whole Vulkan device on the next submit.
            g_app_paused.store(true);
            if (g_gpu_present) {
                ps2::detach_window();
                g_gpu_present = false;
                std::fprintf(stderr, "[window] background: surface detached\n");
            }
#endif
        }
        if (e.type == SDL_APP_WILLENTERFOREGROUND || e.type == SDL_APP_DIDENTERFOREGROUND) {
#ifdef __ANDROID__
            // Keep the game paused until the new ANativeWindow exists (the
            // resume event can arrive before the SurfaceView is recreated).
            g_need_reattach = true;
#endif
        }
        if (e.type == SDL_KEYDOWN) {
            const SDL_Scancode sc = e.key.keysym.scancode;
            bool handled = false;
            if (!e.key.repeat) {
                // Select+Start (Backspace+Return) opens the menu in Master Mode.
                // The normal A/Square button is not used there (the on-screen
                // hint was removed); in dev builds the combo still opens debug.
                if ((sc == SDL_SCANCODE_BACKSPACE || sc == SDL_SCANCODE_RETURN) && !menu.is_open()) {
                    const Uint8 *ks = SDL_GetKeyboardState(nullptr);
                    if (ks[SDL_SCANCODE_BACKSPACE] && ks[SDL_SCANCODE_RETURN]) {
                        if (ps2::master_mode_active()) {
                            if (g_gpu_present) menu.open();
                        } else {
#ifdef PS2_DEV_BUILD
                            menu.open_at("debug");
#endif
                        }
                        handled = true;
                    }
                }
                if (handled) continue;
#ifdef PS2_DEV_BUILD
                // F12: screenshot of the presented frame (no debug overlay).
                if (sc == SDL_SCANCODE_F12) {
                    std::error_code ec;
                    std::filesystem::create_directories("capturas", ec);
                    char path[256];
                    std::snprintf(path, sizeof path, "capturas/recomp_%llu.ppm",
                                  static_cast<unsigned long long>(ps2::frame_count()));
                    ps2::gs::gpu::request_screenshot(path);
                    std::fprintf(stderr, "[debug] screenshot -> %s\n", path);
                    handled = true;
                }
                if (handled) continue;
#endif
                if (sc == SDL_SCANCODE_ESCAPE) {
                    if (menu.is_open()) { menu.back(); handled = true; }
                } else if (sc == SDL_SCANCODE_A) {
                    // Square opens the settings menu in Mode Select and closes it
                    // while the menu is already open. The overlay is WebGPU-only;
                    // in Software mode never open an invisible menu and mask the
                    // pad (that made the joystick look dead).
                    if (menu.is_open()) { menu.back(); handled = true; }
                    else if (ps2::mode_select_active()) {
                        if (g_gpu_present) {
                            menu.open();
                        } else {
                            static bool warned = false;
                            if (!warned) {
                                warned = true;
                                std::fprintf(stderr, "[menu] overlay disabled by Graphic API=Software; use Auto/Vulkan\n");
                            }
                        }
                        handled = true;
                    }
                } else if (menu.is_open()) {
                    if (sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_W) { menu.up(); handled = true; }
                    else if (sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_S) { menu.down(); handled = true; }
                    else if (sc == SDL_SCANCODE_LEFT) { menu.left(); handled = true; }
                    else if (sc == SDL_SCANCODE_Q) { menu.prev_section(); handled = true; }
                    else if (sc == SDL_SCANCODE_E) { menu.next_section(); handled = true; }
                    else if (sc == SDL_SCANCODE_RIGHT) { menu.right(); handled = true; }
                    else if (sc == SDL_SCANCODE_X || sc == SDL_SCANCODE_Z || sc == SDL_SCANCODE_RETURN) { menu.confirm(); handled = true; }
                    else if (sc == SDL_SCANCODE_BACKSPACE) { menu.back(); handled = true; }
                }
            } else if (menu.is_open()) {
                handled = sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_LEFT ||
                          sc == SDL_SCANCODE_RIGHT || sc == SDL_SCANCODE_W || sc == SDL_SCANCODE_S ||
                          sc == SDL_SCANCODE_X || sc == SDL_SCANCODE_Z || sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_A ||
                          sc == SDL_SCANCODE_BACKSPACE || sc == SDL_SCANCODE_ESCAPE;
            }
            if (handled) continue;
        }
        if (e.type == SDL_CONTROLLERBUTTONDOWN) {
            // Select+Start together opens the menu in Master Mode (no hint).
            if ((e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK ||
                 e.cbutton.button == SDL_CONTROLLER_BUTTON_START) && !menu.is_open()) {
                SDL_GameController *pad = g_pads[0];
                if (pad && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK) &&
                    SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) {
                    if (ps2::master_mode_active()) {
                        if (g_gpu_present) menu.open();
                    } else {
#ifdef PS2_DEV_BUILD
                        menu.open_at("debug");
#endif
                    }
                    break;
                }
            }
            switch (e.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_X: {  // Square
                if (menu.is_open()) {
                    menu.back();
                } else if (ps2::mode_select_active()) {
                    if (g_gpu_present) {
                        menu.open();
                    } else {
                        static bool warned = false;
                        if (!warned) {
                            warned = true;
                            std::fprintf(stderr, "[menu] overlay disabled by Graphic API=Software; use Auto/Vulkan\n");
                        }
                    }
                }
                break;
            }
            case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                if (menu.is_open()) menu.prev_section();
                break;
            case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                if (menu.is_open()) menu.next_section();
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_UP:
                if (menu.is_open()) menu.up();
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                if (menu.is_open()) menu.down();
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                if (menu.is_open()) menu.left();
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                if (menu.is_open()) menu.right();
                break;
            case SDL_CONTROLLER_BUTTON_A:
                if (menu.is_open()) menu.confirm();
                break;
            case SDL_CONTROLLER_BUTTON_B:
                if (menu.is_open()) menu.back();
                break;
            default: break;
            }
        }
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F11 && !e.key.repeat) {
            const bool full = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
            SDL_SetWindowFullscreen(g_window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            SDL_ShowCursor(full ? SDL_ENABLE : SDL_DISABLE);
        }
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_MAXIMIZED ||
                                           e.window.event == SDL_WINDOWEVENT_RESTORED))
            apply_window_aspect(e.window.event == SDL_WINDOWEVENT_RESTORED);
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && g_gpu_present) {
            publish_device_aspect();
            ps2::apply_fov();
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(g_window, &w, &h);
            ps2::resize_window(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
            refresh_internal_scale();
            // Do not force the window back to the configured aspect here: the
            // presenter already letterboxes/pillarboxes, and growing the height
            // to match the width made the surface taller than the desktop. That
            // oversized surface is what corrupted the >1080p output.
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED)
            for (SDL_GameController *&pad : g_pads)
                if (pad && e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
                    SDL_GameControllerClose(pad);
                    pad = nullptr;
                }
    }
#ifdef __ANDROID__
    if (g_need_reattach && !g_gpu_present && !std::getenv("PS2_SDL_RENDERER") &&
        !std::getenv("PS2_PRESENT_SOFTWARE")) {
        SDL_SysWMinfo reconnect;
        SDL_VERSION(&reconnect.version);
        if (SDL_GetWindowWMInfo(g_window, &reconnect) && reconnect.info.android.window) {
            g_gpu_present = attach_gpu();
            if (g_gpu_present) {
                refresh_internal_scale();
                g_need_reattach = false;
                g_app_paused.store(false);
                std::fprintf(stderr, "[window] foreground: surface reattached\n");
            }
        }
    }
#endif
    // If the game leaves Mode Select while the menu is open (for example after
    // an auto-transition), close it and release the masked controls.
    if (menu.is_open() && !menu.debug_mode() && !ps2::recomp_menu_available()) menu.close();
    // Hotplug watchdog: some drivers drop the controller without delivering a
    // removal event. Re-scan once a second so the pad cannot stay dead.
    static Uint32 last_pad_scan = 0;
    const Uint32 now = SDL_GetTicks();
    if (now - last_pad_scan >= 1000) {
        last_pad_scan = now;
        for (SDL_GameController *&pad : g_pads)
            if (pad && !SDL_GameControllerGetAttached(pad)) {
                SDL_GameControllerClose(pad);
                pad = nullptr;
            }
        if (!g_pads[0])
            for (int i = 0; i < SDL_NumJoysticks(); ++i)
                if (SDL_IsGameController(i)) {
                    open_pad(i);
                    if (g_pads[0]) break;
                }
    }
    poll_virtual_menu();
    poll_port(0);
    poll_port(1);
    sync_drawable_size();
#ifdef __ANDROID__
    // External diagnostic trigger for headless tests: writing a target path
    // into files/save_state.req asks the emulation loop for a save state.
    {
        static std::chrono::steady_clock::time_point last_check{};
        const auto now_check = std::chrono::steady_clock::now();
        if (last_check.time_since_epoch().count() == 0 || now_check - last_check >= std::chrono::milliseconds(200)) {
            last_check = now_check;
            const std::filesystem::path dir = std::filesystem::path(ps2::menu::settings_path()).parent_path();
            const std::filesystem::path req = dir / "save_state.req";
            std::error_code ec;
            if (std::filesystem::exists(req, ec)) {
                std::string target;
                if (std::FILE *f = std::fopen(req.string().c_str(), "r")) {
                    char buf[512] = {};
                    if (std::fgets(buf, sizeof buf, f)) target = buf;
                    std::fclose(f);
                }
                while (!target.empty() && (target.back() == '\n' || target.back() == '\r' || target.back() == ' '))
                    target.pop_back();
                std::filesystem::remove(req, ec);
                if (target.empty()) target = (dir / "states" / "training.ps2").string();
                if (const auto parent = std::filesystem::path(target).parent_path(); !parent.empty())
                    std::filesystem::create_directories(parent, ec);
                ps2::request_save_state(target);
                std::fprintf(stderr, "[menu] save state requested -> %s\n", target.c_str());
            }
        }
    }
#endif
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    if (w != g_tex_w || h != g_tex_h) {
        if (g_texture) SDL_DestroyTexture(g_texture);
        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        SDL_RenderSetLogicalSize(g_renderer, static_cast<int>(w), static_cast<int>(w) * (ps2::g_options.widescreen ? 9 : 3) / (ps2::g_options.widescreen ? 16 : 4));
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    SDL_RenderPresent(g_renderer);
}

void present() {
    // --hz is the screen presentation rate; --fps is the emulated vblank/game
    // rate. When hz is lower than fps, skip presents and let the monitor keep
    // showing the last image.
    if (ps2::g_options.hz > 0 && ps2::g_options.hz < g_display_hz) {
        static std::uint64_t last = 0;
        const std::uint64_t frequency = SDL_GetPerformanceFrequency();
        const std::uint64_t now = SDL_GetPerformanceCounter();
        const std::uint64_t period = frequency / static_cast<std::uint64_t>(ps2::g_options.hz);
        if (last && now - last < period) return;
        last = now;
    }
    const bool interp = ps2::g_options.interpolate;
    const int mode = interp ? (ps2::game_frame_new() ? 1 : 2) : 0;
    if (g_gpu_present) {
        ps2::present_frame(mode);
        g_presents.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) {
        show_pixels(g_pixels.data(), w, h);
        g_presents.fetch_add(1, std::memory_order_relaxed);
    }
}

constexpr Uint32 kAudioBytesPerMs = 48 * 4;

void pace() {
    if (ps2::g_options.fps < 0) return;  // unlocked: run as fast as the host can
    const int target = ps2::g_options.pal ? 50 : 60;
    if (target <= 0) return;
    // Pace the logical vblank (and therefore the presents) at the native rate.
    // The old audio-only path allowed the emulation to run in bursts until
    // 80 ms of sound was queued, which made the render thread present two or
    // three frames back-to-back and then wait ~20 ms: the 1% low showed ~23 FPS
    // even though the average was 60. Sleeping the remaining time every vblank
    // keeps the cadence stable; the audio queue is only an underrun guard.
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    std::uint64_t period = frequency / static_cast<std::uint64_t>(target);
#ifdef __ANDROID__
    // Run NTSC fields at the real display refresh (the panel's 60 Hz mode is
    // 59.93 Hz on this device). Over time the 60.000 Hz constant drifted
    // against the compositor, forcing one awkward 16/50 ms presentation every
    // few seconds on 30 fps content. The 0.1% difference matches NTSC anyway.
    if (target == 60) {
        const double vsync_ms = ps2_vsync_period_ms();
        if (vsync_ms > 10.0 && vsync_ms < 25.0) {
            const double ticks = vsync_ms * 1e-3 * static_cast<double>(frequency);
            if (ticks > 1.0) period = static_cast<std::uint64_t>(ticks + 0.5);
        }
    }
#endif
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (!g_last) {
        g_last = now;
    } else if (now - g_last < period) {
        const std::uint64_t remain = period - (now - g_last);
        SDL_Delay(static_cast<Uint32>((remain * 1000u + frequency - 1u) / frequency));
        g_last += period;
    } else if (now - g_last > period * 2u) {
        g_last = now;  // long stall (load/state): do not accumulate a backlog
    } else {
        g_last += period;
    }
    if (g_audio) {
        // Keep a small safety margin against audio underruns. This no longer
        // drives the frame cadence, only the maximum queue depth.
        while (SDL_GetQueuedAudioSize(g_audio) > 60 * kAudioBytesPerMs) SDL_Delay(1);
    }
}

double process_cpu_seconds() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0.0;
    auto ticks = [](const FILETIME &t) {
        ULARGE_INTEGER v;
        v.LowPart = t.dwLowDateTime;
        v.HighPart = t.dwHighDateTime;
        return v.QuadPart;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double system_cpu_percent() {
#if defined(__ANDROID__)
    // Android 14+ denies /proc/stat to apps. The cpuidle counters in sysfs are
    // world-readable and give the time each CPU spent idle (microseconds), so
    // device CPU% = 100 * (1 - idle / (wall * cpus)).
    static unsigned long long last_idle_us = 0;
    static std::uint64_t last_wall_us = 0;
    static int last_cpus = 0;
    static double last_pct = 0.0;
    unsigned long long idle_us = 0;
    int cpus = 0;
    if (DIR *dir = opendir("/sys/devices/system/cpu")) {
        while (dirent *e = readdir(dir)) {
            const char *name = e->d_name;
            if (std::strncmp(name, "cpu", 3) != 0 || name[3] < '0' || name[3] > '9') continue;
            bool any = false;
            for (int st = 0; st < 16; ++st) {
                char path[256];
                std::snprintf(path, sizeof path, "/sys/devices/system/cpu/%s/cpuidle/state%d/time", name, st);
                std::FILE *f = std::fopen(path, "r");
                if (!f) break;
                unsigned long long v = 0;
                if (std::fscanf(f, "%llu", &v) == 1) { idle_us += v; any = true; }
                std::fclose(f);
            }
            if (any) ++cpus;
        }
        closedir(dir);
    }
    const auto now_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if (cpus > 0 && last_wall_us && now_us > last_wall_us && cpus == last_cpus) {
        const double wall = static_cast<double>(now_us - last_wall_us);
        const double idle = idle_us >= last_idle_us ? static_cast<double>(idle_us - last_idle_us) : 0.0;
        const double cap = wall * static_cast<double>(cpus);
        last_pct = cap > 0.0 ? std::clamp(1.0 - idle / cap, 0.0, 1.0) * 100.0 : 0.0;
    }
    last_idle_us = idle_us;
    last_wall_us = now_us;
    last_cpus = cpus;
    return last_pct;
#elif defined(_WIN32)
    static unsigned long long last_total = 0, last_idle = 0;
    FILETIME idle_ft{}, kernel_ft{}, user_ft{};
    if (!GetSystemTimes(&idle_ft, &kernel_ft, &user_ft)) return 0.0;
    auto ticks = [](const FILETIME &t) {
        ULARGE_INTEGER v;
        v.LowPart = t.dwLowDateTime;
        v.HighPart = t.dwHighDateTime;
        return v.QuadPart;
    };
    const unsigned long long total = ticks(kernel_ft) + ticks(user_ft);
    const unsigned long long idle = ticks(idle_ft);
    const unsigned long long dt = total - last_total, di = idle - last_idle;
    last_total = total; last_idle = idle;
    return dt ? 100.0 * static_cast<double>(dt - di) / static_cast<double>(dt) : 0.0;
#else
    static unsigned long long last_total = 0, last_idle = 0;
    unsigned long long total = 0, idle = 0;
    if (std::FILE *f = std::fopen("/proc/stat", "r")) {
        char line[256] = {};
        if (std::fgets(line, sizeof line, f)) {
            unsigned long long v[10] = {};
            std::sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                        &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]);
            for (int i = 0; i < 10; ++i) total += v[i];
            idle = v[3] + v[4];
        }
        std::fclose(f);
    }
    const unsigned long long dt = total - last_total, di = idle - last_idle;
    last_total = total; last_idle = idle;
    return dt ? 100.0 * static_cast<double>(dt - di) / static_cast<double>(dt) : 0.0;
#endif
}

double system_gpu_percent() {
#ifdef _WIN32
    return 0.0;  // GPU busy time is not read from Windows in this build
#else
    auto read_percent = [](const char *path, double &out) {
        std::FILE *f = std::fopen(path, "r");
        if (!f) return false;
        int v = 0;
        const bool ok = std::fscanf(f, "%d", &v) == 1;
        std::fclose(f);
        if (!ok) return false;
        out = static_cast<double>(std::clamp(v, 0, 100));
        return true;
    };
    double v = 0.0;
#ifdef __ANDROID__
    // Adreno exposes the GPU busy percentage through KGSL, e.g. "95 %".
    if (read_percent("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", v)) return v;
    if (read_percent("/sys/kernel/gpu/gpu_busy", v)) return v;
#endif
    for (int i = 0; i < 4; ++i) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/class/drm/card%d/device/gpu_busy_percent", i);
        if (read_percent(path, v)) return v;
    }
    return 0.0;
#endif
}

// Device-wide RAM from /proc/meminfo (MemTotal and MemAvailable). Returns false
// when the file cannot be parsed. Values are MiB.
bool system_ram_mb(double &used_mb, double &total_mb) {
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms)) return false;
    total_mb = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0);
    used_mb = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / (1024.0 * 1024.0);
    return true;
#else
    unsigned long long total_kb = 0, avail_kb = 0, free_kb = 0;
    std::FILE *f = std::fopen("/proc/meminfo", "r");
    if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long v = 0;
        if (std::sscanf(line, "MemTotal: %llu kB", &v) == 1) total_kb = v;
        else if (std::sscanf(line, "MemAvailable: %llu kB", &v) == 1) avail_kb = v;
        else if (std::sscanf(line, "MemFree: %llu kB", &v) == 1) free_kb = v;
    }
    std::fclose(f);
    if (!total_kb) return false;
    if (!avail_kb) avail_kb = free_kb;
    total_mb = static_cast<double>(total_kb) / 1024.0;
    used_mb = static_cast<double>(total_kb > avail_kb ? total_kb - avail_kb : 0) / 1024.0;
    return true;
#endif
}

double pid_resident_mb(long pid) {
#ifdef _WIN32
    (void)pid;
    return 0.0;
#else
    if (pid <= 0) return 0.0;
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%ld/statm", pid);
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen(path, "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
#endif
}

double resident_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    return 0.0;
#else
    return pid_resident_mb(static_cast<long>(getpid()));
#endif
}

double gsdx_resident_mb() {
#ifndef _WIN32
    return pid_resident_mb(ps2_gsdx_child_pid());
#else
    return 0.0;
#endif
}

// Average current CPU clock in GHz across the readable cpufreq entries.
// Android exposes scaling_cur_freq for all clusters; thermal/power-saver
// changes are visible here immediately.
double cpu_clock_ghz() {
#ifndef _WIN32
    double sum_khz = 0.0;
    int count = 0;
    for (int cpu = 0; cpu < 16; ++cpu) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
        std::FILE *f = std::fopen(path, "r");
        if (!f) continue;
        long khz = 0;
        if (std::fscanf(f, "%ld", &khz) == 1 && khz > 0) {
            sum_khz += static_cast<double>(khz);
            ++count;
        }
        std::fclose(f);
    }
    return count ? (sum_khz / static_cast<double>(count)) / 1e6 : 0.0;
#else
    return 0.0;
#endif
}

void show_speed() {
    // In threaded mode the render/present path calls this too; serialize it
    // with on_vblank and with the JNI overlay reader's producer.
    std::lock_guard<std::mutex> speed_lock(g_speed_mutex);
    static std::uint64_t start = 0, frames = 0;
    static double cpu_start = 0.0, gpu_start = 0.0;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (!start) {
        start = now;
        cpu_start = process_cpu_seconds();
        gpu_start = ps2::gpu_busy_ms();
    }
    ++frames;
    const double seconds = static_cast<double>(now - start) / static_cast<double>(SDL_GetPerformanceFrequency());
    if (seconds < 1.0) return;
    const double cpu = process_cpu_seconds(), gpu = ps2::gpu_busy_ms();
    char title[768];
    const double queued = g_audio ? SDL_GetQueuedAudioSize(g_audio) / static_cast<double>(kAudioBytesPerMs) : 0.0;
    static unsigned long long scene_last = 0;
    static double vu_last = 0.0;
    const unsigned long long scene_total = ps2_scene_updates();
    const double scene = static_cast<double>(scene_total - scene_last) / seconds;
    scene_last = scene_total;
    const double vu_total = ps2::vu_thread_idle_ms();
    const double vu_idle = (vu_total - vu_last) / (seconds * 10.0);
    vu_last = vu_total;
    (void)scene; (void)vu_idle; (void)queued;
    int win_w = 0, win_h = 0;
    SDL_GetWindowSize(g_window, &win_w, &win_h);
    const std::uint32_t iscale = ps2::internal_scale();
    const std::uint32_t pres_w = ps2::present_width();
    const std::uint32_t pres_h = ps2::present_height();
    const int cfg_w = ps2::g_options.out_width > 0 ? ps2::g_options.out_width : win_w;
    const int cfg_h = ps2::g_options.out_height > 0 ? ps2::g_options.out_height : win_h;
    const std::uint32_t iw = ps2::internal_width();
    const std::uint32_t ih = ps2::internal_height();
    const double render_fps = static_cast<double>(g_presents.exchange(0, std::memory_order_relaxed)) / seconds;
    static unsigned long long logic_last = 0;
    const unsigned long long logic_total = ps2::logic_updates();
    const double logic_fps = static_cast<double>(logic_total - logic_last) / seconds;
    logic_last = logic_total;
    const double frame_ms = render_fps > 0.0 ? 1000.0 / render_fps : 0.0;
    const double process_cpu = std::max(0.0, (cpu - cpu_start) / seconds * 100.0);
    const double gs_busy = std::max(0.0, (gpu - gpu_start) / (seconds * 10.0));
    const double ram_mb = resident_mb();
    const double cpu_ghz = cpu_clock_ghz();
    char cpu_ghz_text[32] = {};
    if (cpu_ghz > 0.0) std::snprintf(cpu_ghz_text, sizeof cpu_ghz_text, " @ %.2f GHz", cpu_ghz);
    const double gsdx_ram_mb = gsdx_resident_mb();
    const double game_ram_mb = ram_mb + gsdx_ram_mb;
    const unsigned long long vu_aot_hits = ps2::vu::aot_hits();
    const unsigned long long vu_aot_misses = ps2::vu::aot_misses();
    const unsigned long long vu_interp = ps2::vu::interpreted_calls();
    const double vu_aot_pct = (vu_aot_hits + vu_aot_misses) ? 100.0 * static_cast<double>(vu_aot_hits) / static_cast<double>(vu_aot_hits + vu_aot_misses) : 0.0;
    const double sys_cpu = system_cpu_percent();
    const double sys_gpu = system_gpu_percent();
    double dev_ram_used = 0.0, dev_ram_total = 0.0;
    const bool have_dev_ram = system_ram_mb(dev_ram_used, dev_ram_total);
    const bool use_gsdx = ps2::gs::gsdx_ipc::active();
    const int gsdx_up = ps2::gs::gsdx_ipc::active_upscale();
    const unsigned disp_scale = gsdx_up > 0 ? static_cast<unsigned>(gsdx_up) : iscale;
    std::snprintf(title, sizeof title,
                  "FPS Render %.1f | FPS Logica %.1f | Frame Time %.1f ms | Hz %d | Uso CPU EE %.0f%% | Uso GPU GS %.0f%% | Uso RAM jogo %.0f MB (CPU %.0f + GSdx %.0f) | Uso CPU real %.0f%%%s | Uso GPU real %.0f%% | RAM dispositivo %.0f/%.0f MB | VU1 AOT %.1f%% (%llu hits / %llu misses / %llu interp) | Janela %dx%d | Resolucao apresentada %ux%u | Resolucao configurada %dx%d | Resolucao interna %ux%u | Supersampling %ux",
                  render_fps, logic_fps, frame_ms, g_display_hz,
                  process_cpu, gs_busy, game_ram_mb, ram_mb, gsdx_ram_mb, sys_cpu, cpu_ghz_text, sys_gpu,
                  have_dev_ram ? dev_ram_used : 0.0, have_dev_ram ? dev_ram_total : 0.0,
                  vu_aot_pct, vu_aot_hits, vu_aot_misses, vu_interp,
                  win_w, win_h, pres_w, pres_h, cfg_w, cfg_h, iw, ih, disp_scale);
    SDL_SetWindowTitle(g_window, title);
    if (std::getenv("PS2_STATS")) std::fprintf(stderr, "[stats] %s\n", title);
    {
        const unsigned out_w = pres_w ? pres_w : iw;
        const unsigned out_h = pres_h ? pres_h : ih;
        char perf[480];
        std::snprintf(perf, sizeof perf,
                      "FPS %.1f / %.1f logica\nFrame %.1f ms | CPU %.0f%%%s | GPU %.0f%%\nRAM jogo %.0f MB (CPU %.0f + GSdx %.0f)\nRAM disp %.0f/%.0f MB\n%s %ux%u @%ux",
                      render_fps, logic_fps, frame_ms, sys_cpu, cpu_ghz_text, sys_gpu,
                      game_ram_mb, ram_mb, gsdx_ram_mb,
                      have_dev_ram ? dev_ram_used : 0.0, have_dev_ram ? dev_ram_total : 0.0,
                      use_gsdx ? "GSdx" : "WebGPU", out_w, out_h, disp_scale);
        std::lock_guard<std::mutex> lock(g_perf_mutex);
        g_perf_text = perf;
    }
    start = now;
    frames = 0;
    cpu_start = cpu;
    gpu_start = gpu;
}

void on_vblank() {
    while (g_app_paused.load()) SDL_Delay(10);
    show_speed();
    poll();
    present();
    pace();
}

void queue_audio(const std::int16_t *samples, std::size_t frames) {
    if (SDL_GetQueuedAudioSize(g_audio) > 500 * kAudioBytesPerMs) return;
    SDL_QueueAudio(g_audio, samples, static_cast<Uint32>(frames * 4));
}

}

#ifdef __ANDROID__
// Defined in runtime/src/gs/gpu/gpu.cpp: records the display vsync timestamp
// reported by MainActivity's Choreographer callback, and returns the measured
// display refresh period in ms (0 when not available yet).
extern "C" void ps2_note_vsync(long long frame_time_nanos);

extern "C" JNIEXPORT void JNICALL
Java_com_nun5_recomp_MainActivity_nativeVsync(JNIEnv *, jclass, jlong frameTimeNanos) {
    ps2_note_vsync(static_cast<long long>(frameTimeNanos));
}

// Called by MainActivity's overlay TextView every ~300 ms. Returns the compact
// performance text refreshed once per second by show_speed(); null hides it.
extern "C" JNIEXPORT jstring JNICALL
Java_com_nun5_recomp_MainActivity_nativePerf(JNIEnv *env, jclass) {
    if (const char *ov = std::getenv("PS2_OVERLAY")) {
        if (std::strcmp(ov, "0") == 0 || std::strcmp(ov, "off") == 0 || std::strcmp(ov, "false") == 0)
            return nullptr;
    }
    std::string text;
    {
        std::lock_guard<std::mutex> lock(g_perf_mutex);
        text = g_perf_text;
    }
    if (text.empty()) return nullptr;
    return env->NewStringUTF(text.c_str());
}

// Called by TouchControlsView whenever a touch button/stick changes. Buttons
// use the port-0 Button masks; axes are 0..255 with 0x80 centered.
extern "C" JNIEXPORT void JNICALL
Java_com_nun5_recomp_MainActivity_nativeVirtualPad(JNIEnv *, jclass, jint buttons, jint lx, jint ly, jint rx, jint ry) {
    auto clamp8 = [](jint v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
    };
    g_vpad_buttons.store(static_cast<std::uint32_t>(buttons), std::memory_order_relaxed);
    g_vpad_lx.store(clamp8(lx), std::memory_order_relaxed);
    g_vpad_ly.store(clamp8(ly), std::memory_order_relaxed);
    g_vpad_rx.store(clamp8(rx), std::memory_order_relaxed);
    g_vpad_ry.store(clamp8(ry), std::memory_order_relaxed);
}
#endif

static bool create_game_window(bool fullscreen, int win_w, int win_h, bool exact, bool borderless) {
    // The initial size comes from Display Settings > Resolution; the window
    // can still be maximized/resized, but that does not change the internal
    // raster scale (which stays fixed by the Resolution setting).
#ifdef __ANDROID__
    // Android's video backend only has one fullscreen window. Do not mark it
    // resizable: SDL then requests a fixed landscape orientation instead of
    // FULL_USER, which would rotate the device and recreate the surface (the
    // new ANativeWindow cannot be used by the Vulkan surface created earlier).
    // More important: SDL defaults a plain window to OPENGL on Android, which
    // creates an EGL surface on the ANativeWindow and makes the later
    // vkCreateAndroidSurfaceKHR fail with ERROR_NATIVE_WINDOW_IN_USE_KHR.
    // SDL_WINDOW_VULKAN disables that default; wgpu owns the surface.
    const Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_ALLOW_HIGHDPI;
#else
    const Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
#endif
    g_window = SDL_CreateWindow("ps2-web-recomp", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, win_w, win_h, flags);
    if (!g_window) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    if (fullscreen) {
        // An explicit --resolution asks for that exact mode: a desktop-fullscreen
        // window gets the *logical* desktop size on scaled displays, and the
        // compositor then upscales our buffer (blurry output).
        if (exact && !borderless) {
            SDL_DisplayMode mode{};
            mode.w = win_w;
            mode.h = win_h;
            mode.refresh_rate = 0;
            mode.format = SDL_PIXELFORMAT_RGBA8888;
            if (SDL_SetWindowDisplayMode(g_window, &mode) != 0)
                std::fprintf(stderr, "[window] %dx%d mode unavailable (%s), using desktop size\n", win_w, win_h, SDL_GetError());
        }
        SDL_SetWindowFullscreen(g_window, (exact && !borderless) ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_FULLSCREEN_DESKTOP);
    }
    return true;
}

static bool drawable_size(int &pw, int &ph) {
    pw = ph = 0;
    if (!g_window) return false;
    SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
    return pw > 0 && ph > 0;
}

static void close_game_window() {
    if (!g_window) return;
    SDL_DestroyWindow(g_window);
    g_window = nullptr;
}

bool open_window(bool fullscreen, bool borderless) {
#ifdef __ANDROID__
    // Fixed landscape: the only window is the activity surface, so a rotation
    // would destroy the ANativeWindow under the Vulkan swapchain.
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    const bool exact = ps2::g_options.out_width > 0 && ps2::g_options.out_height > 0;
    int win_w = ps2::g_options.window_width > 0 ? ps2::g_options.window_width
              : ps2::g_options.out_width > 0 ? ps2::g_options.out_width
              : (ps2::g_options.widescreen ? 1280 : 960);
    int win_h = ps2::g_options.window_height > 0 ? ps2::g_options.window_height
              : ps2::g_options.out_height > 0 ? ps2::g_options.out_height
              : 720;
    if (!fullscreen && win_w > 0) {
        const float aspect = selected_aspect();
        win_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(win_w) / aspect)));
        clamp_window_to_display(win_w, win_h, 0);
    }
    const int tol = 4;
    const auto fits = [&](int pw, int ph) { return std::abs(pw - win_w) <= tol && std::abs(ph - win_h) <= tol; };
    if (!create_game_window(fullscreen, win_w, win_h, exact, borderless)) return false;
    apply_window_aspect(false);
    {
        // The drawable is what the compositor will show 1:1; use it (not the
        // requested resolution) to pick the internal raster scale. If the
        // compositor capped a windowed surface, resize the window to the
        // drawable instead of leaving a larger (corrupt) surface behind.
        int pw = 0, ph = 0;
        drawable_size(pw, ph);
        int lw = 0, lh = 0;
        SDL_GetWindowSize(g_window, &lw, &lh);
        if (!fullscreen && lw > 0 && lh > 0 && (lw < win_w || lh < win_h)) {
            SDL_SetWindowSize(g_window, lw, lh);
            apply_window_aspect(false);
            drawable_size(pw, ph);
        }
        if (pw > 0 && ph > 0) {
            if (exact && !fits(pw, ph)) {
                std::fprintf(stderr,
                             "[window] asked for %dx%d, drawable is %dx%d -- the compositor capped it\n"
                             "         (the surface cannot be larger than the desktop's logical size;\n"
                             "          with desktop scaling >100%% that is why resolutions look the same).\n"
                             "         a window also cannot be taller than the desktop work area,\n"
                             "         so 4k needs --fullscreen (which switches the output mode).\n",
                             win_w, win_h, pw, ph);
            }
            std::fprintf(stderr, "[window] driver %s, drawable %dx%d (requested %dx%d)\n",
                         SDL_GetCurrentVideoDriver(), pw, ph, win_w, win_h);
        }
    }
    SDL_DisplayMode dm{};
    if (SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(g_window), &dm) == 0 && dm.refresh_rate > 0)
        g_display_hz = dm.refresh_rate;
    publish_device_aspect();
    ps2::apply_fov();
    if (ps2::g_options.hz <= 0)
        ps2::g_options.hz = ps2::retime_enabled() ? g_display_hz : 30;
    // V-Sync On caps to the monitor; V-Sync Off may present faster than it.
    if (ps2::g_options.vsync && g_display_hz > 0 && ps2::g_options.hz > g_display_hz)
        ps2::g_options.hz = g_display_hz;
    ps2::g_options.hz = std::max(30, std::min(ps2::g_options.hz, 240));
    std::fprintf(stderr, "[window] display %d Hz, presentation cap %d Hz\n", g_display_hz, ps2::g_options.hz);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audio) {
        SDL_PauseAudioDevice(g_audio, 0);
        ps2::set_audio_sink(queue_audio);
    }
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i)) open_pad(i);
    if (fullscreen) SDL_ShowCursor(SDL_DISABLE);

    auto &menu = ps2::menu::menu();
    // Only X/Apply commits and writes game_settings.ini. on_close intentionally
    // does not save: closing discards the staged values.
    menu.on_change = nullptr;
    menu.on_apply = [](const ps2::menu::Item &item) {
        if (item.id == "dbg_info") {
            std::fprintf(stderr, "[debug] frame %llu | interno %ux%u (%ux) | janela %dx%d | fps %d\n",
                         static_cast<unsigned long long>(ps2::frame_count()),
                         ps2::internal_width(), ps2::internal_height(), ps2::internal_scale(),
                         ps2::present_width(), ps2::present_height(), ps2::g_options.fps);
            return;
        }
        if (item.id == "dbg_save" || item.id == "save_state") {
            const std::filesystem::path path(state_file_path());
            std::error_code ec;
            if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
            ps2::request_save_state(path.string());
            std::fprintf(stderr, "[menu] save state requested -> %s\n", path.string().c_str());
            return;
        }
        if (item.id == "dbg_shot") {
            std::error_code ec;
            std::filesystem::create_directories("capturas", ec);
            char path[256];
            std::snprintf(path, sizeof path, "capturas/recomp_%llu.ppm",
                          static_cast<unsigned long long>(ps2::frame_count()));
            ps2::gs::gpu::request_screenshot(path);
            std::fprintf(stderr, "[debug] screenshot -> %s\n", path);
            return;
        }
        if (item.id == "load_state" || item.id == "dbg_load") {
            const std::string path = state_file_path();
            ps2::request_load_state(path);
            std::fprintf(stderr, "[menu] load state requested <- %s\n", path.c_str());
            return;
        }
        if (item.id == "exit_game") {
            SDL_MessageBoxButtonData buttons[2] = {
                {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "Sair do jogo"},
                {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 1, "Cancelar"},
            };
            SDL_MessageBoxData box = {};
            box.flags = SDL_MESSAGEBOX_WARNING;
            box.window = g_window;
            box.title = "Recomp Settings";
            box.message = "Deseja realmente sair do jogo?";
            box.numbuttons = 2;
            box.buttons = buttons;
            int choice = 1;
            if (SDL_ShowMessageBox(&box, &choice) == 0 && choice == 0) {
                std::fprintf(stderr, "[menu] exit game confirmed\n");
                ps2::halt("exit game");
            } else {
                std::fprintf(stderr, "[menu] exit game cancelled\n");
            }
            return;
        }
        apply_menu_all();
    };
    menu.on_close = nullptr;
#ifdef PS2_DEV_BUILD
    // ---- debug menu (Select+Start) ----------------------------------------
    {
        ps2::menu::Section dbg;
        dbg.id = "debug";
        dbg.title = "DEBUG";
        dbg.items = {
            {"dbg_info", "Info", {"Press X"}, 0, "Imprime frame/escala/FPS no terminal"},
            {"dbg_save", "Salvar estado", {"Press X"}, 0, "Grava states/naruto.ps2"},
            {"dbg_load", "Carregar estado", {"Press X"}, 0, "Carrega states/naruto.ps2"},
            {"dbg_shot", "Captura de tela", {"Press X"}, 0, "Salva o frame apresentado em capturas/"},
            {"dbg_shadow", "Shadow fade", {"Desligado", "Ligado"}, 0, "Descarta a sombra do NPC enquanto o corpo esta em fade"},
            {"dbg_outline", "Auto-sombra (alpha)", {"Cheio", "44", "32", "24"}, 0, "Limita o alpha do passe de auto-sombra (some o preto, sombra mais suave)"},
            {"dbg_alpha", "Alpha test", {"Padrao", "ATST=NEVER", "So no fade", "So sem textura"}, 3, "0=legado, 1=todos ATST=NEVER, 2=so no fade, 3=so sem textura (padrao)"},
        };
        menu.add_section(dbg);
    }
#endif
    menu.on_change = [](const ps2::menu::Item &item) {
#ifdef PS2_DEV_BUILD
        if (item.id == "dbg_shadow") ps2::gs::gpu::set_shadow_fade(item.value != 0);
        else if (item.id == "dbg_outline")
            ps2::gs::gpu::set_outline_alpha(item.value == 1 ? 44u : item.value == 2 ? 32u : item.value == 3 ? 24u : 0u);
        else if (item.id == "dbg_alpha")
            ps2::gs::gpu::set_alpha_test(item.value == 0 ? 0u : item.value == 1 ? 3u : item.value == 2 ? 4u : 5u);
#else
        (void)item;
#endif
    };
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
    // Keep the configured Resolution in the menu; the drawable may be smaller
    // only when the desktop cannot physically fit the window.
    const unsigned cfg_w = ps2::g_options.out_width > 0 ? static_cast<unsigned>(ps2::g_options.out_width) : static_cast<unsigned>(pw);
    const unsigned cfg_h = ps2::g_options.out_height > 0 ? static_cast<unsigned>(ps2::g_options.out_height) : static_cast<unsigned>(ph);
    ps2::menu::settings_sync_runtime(cfg_w, cfg_h, fullscreen, borderless);
#ifdef PS2_DEV_BUILD
    if (std::getenv("PS2_DEBUG_MENU")) menu.open_at("debug");
#endif
    return true;
}

int run_window(const std::function<int()> &emulate) {
    ps2::init_graphics();
    refresh_internal_scale();
    g_gpu_present = std::getenv("PS2_PRESENT_SOFTWARE") ? false : attach_gpu();
    std::fprintf(stderr, "[window] %s\n", g_gpu_present ? "presenting through WebGPU" : "presenting through SDL");
    if (!g_gpu_present && std::getenv("PS2_PRESENT_SOFTWARE"))
        std::fprintf(stderr, "[menu] Graphic API=Software disables the Recomp Settings overlay; use Auto/Vulkan to open it\n");
    if (!g_gpu_present && !create_renderer()) return 1;
    const bool threads = !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") &&
                         (ps2::g_options.frames_dir.empty() || std::getenv("PS2_FORCE_THREADS") != nullptr);
    std::fprintf(stderr, "[threads] threaded=%d frames_dir=%zu force=%d\n", threads ? 1 : 0,
                 ps2::g_options.frames_dir.size(), std::getenv("PS2_FORCE_THREADS") ? 1 : 0);
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        return emulate();
    }
    ps2::g_options.on_vblank = [] {
        int target = ps2::g_options.fps > 0 ? ps2::g_options.fps : ps2::g_options.hz;
        if (ps2::g_options.hz > 0) target = std::min(target, ps2::g_options.hz);
        target = std::max(target, 30);
        const int native = ps2::g_options.pal ? 50 : 60;
        // Wait for the real-time frame slot BEFORE posting the present. The
        // emulation can reach the vblank event early or late depending on how
        // much CPU work the game did in that frame; sleeping afterwards let the
        // presents land in pairs (2 ms then 25-33 ms apart). Aligning first
        // makes the render thread receive one present per slot.
        {
            const auto t0 = std::chrono::steady_clock::now();
            pace();
            if (ps2::loop_stats_on()) ps2::note_pace_wait(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        ps2::present_log_mark('S');
        // Logical vblanks stay native (the game keeps its normal speed); the
        // requested FPS only controls how many frames are PRESENTED. A 30 FPS
        // target therefore shows every other field instead of slowing the game
        // (the old frame_cycles approach made 30 feel slow and miss the target).
        static double present_acc = 0.0;
        present_acc += static_cast<double>(target);
        int presents = 0;
        while (present_acc >= static_cast<double>(native) && presents < 4) {
            present_acc -= static_cast<double>(native);
            ++presents;
        }
        const bool interp = ps2::g_options.interpolate;
        g_presents.fetch_add(static_cast<std::uint64_t>(presents), std::memory_order_relaxed);
        for (int i = 0; i < presents; ++i) {
            const int mode = interp
                                 ? (ps2::game_frame_new() && i == 0 ? 1 : (i == 0 ? 2 : 3))
                                 : 0;
            const auto t0 = std::chrono::steady_clock::now();
            ps2::post_present(mode);
            if (ps2::loop_stats_on()) ps2::note_present_wait(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
    };
    if (!std::getenv("PS2_NO_RENDER_THREAD"))
        ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
    std::atomic<bool> done{false};
    int result = 0;
    std::thread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    const bool wait_stats = ps2::loop_stats_on();
    const auto budget = [] { static const double b = std::getenv("PS2_RENDER_BUDGET") ? std::atof(std::getenv("PS2_RENDER_BUDGET")) : 8.0; return b; };
    if (ps2::gs_threaded_present() && g_gpu_present) {
        // GS commands are drained by their own thread; this (main) thread keeps
        // the surface: it waits for an image and blits. The surface stays
        // single-threaded (required on Wayland) and the wait for the compositor
        // no longer serialises with the GS drain.
        std::thread gs_worker([&] {
            // No before_present callback here: the title update touches SDL and
            // must stay on this (main) thread.
            while (!done.load()) {
                if (ps2::render_pending(g_gpu_present, none, std::function<void()>{}, budget()) == ps2::Rendered::idle)
                    ps2::wait_render_work(4);
            }
        });
        // Present on a fixed 60 Hz grid instead of one present per emulated
        // vblank. When the emulation is slightly slower than the display
        // (~17.6 ms), the spare slots repeat the last frame, which avoids the
        // compositor's 3 ms + 46 ms judder. PS2_PRESENT_PACE=0 restores the
        // old one-present-per-vblank behaviour.
        const char *pace_env = std::getenv("PS2_PRESENT_PACE");
        const bool pace_present = !pace_env || pace_env[0] != '0';
        const auto present_period = std::chrono::nanoseconds(16666667);
        auto next_present = std::chrono::steady_clock::now();
        while (!done.load()) {
            poll();
            // The overlay renders on this thread: the menu object is only
            // touched here (the GS thread just uses the cached texture).
            const bool overlay = ps2::update_overlay();
            const auto pt0 = wait_stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (overlay) next_present = std::chrono::steady_clock::now();
            if (pace_present && !overlay) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next_present) {
                    const bool ok = ps2::present_surface_wait(0) || ps2::present_surface_repeat();
                    if (ok) show_speed();
                    next_present += present_period;
                    if (now - next_present > present_period * 2) next_present = now + present_period;
                } else {
                    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(next_present - now).count();
                    const long long wait = std::min<long long>(std::max<long long>(remain, 1), 4);
                    std::this_thread::sleep_for(std::chrono::milliseconds(wait));
                }
            } else if (ps2::present_surface_wait(4)) {
                show_speed();
            }
            if (wait_stats) ps2::note_main_wait(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pt0).count());
        }
        gs_worker.join();
    } else {
        while (!done.load()) {
            poll();
            ps2::update_overlay();
            const auto rt0 = wait_stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const auto r = ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, budget());
            if (wait_stats) ps2::note_main_render(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rt0).count());
            if (r == ps2::Rendered::idle) {
                const auto wt0 = wait_stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                ps2::wait_render_work(4);
                if (wait_stats) ps2::note_main_wait(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wt0).count());
            }
        }
    }
    emulation.join();
    // A renderer/API restart must return to main() so it can re-exec; the
    // normal exit still uses _Exit to skip teardown that can hang on drivers.
    if (ps2::restart_ready()) {
        SDL_Quit();
        std::fflush(nullptr);
        return result;
    }
    SDL_Quit();
    std::fflush(nullptr);
    std::_Exit(result);
}
