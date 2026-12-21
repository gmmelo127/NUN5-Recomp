#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2 {

inline constexpr std::uint64_t kEeClock = 294912000ull;
inline constexpr std::uint32_t kHandlerReturn = 0x00001000u;
inline constexpr std::uint32_t kIdle = 0x00001010u;

extern Cpu g_cpu;

struct Press {
    std::uint64_t frame;
    std::uint32_t frames;
    std::uint16_t buttons;
    std::uint8_t stick = 0;
};

struct Patch {
    std::uint8_t place;
    std::uint8_t bytes;
    std::uint32_t address;
    std::uint64_t value;
};

struct AxisPress {
    std::uint64_t frame;
    std::uint32_t frames;
    int axis;
    std::uint8_t value;
};

struct Options {
    bool trace_syscalls = false;
    bool trace_io = false;
    bool trace_threads = false;
    bool pal = true;
    // Presentation V-Sync (Fifo). Off uses Immediate/Mailbox when available.
    bool vsync = true;
    bool widescreen = false;
    bool progressive = false;
    // 0 = native vblank rate (50/60 from the video mode), -1 = unlocked
    // (run as fast as the host can), >0 = override the emulated rate in Hz.
    int fps = 0;
    // 0 = follow fps/native, >0 = cap the window presentation in Hz.
    int hz = 0;  // 0 = auto (display refresh, minimum 60)
    // -1 = follow the game's TEX1 bilinear bit, 0 = force nearest,
    // 1 = force bilinear.
    int filter = 1;
    // 0 = off, 1 = FXAA (applied in the presentation blit).
    int aa = 0;
    // Reserved quality knobs (saved/editable; the GS has no aniso/draw distance).
    int aniso = 0;
    int draw_distance = 0;
    // Run VU1 microcode on its own host thread (MTVU). Startup only.
#ifdef __ANDROID__
    // Phones have idle big cores and a slow single EE thread: offloading VU1
    // improves Master Mode performance on Android phones.
    bool mtvu = true;
#else
    bool mtvu = false; // MTVU On can add latency on Windows (VU-thread handoff)
#endif
    // Present an interpolated frame between the game's 30 fps updates.
    bool interpolate = false;
    bool invert_camera = false;
    bool rate_forced = false;
    std::uint64_t max_frames = 0;
    std::string misses_path;
    std::string disc_path;
    // Optional extracted overlay folder (e.g. ntsc_data with DATA/DATA.CVM and
    // DATA/NTSC_CCS.FLAG): files there replace same-path files from the base disc.
    std::string disc_overlay_path;
    bool trace_iop_modules = false;
    bool trace_iop_hle = false;
    std::string frames_dir;
    std::uint32_t frame_every = 60;
    // Replay a PCSX2 GS dump (`.gs`) through the GS instead of booting a game.
    std::string gs_dump_path;
    // Requested output resolution (0 = window default / desktop for fullscreen).
    // Native output target used by the Resolution menu item. Keeping a
    // concrete default (instead of 0 = "whatever the window became") makes a
    // first launch predictable and avoids saving a compositor-capped size.
    int out_width = 1280;
    int out_height = 720;
    // Optional window size independent of the internal Resolution cap.
    int window_width = 0;
    int window_height = 0;
    std::vector<Press> presses;
    std::vector<AxisPress> axis_presses;
    std::vector<Patch> patches;
    std::function<void()> on_vblank;
    // Called on the emulation thread every few milliseconds of emulated time
    // with the current emulated cycle count, so the host can pace the machine
    // smoothly against real time/audio instead of sleeping once per vblank.
    std::function<void(std::uint64_t)> on_pace;
    std::function<void(const std::string &name, const std::uint8_t *code, std::size_t size)> on_vu_program;
    std::string memcard_path;
    std::function<void()> on_memcard_saved;
    std::string save_state_path;
    std::uint64_t save_state_frame = 0;
};

extern Options g_options;

struct ThreadContext {
    Reg128 r[32];
    Reg128 hi, lo;
    std::uint32_t sa, pc;
    std::uint32_t f[32];
    std::uint32_t facc, fcr31;
};

void save_context(const Cpu &c, ThreadContext &t);
void load_context(Cpu &c, const ThreadContext &t);

std::uint64_t now();
std::uint64_t frame_cycles();
std::uint64_t hblank_cycles();
void set_budget(Cpu &c, std::int64_t cycles);
void schedule(int event, std::uint64_t at, std::function<void()> action);
std::uint64_t scheduled_at(int event);
bool preempt(Cpu &c);

bool has_code(std::uint32_t pc);
void raise_intc(unsigned cause);
void request_reschedule();
void request_iop_sync();
void sync_iop();

bool load_elf(const std::string &path, std::uint32_t &entry);
void boot(std::uint32_t entry, const std::vector<std::string> &args);
int run();
void halt(const std::string &reason);
bool save_state(const std::string &path);
// Thread-safe requests from the host UI: the actual state I/O runs on the
// emulation thread at the next loop boundary (the machine must not be
// serialised while it is being stepped).
void request_save_state(const std::string &path);
void request_load_state(const std::string &path);
// Restart for a graphics API/renderer change: run() saves the machine to
// `state_path` at the next boundary and halts; the host then re-executes the
// game with --load-state. restart_ready() is true only when the save worked.
void request_restart(const std::string &state_path);
bool restart_ready();
const std::string &restart_state_path();
// Recompute the widescreen X FOV from PS2_FOV_ASPECT/PS2_PRESENT_AR.
void apply_fov();
bool load_state(const std::string &path);
// Replay a PCSX2 GS dump (uncompressed `.gs`) into the GS, dumping one PPM per
// vblank into g_options.frames_dir. Returns false on malformed input.
bool replay_gs_dump(const std::string &path);
bool load_state(const std::uint8_t *data, std::size_t size);
bool halted();
const std::string &halt_reason();
std::uint64_t frame_count();
const char *retime_label();
// Enables the fixed-step 60 fps retime (logic/updates at 60 Hz, animation
// clocks pulsed at the original rate). scale 0.5 = NTSC speed, 25/60 = PAL.
void set_retime(bool on, float scale = 0.5f);
bool retime_enabled();
// True while the 60 fps retime is driving the logic this frame. Input rates
// that the game applies per update (camera stick) are halved to compensate.
bool retime_active();
// Fixed-point step for per-node animation clocks during the retime.
extern int g_retime_anim_step;
// Sub-frame phase in [0,1) for animation pose interpolation, and whether this
// update is a content-rate tick (when the clip counter may advance).
extern float g_anim_phase;
extern bool g_anim_content_tick;
void anim_debug(int kind, std::uint32_t obj, float phase);
void ramdiff_tick(unsigned long long tick);
// Records that the game performed file I/O this field; the retime
// keeps its extra updates off for a while so non-re-entrant load
// paths are not run twice.
extern unsigned long long g_last_file_io_frame;
void note_file_io();
void entry_log(const char *unit, unsigned entry, unsigned pc, unsigned extra);
// Logic updates per content frame while the retime runs (1 = off,
// 2 = 60 Hz, 4 = 120 Hz). Animation counters must be divided by it.
int anim_step_div();
// Whether the character animation step must be skipped on this
// update (content-rate gate). ra is the caller return address.
bool anim_gate_here(std::uint32_t ra, std::uint32_t obj);
// Opt-in experiment (PS2_ANIM_HALFSTEP=1): halve the character animation step
// instead of gating it, so the engine samples its keyframes at the field rate.
bool anim_halfstep_here(std::uint32_t ra, std::uint32_t obj);
// Scene-graph timeline halfstep (unit_002A entry 214), cutscene deltas only.
bool anim_node_halfstep_here(std::uint32_t ra, std::uint32_t delta);
bool anim_timeline_halfstep(std::uint32_t delta);
void note_scene_delta(std::uint32_t delta);
// PAL actor/CCS frame accumulator (unit_002E 0x001B8FFC) and scene/MAX
// animation step (unit_002F 0x001BF9A0): preserve the authored wall speed
// under NTSC 30 Hz logic (5/6 scale for the 25 Hz-compensated PAL data).
std::uint32_t anim_step_accum(std::uint32_t actor, std::int32_t step);
std::uint32_t scene_anim_step(std::uint32_t obj, std::uint32_t step);
// ADV/cutscene 2D sprite frame advance (unit_011E obj+0x40): content rate.
bool anim_2d_advance_here(std::uint32_t obj);
// Sub-tick phase for continuous (float) animation clocks. Returns 0 on a
// content tick and +0.5/-0.5 on the extra retime tick (dir: 0 = increasing,
// non-zero = decreasing), so the game's own interpolation is sampled between
// ticks and produces a genuinely new frame every field at the original speed.
float anim_subtick_phase(std::uint32_t dir);
// ADV/script tick gate: run the command interpreter on content ticks only.
bool anim_adv_gate();
bool anim_scene_gate();
bool anim_extra_tick();
std::uint32_t anim_subtick_bits();
// True while the 60 Hz retime is driving an ADV/cutscene (scene delta
// 0x120..0x200). Used to gate the character's duplicate second VU1 pass.
bool retime_cutscene();
void probe_rate(const char *tag);
void probe_adv(std::uint32_t obj, float tempo);
// True when the animation phase may advance this update (content rate).
bool anim_advance_tick();
// Opt-in trace of the animation clock routine (unit_00FB L_007C2A70).
void clock_log(std::uint32_t obj, float dt, float acc_after);
void probe_unit(const char *unit, unsigned entry, std::uint32_t r4, std::uint32_t r5);
void probe_node(const char *unit, unsigned entry, std::uint32_t ra, std::uint32_t r4,
                std::uint32_t r5, std::uint32_t r6);
void probe_phase(std::uint32_t obj, std::uint32_t step);
void probe_2d(unsigned entry, std::uint32_t r4, std::uint32_t r5);
void probe_adv(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7);
void probe_adv_fields(const char *tag, std::uint32_t a);
void probe_adv_deref(const char *tag, std::uint32_t a, std::uint32_t off);
void probe_281(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6);
extern int g_retime_anim_jump;
extern int g_retime_anim_jump_frames;
// Real logic updates per second source (see kernel::logic_updates).
unsigned long long logic_updates();
float retime_scale();

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

struct WindowTarget {
    enum Kind { X11, Wayland, Canvas, Windows, Android } kind = X11;
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
};

// Lets the WebGPU renderer present straight to a window or canvas instead of handing frames back.
bool attach_window(const WindowTarget &target);
void detach_window();
void resize_window(std::uint32_t width, std::uint32_t height);
bool present_frame(int mode = 0);
bool direct_present();
void set_android_surface(void *window, int width, int height);
void set_screen_size(int width, int height);
int max_upscale_for_screen();
void set_android_video_settings(int upscale, int filter, int aniso);
void set_android_aspect(const char *mode);
void init_graphics();
// Stops the optional hardware GS backend process (GSdx).
void shutdown_graphics();
void start_render_thread();
void start_vu_thread();
void run_vu_thread();
double vu_thread_idle_ms();
std::uint64_t vu1_interpreted_calls();
void post_present(int mode = 0);
void present_log_mark(char kind);
bool loop_stats_on();
void note_pace_wait(double ms);
void note_present_wait(double ms);
void note_main_render(double ms);
void note_main_wait(double ms);
bool game_frame_new();
enum class Rendered { idle, presented, busy };
Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height)> &copy,
                        const std::function<void()> &before_present, double budget_ms);
void wait_render_work(int timeout_ms);
void wake_render_thread();
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool parse_press(const std::string &spec, Press &press);
bool parse_axis(const std::string &spec, AxisPress &press);
bool load_patches(const std::string &path);
double gpu_busy_ms();
// True when the GS command drain runs on its own thread and the main thread
// only owns the surface (present).
bool gs_threaded_present();
// Rebuilds the Recomp Settings overlay texture. Must run on the thread that
// owns the menu object (the main/SDL thread).
bool update_overlay();
bool present_surface_wait(int timeout_ms);
bool present_surface_repeat();
std::uint64_t present_backlog();
std::uint32_t internal_scale();
std::uint32_t internal_width();
std::uint32_t internal_height();
// Size actually shaded/presented (capped to the configured Resolution).
std::uint32_t present_width();
std::uint32_t present_height();
// Applies the internal raster scale that matches a configured output width.
void set_render_scale_for_width(unsigned width);
void set_render_scale_for_size(unsigned width, unsigned height);
void set_render_scale(unsigned scale);
void refresh_hud_scale();
void set_vsync(bool on);
// -1 = Auto, 0 = Nearest, 1 = Bilinear. Bilinear also selects the native
// texel sampling grid so magnified textures stay smooth.
void set_texture_filter(int filter);
// True while the game is on the top-level Mode Select screen (where Square
// opens the recomp settings menu).
bool mode_select_active();
// True on any screen where the recomp menu may open: Mode Select and the
// Master Mode world or its pause (Select+Start).
bool recomp_menu_available();
// True in the Master Mode 3D world or its pause overlay (scene 4). Used to
// gate the Select+Start recomp menu without the on-screen hint.
bool master_mode_active();
// True specifically while the Master Mode pause menu is open (menu bit 0x800).
bool master_mode_menu_active();
// True on 2D menu screens (Mode Select / Master Mode pause) that should be
// presented at their native 4:3 aspect instead of being stretched to 21:9.
bool menu_screen_native_aspect();
void dump_recomp_menu();
void browser_yield();
std::uint64_t frames_run();
std::uint64_t primitives_drawn();
// pad 0 is the first controller port, pad 1 the second, which starts unplugged
void set_pad_buttons(std::uint16_t pressed, int pad = 0);
void set_pad_axis(int axis, std::uint8_t value, int pad = 0);
void set_pad_pressure(int button, std::uint8_t value, int pad = 0);
void set_pad_connected(int pad, bool connected);
std::uint16_t pad_rumble(int pad = 0);
void set_audio_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);

}
