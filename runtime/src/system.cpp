#include "dmac.hpp"
#include "debug_path.hpp"
#include "gs/gif.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "gs/gs.hpp"
#include "gs/gsdx_ipc.hpp"
#include "gs/gpu/gpu.hpp"
#include "menu/recomp_menu.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "iop/iop.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "iop/spu2.hpp"
#include "ipu/ipu.hpp"
#include "ps2/disc.hpp"
#include "kernel.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <map>
#include <cmath>
#include <fstream>
#include <string>
#include <vector>
#include <utility>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <filesystem>

namespace gen { extern float g_time_scale; }

// vblank()/retime() run on every frame; keep the environment switch lookups
// out of them (std::getenv scans the environment and takes a lock on Windows).
namespace {
const char *const g_env_bench = std::getenv("PS2_BENCH");
const char *const g_env_bench_tl = std::getenv("PS2_BENCH_TL");
const char *const g_env_frame_range = std::getenv("PS2_FRAME_RANGE");
const bool g_env_retime_anim = std::getenv("PS2_RETIME_ANIM") != nullptr;
const bool g_env_retime_test = std::getenv("PS2_RETIME_TEST") != nullptr;
const bool g_env_retime_dt = std::getenv("PS2_RETIME_DT") != nullptr;
const char *const g_env_force_wake = std::getenv("PS2_FORCE_WAKE");
const bool g_env_60fps_ntsc = std::getenv("PS2_60FPS_NTSC") != nullptr;
const bool g_env_no_retime = std::getenv("PS2_NO_RETIME") != nullptr;
}


namespace ps2 {

// Default: plain 30 fps NTSC (no retiming). Opt in with the menu item or
// PS2_60FPS (PAL speed) / PS2_60FPS_NTSC (NTSC speed).
bool g_retime_enabled = std::getenv("PS2_60FPS") != nullptr
                     || std::getenv("PS2_60FPS_PAL") != nullptr
                     || std::getenv("PS2_60FPS_NTSC") != nullptr;
// Fixed per-update scale used by the retime: 0.5 keeps the NTSC 30 fps speed,
// 25/60 keeps the PAL 25 fps speed. The NTSC setting wins when both are given;
// enabling from the menu uses 0.5 (the NTSC baseline used by the port).
float g_retime_scale = std::getenv("PS2_60FPS_NTSC") ? 0.5f
                    : (std::getenv("PS2_60FPS") || std::getenv("PS2_60FPS_PAL")) ? 25.0f / 60.0f
                    : 0.5f;
// Set on every vblank: true while the 60 fps retime is driving the logic.
bool g_retime_active = false;
// Fixed-point step applied to the per-node animation clock, adjusted from the
// measured logic update rate so animation advances in wall time even when the
// retime cannot run a full 60 updates per second (0x80 = 60 updates/s,
// 0x100 = 30 updates/s).
int g_retime_anim_step = 0x80;
float g_anim_phase = 0.0f;
bool g_anim_content_tick = true;

unsigned long long g_last_file_io_frame = ~0ull;

void entry_log(const char *unit, unsigned entry, unsigned pc, unsigned extra) {
    static const bool on = std::getenv("PS2_ENTRY_LOG") != nullptr;
    if (!on) return;
    static int n = 0;
    if (n++ > 2000) return;
    std::fprintf(stderr, "[entry] f%llu %s entry=%u pc=%08X x=%u\n",
                 (unsigned long long)frame_count(), unit, entry, pc, extra);
}

void note_file_io() { g_last_file_io_frame = frame_count(); }

bool anim_gate_here(std::uint32_t ra, std::uint32_t obj) {
    // Opt-in: PS2_ANIM_GATE=1. The gate runs the whole animation step once per
    // content tick so the clip keeps the native rate. Enabled per caller: only
    // the character update (unit_00F8) may be gated, interface objects must
    // keep updating every field or the HUD/map disappears.
    static const bool on = std::getenv("PS2_ANIM_GATE") != nullptr;
    if (!on || !g_retime_active || g_anim_content_tick) return false;
    // Only the character update (unit_00F8, base 0x006C6D00 + 0xF8000) may be
    // gated. The same entry is also reached from interface, effect and scene
    // systems; gating those made the HUD/map disappear.
    static const std::uint32_t kCharLo = 0x007BED00u, kCharHi = 0x007BFD00u;
    bool character = ra >= kCharLo && ra < kCharHi;
    // PS2_ANIM_GATE_ALL=1 gates every caller (diagnostic: reproduces the HUD
    // disappearing). PS2_ANIM_GATE_RA=a[,b...] gates only those return
    // addresses, which allows extending the whitelist per screen after testing.
    // Cutscene dialogue characters reach entry 616 from two dedicated callers
    // (0x0081034C / 0x008103C4). They are animated scene characters, not HUD,
    // so they must be gated/halved like the gameplay character.
    if (ra == 0x0081034Cu || ra == 0x008103C4u) character = true;
    static const bool gate_all = std::getenv("PS2_ANIM_GATE_ALL") != nullptr;
    static std::vector<std::uint32_t> only_ra = [] {
        std::vector<std::uint32_t> v;
        if (const char *spec = std::getenv("PS2_ANIM_GATE_RA")) {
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
    // The extra list is additive: the default character range stays covered and
    // the listed return addresses extend it (hub, cutscene, ...).
    if (gate_all) character = true;
    else if (!character) {
        for (std::uint32_t a : only_ra) if (a == ra) { character = true; break; }
    }
    static const bool log = std::getenv("PS2_ENTRY_LOG") != nullptr;
    if (log) {
        // One line per frame listing the callers of entry 616 and how many
        // objects each one animates. Used to map actions to callers.
        static unsigned last = ~0u;
        static std::vector<std::pair<std::uint32_t,int>> cur;
        static int printed = 0;
        const unsigned f = static_cast<unsigned>(frame_count());
        if (f != last) {
            if (!cur.empty() && printed++ < 300) {
                std::fprintf(stderr, "[gate] f%u", last);
                for (auto &e : cur) std::fprintf(stderr, " %08X:%d%s", e.first, e.second,
                                                  (e.first >= kCharLo && e.first < kCharHi) ? "c" : "");
                std::fprintf(stderr, "\n");
            }
            cur.clear();
            last = f;
        }
        bool found = false;
        for (auto &e : cur) if (e.first == ra) { ++e.second; found = true; break; }
        if (!found) cur.push_back({ra, 1});
        // One line per (caller, object) pair so the object set can be classified.
        static std::uint64_t seen[256]; static int nseen = 0;
        const std::uint64_t key = (std::uint64_t(ra) << 32) | obj;
        bool known = false;
        for (int i = 0; i < nseen; ++i) if (seen[i] == key) { known = true; break; }
        if (!known && nseen < 256) {
            seen[nseen++] = key;
            std::fprintf(stderr, "[obj] ra %08X obj %08X\n", ra, obj);
        }
    }
    return character;
}

bool anim_advance_tick() {
    static const bool off = std::getenv("PS2_NO_CONTENT_GATE") != nullptr;
    return off || !g_retime_active || g_anim_content_tick;
}

bool anim_halfstep_here(std::uint32_t ra, std::uint32_t obj) {
    // While the retime runs the logic twice per field, halve the animation
    // phase step (0x100 -> 0x80) instead of gating the whole step. The engine
    // then samples its own keyframe interpolation twice as often: real 60 Hz
    // animation (a new pose every field), no display interpolation.
    //
    // Production default now that the retime is enabled from game_settings.ini:
    // without halving, the character animation runs at 2x. Opt-outs:
    //   PS2_ANIM_HALFSTEP=0  disable (keep the old 2x behaviour)
    //   PS2_ANIM_GATE=1      use the content-rate gate instead
    static const bool off = [] {
        const char *v = std::getenv("PS2_ANIM_HALFSTEP");
        return v && v[0] == '0';
    }();
    static const bool gate = std::getenv("PS2_ANIM_GATE") != nullptr;
    if (off || gate || !g_retime_active) return false;
    // Restricted to the character caller, like the gate: the same entry is also
    // reached from interface/effect/scene systems and those must keep the
    // native rate.
    static const std::uint32_t kCharLo = 0x007BED00u, kCharHi = 0x007BFD00u;
    (void)obj;
    bool character = ra >= kCharLo && ra < kCharHi;
    // Cutscene dialogue characters (found with PS2_HALFSTEP_TRACE): entry 616
    // is reached from 0x0081034C / 0x008103C4 in the story scenes. Without
    // halving these, the cutscene plays at 2x while gameplay is correct.
    if (ra == 0x0081034Cu || ra == 0x008103C4u) character = true;
    // Extension list for future scenes: PS2_ANIM_HALFSTEP_RA=a,b,...
    static const std::vector<std::uint32_t> extra_ra = [] {
        std::vector<std::uint32_t> v;
        if (const char *spec = std::getenv("PS2_ANIM_HALFSTEP_RA")) {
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
    for (std::uint32_t a : extra_ra) if (a == ra) { character = true; break; }
    // Default: halve every caller of the animation step. Unlike the gate (which
    // skipped the step and made the HUD/map disappear), halving keeps a valid
    // half step, so interface/camera/effect clocks stay correct while the
    // retime runs the logic twice per field. Opt-out: PS2_ANIM_HALFSTEP_ALL=0
    // falls back to the character + cutscene whitelist below.
    static const bool all = [] {
        const char *v = std::getenv("PS2_ANIM_HALFSTEP_ALL");
        return !(v && v[0] == '0');
    }();
    if (all) character = true;
    // Diagnostic: PS2_HALFSTEP_TRACE=1 lists the callers of the animation step
    // (unit_002F entry 616) and whether each gets the halved step. This is how
    // a new scene path (e.g. a cutscene) is found and added to the whitelist.
    {
        static const bool tr = std::getenv("PS2_HALFSTEP_TRACE") != nullptr;
        if (tr) {
            static std::uint32_t seen[128];
            static int nseen = 0;
            bool known = false;
            for (int i = 0; i < nseen; ++i) if (seen[i] == ra) { known = true; break; }
            if (!known && nseen < 128) {
                seen[nseen++] = ra;
                std::fprintf(stderr, "[half] ra %08X obj %08X character %d\n",
                             ra, obj, character ? 1 : 0);
            }
        }
    }
    return character;
}

bool anim_hold_tick() {
    static const bool on = std::getenv("PS2_ANIM_HOLD") != nullptr;
    return on && g_retime_active && !g_anim_content_tick;
}

bool motion_gate_enabled() {
    static const bool on = std::getenv("PS2_MOTION_GATE") != nullptr;
    return on;
}

bool motion_gate() {
    return motion_gate_enabled() && g_retime_active && !g_anim_content_tick;
}

float anim_dt_scale() {
    // PS2_ANIM_DT_HALF=1: experimentally halve the animation delta loaded by
    // the unit_0003 motion/timeline driver, to test whether the battle jump
    // arc (root motion) advances from that clock.
    static const bool on = std::getenv("PS2_ANIM_DT_HALF") != nullptr;
    return (on && g_retime_active) ? 0.5f : 1.0f;
}

bool anim_node_halfstep_here(std::uint32_t ra, std::uint32_t delta) {
    // Scene-graph timeline (unit_002A entry 214). The retime runs the logic
    // twice per field, so a timeline that integrates `delta` per update plays
    // at 2x. Halving the delta keeps the wall speed and gives two samples per
    // frame. Restricted to the scene-graph caller and to the cutscene deltas
    // (gameplay uses 0x100, which is already compensated by the character
    // halfstep); PS2_ANIM_HALFSTEP=0 / PS2_ANIM_GATE=1 opt out.
    static const bool off = [] {
        const char *v = std::getenv("PS2_ANIM_HALFSTEP");
        return v && v[0] == '0';
    }();
    static const bool gate = std::getenv("PS2_ANIM_GATE") != nullptr;
    const bool active = g_retime_active;
    // PS2_NODE_HALFSTEP_ALL=1 also halves the gameplay delta (0x100). The
    // character halfstep (entry 616) does not slow the battle jump arc, which
    // suggests the root motion comes from this node timeline: test it here.
    static const bool all100 = std::getenv("PS2_NODE_HALFSTEP_ALL") != nullptr;
    // The character/node keyframe clock (unit_0029 entry 558) is called from
    // 0x001BCB8C, not 0x001BCB70; without it the battle jump/leg motion still
    // integrates the full delta twice per field.
    const bool node_caller = ra == 0x001BCB70u || ra == 0x001BCB8Cu;
    const bool ok = !off && !gate && active && node_caller && (delta != 0x100u || all100);
    {
        static const bool tr = std::getenv("PS2_NODE_HALFSTEP_TRACE") != nullptr;
        if (tr) {
            static std::uint32_t seen[64]; static int nseen = 0;
            const std::uint32_t key = (ra << 16) ^ delta;
            bool known = false;
            for (int i = 0; i < nseen; ++i) if (seen[i] == key) { known = true; break; }
            if (!known && nseen < 64) {
                seen[nseen++] = key;
                std::fprintf(stderr, "[nodehalf] ra %08X delta %08X active %d ok %d\n",
                             ra, delta, active ? 1 : 0, ok ? 1 : 0);
            }
        }
    }
    return ok;
}

namespace {
bool ntsc_ccs_assets() {
    // Set by the extracted ISO tree that carries the NTSC-J 30 fps CCS
    // animation streams ported into DATA/DATA.CVM (or explicitly by env).
    static const bool on = [] {
        if (const char *e = std::getenv("PS2_NTSC_CCS")) return e[0] != '\0' && e[0] != '0';
        std::error_code ec;
        if (!g_options.disc_overlay_path.empty() &&
            std::filesystem::exists(std::filesystem::path(g_options.disc_overlay_path) / "DATA" / "NTSC_CCS.FLAG", ec))
            return true;
        const std::string &path = g_options.disc_path;
        if (path.empty()) return false;
        return std::filesystem::exists(std::filesystem::path(path) / "DATA" / "NTSC_CCS.FLAG", ec);
    }();
    return on;
}
}

std::uint32_t anim_step_accum(std::uint32_t actor, std::int32_t step_in) {
    const std::uint32_t raw = ld16(actor + 158u);
    const bool ntsc_assets = ntsc_ccs_assets();
    // Legacy path: vanilla PAL assets on --ntsc (25 Hz CCS on 30 Hz logic)
    // still need the 5/6 scale; keep it for compatibility unless the ported
    // 30 fps streams are selected. Android uses the PAL ISO assets (and the
    // same legacy scale when the game boots in NTSC mode).
    const bool scale_pal = !ntsc_assets && !g_options.pal;
    // Native 30 fps CCS streams (or native --pal) use the original engine
    // accumulator: one baked frame per 30 Hz logic tick. Only the 60 Hz retime
    // runs two logic updates per field and needs an exact 1/2 step.
    if (!scale_pal && !(ntsc_assets && g_retime_active)) {
        const std::int32_t acc = static_cast<std::int16_t>(raw);
        const std::int32_t sum = acc + step_in;
        const std::int32_t delta = sum >> 8;
        const std::int16_t newacc = static_cast<std::int8_t>(static_cast<std::uint8_t>(sum & 0xFF));
        st16(actor + 158u, static_cast<std::uint16_t>(newacc));
        return static_cast<std::uint32_t>(delta);
    }
    // Exact rational step with a per-actor remainder (the original 8-bit
    // accumulator cannot carry fractional steps on its own):
    //   ported NTSC assets under 60 Hz retime: 1/2 (6/12) per update
    //   legacy PAL assets under --ntsc:         5/6 (10/12), or 5/12 under retime
    static std::map<std::uint32_t, std::int32_t> rem;
    std::int32_t &r = rem[actor];
    const std::int32_t mul = ntsc_assets ? 6 : (g_retime_active ? 5 : 10);
    const long long num = static_cast<long long>(step_in) * mul + r;
    long long q = num / 12;
    long long rr = num % 12;
    if (rr < 0) { rr += 12; --q; }
    r = static_cast<std::int32_t>(rr);
    const std::int32_t acc = static_cast<std::int32_t>(raw & 0xFFu);
    const std::int32_t sum = acc + static_cast<std::int32_t>(q);
    std::int32_t delta = sum / 256;
    std::int32_t nr = sum - delta * 256;
    if (nr < 0) { nr += 256; --delta; }
    st16(actor + 158u, static_cast<std::uint16_t>(nr));
    return static_cast<std::uint32_t>(delta);
}

std::uint32_t scene_anim_step(std::uint32_t obj, std::uint32_t step) {
    // PAL scene/MAX timelines store 0x133/0x170 (1.2x/1.44x of 0x100) as
    // their per-tick step so the authored 30 fps animation keeps its wall
    // speed while PAL logic ticks at 25 Hz.  Under NTSC mode the logic ticks
    // at 30 Hz, so those compensated steps play 20% fast and drift ahead of
    // the real-time SOUND.AFS stream (title intro, ADV scenes).  Scale the
    // compensated range by 25/30 (5/6) with a per-object remainder; leave
    // 0x100 gameplay timelines and native PAL untouched.
    if (g_options.pal || step < 0x120u || step > 0x200u) return step;
    static std::map<std::uint32_t, std::int64_t> rem;
    std::int64_t &r = rem[obj];
    const std::int64_t num = static_cast<std::int64_t>(step) * 5 + r;
    const std::int64_t q = num / 6;
    r = num % 6;
    return static_cast<std::uint32_t>(q);
}

// Last delta seen by the scene-graph timeline loop (unit_002F 0x001BCB70).
// Gameplay uses 0x100; ADV/cutscene clocks use 0x133/0x170. Those scene clocks
// (face/mouth morph, ADV timers) are tick-driven and cannot be halfstepped
// safely, so the retime backs off to the native 30 Hz while a scene is active.
std::uint32_t g_scene_delta = 0;
std::atomic<unsigned long long> g_transition_until{0};
bool g_scene_interp = false;
void note_scene_delta(std::uint32_t delta) {
    g_scene_delta = delta;
    {
        static const bool on = std::getenv("PS2_TRANSITION_NATIVE30") != nullptr;
        if (on && delta != 0u && delta != 0x100u)
            {
            static const char *const w = std::getenv("PS2_TRANSITION_FRAMES");
            static const unsigned long long win = w ? std::strtoull(w, nullptr, 0) : 8ull;
            g_transition_until.store(frame_count() + win, std::memory_order_relaxed);
        }
    }
    static const char *const r = std::getenv("PS2_SCENE_DELTA_LOG");
    if (r) {
        static unsigned lo = 0, hi = 0; static bool init = false;
        if (!init) { init = true; std::sscanf(r, "%u,%u", &lo, &hi); }
        static unsigned long long last_frame = ~0ull;
        const unsigned long long f = frame_count();
        if (f >= lo && f <= hi && f != last_frame) {
            last_frame = f;
            std::fprintf(stderr, "[sdelta] f%llu delta %08X\n", f, delta);
        }
    }
}

bool anim_timeline_halfstep(std::uint32_t delta) {
    // Scene-graph node timelines (unit_002F loop 0x001BCB70) feed the same delta
    // to every channel: position (unit_002A 214), rotation/expression (195),
    // opacity (279) and unit_0029 558. Halving only the 214 call left rotation
    // (the face/mouth) at 2x. Cutscene deltas are not 0x100; gameplay keeps its
    // 0x100 delta untouched (the character halfstep already covers its pose).
    static const bool off = [] {
        const char *v = std::getenv("PS2_TL_HALFSTEP");
        return v && v[0] == '0';
    }();
    static const bool gate = std::getenv("PS2_ANIM_GATE") != nullptr;
    const bool active = g_retime_active;
    // Only the ADV/cutscene timeline is halved. Gameplay keeps the native
    // node delta (g_scene_delta is 0x100 there); the character half-step covers
    // its pose separately.
    static const bool non100 = std::getenv("PS2_TL_HALFSTEP_NON100") != nullptr;
    const bool cut = (g_scene_delta >= 0x120u && g_scene_delta <= 0x200u) ||
                     (non100 && delta != 0x100u && delta != 0u);
    const bool ok = !off && !gate && active && cut;
    {
        static const bool tr = std::getenv("PS2_TL_TRACE") != nullptr;
        if (tr) {
            static std::uint32_t seen[64]; static int nseen = 0;
            bool known = false;
            for (int i = 0; i < nseen; ++i) if (seen[i] == delta) { known = true; break; }
            if (!known && nseen < 64) {
                seen[nseen++] = delta;
                std::fprintf(stderr, "[tl] delta %08X active %d ok %d\n", delta, active ? 1 : 0, ok ? 1 : 0);
            }
        }
    }
    return ok;
}

bool anim_adv_gate() {
    static const bool off = std::getenv("PS2_NO_ADV_GATE") != nullptr;
    return !off && g_retime_active && !g_anim_content_tick;
}

// Cutscene expression/texture step: the ADV stores the per-tick step at
// *(obj+4)+148 and entry 616 halves it internally for the 3D pose. The 2D face
// texture reads the stored step, so it played at 2x. Halve it at the source
// for cutscenes; entry 616 then uses the stored (already halved) step.

// Cutscene node channels (rotation/expression) are tick-driven and not covered
// by the character half-step; holding them on the extra tick keeps the face and
// mouth at the native rate while the rest of the scene runs at 60 Hz. Only
// active for the ADV/cutscene delta, never for gameplay (0x100).
bool anim_scene_gate() {
    static const bool off = std::getenv("PS2_NO_SCENE_GATE") != nullptr;
    static const bool all = std::getenv("PS2_SCENE_GATE_ALL") != nullptr;
    return !off && g_retime_active && !g_anim_content_tick &&
           (all || (g_scene_delta >= 0x120u && g_scene_delta <= 0x200u));
}

std::uint32_t anim_subtick_bits() {
    // IEEE bits of the sub-tick phase for continuous formulas evaluated on the
    // extra retime tick: 0.5 on the extra tick, 0.0 on content ticks.
    return anim_extra_tick() ? 0x3F000000u : 0u;
}

bool anim_extra_tick() {
    // True on the extra (non-content) logic tick injected by the 60 fps retime.
    // Used to hold tick-driven UI clocks (menu tickers, procedural wobble) so
    // they keep the native wall-clock rate instead of running at 2x.
    static const bool off = std::getenv("PS2_NO_EXTRA_GATE") != nullptr;
    return !off && g_retime_active && !g_anim_content_tick;
}

bool retime_cutscene() {
    return g_retime_active && g_scene_delta >= 0x120u && g_scene_delta <= 0x200u;
}

bool anim_2d_advance_here(std::uint32_t obj) {
    // ADV/cutscene 2D sprite players advance a frame index in obj+0x40 once per
    // logic update. With the retime running the logic twice per field they play
    // at 2x (the face/mouth animation loses sync with the voice). Advance only
    // on content ticks: same wall speed, one sprite update per two fields.
    (void)obj;
    return anim_advance_tick();
}

float anim_subtick_phase(std::uint32_t dir) {
    // Integer tick counters that feed a *continuous* float (scale, node time)
    // are sampled twice per field by the retime only if the extra tick reads a
    // between-ticks value. Keep the counter itself on content ticks (so phases
    // and loop lengths stay native) and add half a tick to the float input on
    // the extra field. The engine's own formula then produces a new value, so
    // 60 fps is real animation, not a repeated or interpolated display frame.
    if (!g_retime_active || g_anim_content_tick)
        return 0.0f;
    static const float scale = [] {
        const char *s = std::getenv("PS2_SUBTICK_SCALE");
        return s ? std::strtof(s, nullptr) : 1.0f;
    }();
    const float phase = dir ? -(g_anim_phase * scale) : (g_anim_phase * scale);
    static const bool dbg = std::getenv("PS2_SUBTICK_LOG") != nullptr;
    if (dbg) {
        static unsigned long long last = ~0ull;
        const unsigned long long f = frame_count();
        if (f != last) { last = f; std::fprintf(stderr, "[subtick] f%llu dir %u phase %.4f\n", f, dir, phase); }
    }
    return phase;
}

int anim_step_div() {
    if (!g_retime_active) return 1;
    const int hz = g_options.hz > 0 ? g_options.hz : 60;
    return std::max(1, (hz + 15) / 30);
}

void probe_phase(std::uint32_t obj, std::uint32_t step) {
    static const bool on = std::getenv("PS2_PHASE_TRACE") != nullptr;
    if (!on) return;
    static std::uint32_t want = 0;
    static bool init = false;
    if (!init) {
        init = true;
        if (const char *o = std::getenv("PS2_PHASE_OBJ")) want = static_cast<std::uint32_t>(std::strtoul(o, nullptr, 16));
    }
    if (want && obj != want) return;
    static unsigned long long lastf = ~0ull;
    const unsigned long long f = frame_count();
    if (f == lastf) return;
    lastf = f;
    std::fprintf(stderr, "[phase] f%llu obj %08X step %08X p236 %08X p240 %08X\n",
                 f, obj, step, ld32(obj + 236u), ld32(obj + 240u));
}

void probe_281(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6) {
    static const bool on = std::getenv("PS2_281_DEBUG") != nullptr;
    if (!on) return;
    static std::uint64_t seen[512];
    static int nseen = 0;
    const std::uint64_t key = (static_cast<std::uint64_t>(r4) << 32) | r5;
    for (int i = 0; i < nseen; ++i) if (seen[i] == key) return;
    if (nseen >= 512) return;
    seen[nseen++] = key;
    std::fprintf(stderr, "[281] f%llu r4 %08X r5 %08X r6 %08X\n",
                 static_cast<unsigned long long>(frame_count()), r4, r5, r6);
}

void probe_adv(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7) {
    static const bool on = std::getenv("PS2_ADV_DEBUG") != nullptr;
    if (!on) return;
    static int n = 0;
    if (n++ > 80) return;
    std::fprintf(stderr, "[adv] f%llu r4 %08X r5 %08X r6 %08X r7 %08X\n",
                 static_cast<unsigned long long>(frame_count()), r4, r5, r6, r7);
}

void probe_adv_fields(const char *tag, std::uint32_t a) {
    static const bool on = std::getenv("PS2_ADV_FIELDS") != nullptr;
    if (!on) return;
    std::fprintf(stderr, "[advf] f%llu %s %08X:", static_cast<unsigned long long>(frame_count()), tag, a);
    for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %08X", ld32(a + static_cast<std::uint32_t>(i) * 4u));
    std::fputc('\n', stderr);
}

void probe_adv_deref(const char *tag, std::uint32_t a, std::uint32_t off) {
    static const bool on = std::getenv("PS2_ADV_FIELDS") != nullptr;
    if (!on) return;
    const std::uint32_t b = ld32(a + off);
    std::fprintf(stderr, "[advd] f%llu %s %08X+%X=%08X:", static_cast<unsigned long long>(frame_count()), tag, a, off, b);
    if (b >= 0x00010000u && b < kRamSize) for (int i = 0; i < 12; ++i) std::fprintf(stderr, " %08X", ld32(b + static_cast<std::uint32_t>(i) * 4u));
    std::fputc('\n', stderr);
}

void probe_2d(unsigned entry, std::uint32_t r4, std::uint32_t r5) {
    static const bool on = std::getenv("PS2_2D_DEBUG") != nullptr;
    if (!on) return;
    static std::uint64_t seen[512];
    static int nseen = 0;
    const std::uint64_t key = (static_cast<std::uint64_t>(entry) << 32) | r4;
    for (int i = 0; i < nseen; ++i) if (seen[i] == key) return;
    if (nseen >= 512) return;
    seen[nseen++] = key;
    std::fprintf(stderr, "[2d] f%llu entry %u r4 %08X r5 %08X\n",
                 static_cast<unsigned long long>(frame_count()), entry, r4, r5);
}

void probe_node(const char *unit, unsigned entry, std::uint32_t ra, std::uint32_t r4,
                std::uint32_t r5, std::uint32_t r6) {
    static const bool on = std::getenv("PS2_ANIM_DEBUG") != nullptr;
    if (!on) return;
    static int n = 0;
    if (n++ > 2000) return;
    std::fprintf(stderr, "[node%s] f%llu entry %u ra %08X r4 %08X r5 %08X r6 %08X\n", unit,
                 (unsigned long long)frame_count(), entry, ra, r4, r5, r6);
}

void probe_adv(std::uint32_t obj, float tempo) {
    // Generic diagnostic for the ADV expression clock (PS2_ADV_TRACE=1): prints
    // the object, its tempo input and the resulting frame index a few times per
    // field, to tell whether the script clock is per-field or per-logic-tick.
    static const bool on = std::getenv("PS2_ADV_TRACE") != nullptr;
    if (!on) return;
    static unsigned long long last = ~0ull;
    static int shown = 0;
    const unsigned long long f = frame_count();
    if (f != last) { last = f; shown = 0; }
    if (tempo != 0.0f && shown++ >= 16) return;
    std::fprintf(stderr, "[adv] f%llu obj %08X tempo %.6f\n", f, obj, tempo);
}

void probe_rate(const char *tag) {
    // Generic porting diagnostic: PS2_RATE_TRACE=1 prints how many times a
    // marked guest entry runs per field, to tell 30 Hz paths from 60 Hz paths.
    static const bool on = std::getenv("PS2_RATE_TRACE") != nullptr;
    if (!on) return;
    struct Slot { const char *tag; unsigned long long frame; unsigned count; };
    static Slot slots[16];
    static int n = 0;
    const unsigned long long f = frame_count();
    for (int i = 0; i < n; ++i) {
        if (slots[i].tag != tag) continue;
        if (slots[i].frame == f) { ++slots[i].count; return; }
        if (slots[i].count) std::fprintf(stderr, "[rate] f%llu %s %u scene %08X\n",
                                          slots[i].frame, tag, slots[i].count, g_scene_delta);
        slots[i].frame = f; slots[i].count = 1;
        return;
    }
    if (n < 16) { slots[n++] = {tag, f, 1}; }
}

void probe_unit(const char *unit, unsigned entry, std::uint32_t r4, std::uint32_t r5) {
    static const bool on = std::getenv("PS2_ANIM_DEBUG") != nullptr;
    if (!on) return;
    static int n[8] = {0};
    const int slot = unit[0] == '8' ? (unit[1] == '9' ? 0 : 1) : (unit[1] == 'B' ? 2 : 3);
    if (n[slot]++ > 60) return;
    std::fprintf(stderr, "[probe%s] f%llu entry %u r4 %08X r5 %08X\n", unit,
                 (unsigned long long)frame_count(), entry, r4, r5);
}

namespace {
// Keeps the skeletal animation at the native wall-clock rate while the retime
// runs the logic twice per field. The phases are fixed-point (8.8) counters
// advanced by 0x100 per update; we detect the ones that integrate 0x100 on two
// consecutive updates and remove half of that advance every field.
void anim_autoscale(bool driving) {
    // The skeletal animation phases are fixed-point (8.8) counters that advance
    // 0x100 per logic update. With the retime running the logic twice per field
    // they advance twice as fast. Detect the counters that integrate 0x100 on
    // two consecutive updates and remove the surplus once per field.
    //
    // Safety: only the character/effect heap is touched (0x00C00000..0x00D00000,
    // where every animation phase observed lives), only words that still hold a
    // small phase are adjusted, an address is dropped as soon as its value
    // leaves the phase range (the heap is reused and may hold a pointer), and
    // the value is never allowed to go negative. Without these guards the
    // adjustment corrupted pointers and the game jumped to unmapped addresses.
    static std::vector<std::uint32_t> phase;
    static std::uint8_t *prev = nullptr;
    static int stage = 0;
    static unsigned refresh = 0;
    static constexpr std::uint32_t kHeapLo = 0x00C00000u, kHeapHi = 0x00D00000u;
    static constexpr std::uint32_t kHeapSize = kHeapHi - kHeapLo;
    static constexpr std::int32_t kPhaseMax = 0x80000;
    // Disabled by default: the runtime detector also matches counters that are
    // not animation phases, and adjusting those corrupted model data (body parts
    // disappeared). Re-enable with PS2_ANIM_SCALE=1 only for experiments.
    static const bool on = std::getenv("PS2_ANIM_SCALE") != nullptr;
    static bool was_driving = false;
    if (!on) return;
    if (!driving) {
        // A load or transition can relocate the whole heap; drop everything and
        // re-detect from scratch when gameplay resumes.
        if (was_driving) {
            was_driving = false;
            phase.clear();
            phase.shrink_to_fit();
            if (prev) { std::free(prev); prev = nullptr; }
            stage = 0;
            refresh = 0;
        }
        return;
    }
    was_driving = true;
    if (stage >= 2 && ++refresh >= 600) { stage = 0; refresh = 0; }
    if (stage < 2) {
        if (!prev) {
            prev = static_cast<std::uint8_t *>(std::malloc(kHeapSize));
            if (!prev) { stage = 2; return; }
            std::memcpy(prev, g_ram + kHeapLo, kHeapSize);
            stage = 1;
            return;
        }
        // Two consecutive updates must both show +0x100 before an address is
        // accepted, which filters one-off changes.
        static int passes = 0;
        std::vector<std::uint32_t> keep;
        const bool first = passes == 0;
        for (std::uint32_t a = kHeapLo; a + 4 <= kHeapHi; a += 4) {
            std::int32_t before, now;
            std::memcpy(&before, prev + (a - kHeapLo), 4);
            std::memcpy(&now, g_ram + a, 4);
            if (before < 0 || before > kPhaseMax || now - before != 256) continue;
            if (!first && !std::binary_search(phase.begin(), phase.end(), a)) continue;
            keep.push_back(a);
        }
        phase.swap(keep);   // replace: stale or unsafe entries disappear
        std::memcpy(prev, g_ram + kHeapLo, kHeapSize);
        if (++passes >= 2) {
            stage = 2;
            passes = 0;
            std::free(prev), prev = nullptr;
            if (const char *dump = std::getenv("PS2_ANIM_SCALE_DUMP")) {
                if (std::FILE *f = std::fopen(dump, "w")) {
                    for (std::size_t i = 0; i < phase.size(); ++i)
                        std::fprintf(f, "%zu %08X\n", i, phase[i]);
                    std::fclose(f);
                }
                std::fprintf(stderr, "[animscale] list dumped to %s (%zu)\n", dump, phase.size());
            }
        }
        return;
    }
    // 0x100 per update must become 0x100/div per update (60 Hz -> half).
    const int div = std::max(1, (g_options.hz + 15) / 30);
    const int drop = 256 - 256 / div;
    // PS2_ANIM_SCALE_LIST=first,last restricts the adjustment to that index
    // range of the detected list, which allows bisecting it.
    // PS2_ANIM_SCALE_ADDRS=<file> restricts the adjustment to the addresses in
    // that file (used to test the groups by writer PC).
    static std::vector<std::uint32_t> only;
    static const bool only_init = [] {
        if (const char *f = std::getenv("PS2_ANIM_SCALE_ADDRS")) {
            std::ifstream in(f);
            std::string line;
            while (std::getline(in, line)) {
                std::uint32_t a = 0;
                if (std::sscanf(line.c_str(), "%x", &a) == 1) only.push_back(a);
            }
        }
        return true;
    }();
    (void)only_init;
    if (!only.empty()) {
        for (std::uint32_t a : only) {
            std::int32_t v;
            std::memcpy(&v, g_ram + a, 4);
            if (v < drop || v > kPhaseMax) continue;
            v -= drop;
            std::memcpy(g_ram + a, &v, 4);
        }
        return;
    }
    static std::size_t lo = 0, hi = ~std::size_t(0);
    static const bool range_init = [] {
        if (const char *r = std::getenv("PS2_ANIM_SCALE_LIST")) {
            unsigned a = 0, b = 0;
            if (std::sscanf(r, "%u,%u", &a, &b) == 2) { lo = a; hi = b; }
        }
        return true;
    }();
    (void)range_init;
    const std::size_t end = std::min(phase.size(), hi);
    for (std::size_t i = lo; i < end; ++i) {
        const std::uint32_t a = phase[i];
        std::int32_t v;
        std::memcpy(&v, g_ram + a, 4);
        if (v < drop || v > kPhaseMax) continue;   // not a phase any more
        v -= drop;
        std::memcpy(g_ram + a, &v, 4);
    }
}
}

void clock_log(std::uint32_t obj, float dt, float acc_after) {
    static const bool on = std::getenv("PS2_CLOCK_LOG") != nullptr;
    if (!on) return;
    static int n = 0;
    if (n++ > 320) return;
    std::int32_t idx = 0, lim = 0;
    std::memcpy(&idx, g_ram + ((obj + 12u) & (kRamSize - 1)), 4);
    std::memcpy(&lim, g_ram + ((obj + 2u) & (kRamSize - 1)), 4);
    std::fprintf(stderr, "[clock] f%llu obj=%08X dt=%.5f acc_after=%.6f idx=%d lim=%d\n",
                 (unsigned long long)frame_count(), obj, static_cast<double>(dt),
                 static_cast<double>(acc_after), idx, lim);
}

void ramdiff_tick(unsigned long long tick) {
    static const char *spec = std::getenv("PS2_RAMDIFF");
    if (!spec) return;
    static unsigned long long start = ~0ull;
    static bool by_frame = false;
    static int shots = 0;
    static std::uint8_t *snap[3] = {nullptr, nullptr, nullptr};
    if (start == ~0ull) {
        if (spec[0] == 'f') {
            // PS2_RAMDIFF=f<frame>: snapshot at the first logic updates at/after
            // that emulated frame (used to sample a specific screen/state).
            by_frame = true;
            start = std::strtoull(spec + 1, nullptr, 0);
        } else {
            unsigned long long v = 0;
            if (std::sscanf(spec, "%llu", &v) != 1) { start = 0; } else { start = v; }
        }
    }
    const unsigned long long now = by_frame ? frame_count() : tick;
    if (now < start || shots >= 3) return;
    snap[shots] = static_cast<std::uint8_t *>(std::malloc(kRamSize));
    if (!snap[shots]) return;
    std::memcpy(snap[shots], g_ram, kRamSize);
    ++shots;
    if (shots < 3) return;
    std::fprintf(stderr, "[ramdiff] comparing updates %llu..%llu\n", start, start + 2);
    int printed = 0;
    for (std::uint32_t a = 0x400000u; a + 4 <= kRamSize && printed < 20000; a += 4) {
        float f0, f1, f2;
        std::memcpy(&f0, snap[0] + a, 4);
        std::memcpy(&f1, snap[1] + a, 4);
        std::memcpy(&f2, snap[2] + a, 4);
        const float d1 = f1 - f0, d2 = f2 - f1;
        if (!(f0 > -4000.0f && f0 < 4000.0f && f1 > -4000.0f && f1 < 4000.0f && f2 > -4000.0f && f2 < 4000.0f)) continue;
        const float ad = d1 < 0 ? -d1 : d1;
        if (ad < 1e-5f || ad > 5.0f) continue;
        const float dd = (d1 > d2 ? d1 - d2 : d2 - d1);
        if (d1 * d2 <= 0.0f) continue;
        if (dd > 0.15f * ad) continue;
        std::fprintf(stderr, "[ramdiff] addr %08X f %.6f %.6f %.6f delta %.6f\n", a, f0, f1, f2, d1);
        ++printed;
        continue;
    }
    int printed_int = 0;
    for (std::uint32_t a = 0x400000u; a + 4 <= kRamSize && printed_int < 20000; a += 4) {
        std::int32_t i0, i1, i2;
        std::memcpy(&i0, snap[0] + a, 4);
        std::memcpy(&i1, snap[1] + a, 4);
        std::memcpy(&i2, snap[2] + a, 4);
        if (i0 < -1 || i0 > 0x7FFFFF || i1 < -1 || i1 > 0x7FFFFF || i2 < -1 || i2 > 0x7FFFFF) continue;
        const std::int32_t e1 = i1 - i0, e2 = i2 - i1;
        if (e1 == 0 || e1 != e2) continue;
        std::fprintf(stderr, "[ramdiff] addr %08X i %d %d %d step %d\n", a, i0, i1, i2, e1);
        ++printed_int;
    }
    if (const char *fr = std::getenv("PS2_RAMDIFF_FLOATS")) {
        // List every float in the given range that changed between the first
        // two snapshots, regardless of linearity (morph weights oscillate).
        unsigned a = 0, b = 0;
        if (std::sscanf(fr, "%x,%x", &a, &b) == 2 && b > a) {
            int n = 0;
            for (std::uint32_t x = a; x + 4 <= b && n < 2000; x += 4) {
                float f0, f1;
                std::memcpy(&f0, snap[0] + x, 4);
                std::memcpy(&f1, snap[1] + x, 4);
                if (f0 == f1) continue;
                if (!(f0 == f0) || !(f1 == f1)) continue;   // NaN
                if (f0 == 0.0f && f1 == 0.0f) continue;
                const float af0 = f0 < 0 ? -f0 : f0, af1 = f1 < 0 ? -f1 : f1;
                if (!(af0 > 0.0001f && af0 < 16.0f && af1 > 0.0001f && af1 < 16.0f)) continue;
                std::fprintf(stderr, "[ramdf] %08X %.6f %.6f\n", x, f0, f1);
                ++n;
            }
            std::fprintf(stderr, "[ramdf] %d float(s)\n", n);
        }
    }
    for (int i = 0; i < 3; ++i) { std::free(snap[i]); snap[i] = nullptr; }
    std::fprintf(stderr, "[ramdiff] %d float(s), %d int(s)\n", printed, printed_int);
}

void anim_debug(int kind, std::uint32_t obj, float phase) {
    static const bool on = std::getenv("PS2_ANIM_DEBUG") != nullptr;
    if (!on) return;
    if (kind == 156) {
        static int n156 = 0;
        if (n156++ > 200) return;
        std::fprintf(stderr, "[animdbg] f%llu model %08X nodes:", (unsigned long long)frame_count(), obj);
        for (int i = 0; i < 20; ++i) {
            std::uint32_t node = 0;
            std::memcpy(&node, g_ram + ((obj + 108u + static_cast<std::uint32_t>(i) * 4u) & (kRamSize - 1)), 4);
            std::fprintf(stderr, " %08X", node);
        }
        std::fprintf(stderr, "\n");
        return;
    }
    static int counts[512] = {0};
    const int k = (kind >= 0 && kind < 512) ? kind : 511;
    if (++counts[k] > 30) return;
    std::fprintf(stderr, "[animdbg] kind=%d obj=%08X phase=%.3f tick=%d active=%d frame=%llu\n",
                 kind, obj, phase, g_anim_content_tick ? 1 : 0, g_retime_active ? 1 : 0,
                 (unsigned long long)frame_count());
}
// One-shot phase jump applied to animation node clocks when the retime starts
// driving after a load/transition (aligns them with the original 30 fps phase).
int g_retime_anim_jump = [] {
    const char *e = std::getenv("PS2_RETIME_JUMP");
    return e ? static_cast<int>(std::strtol(e, nullptr, 0)) : 0x300;
}();
int g_retime_anim_jump_frames = 0;

Cpu g_cpu;
Options g_options;

std::uint64_t frame_cycles() { return kEeClock / (g_options.pal ? 50u : 60u); }

namespace {

constexpr std::int64_t kMaxSlice = 20000;

struct Event {
    int id;
    std::uint64_t at;
    std::function<void()> action;
};

std::uint64_t g_base = 0;
std::int64_t g_given = 0;
std::vector<Event> g_events;
bool g_halted = false;
std::string g_halt_reason;
std::uint64_t g_frames = 0;
bool g_new_frame = false;
std::uint64_t g_last_prims = 0;
std::uint64_t g_iop_synced = 0;
bool g_state_request = false;
bool g_resumed = false;
// 0 = none, 1 = save, 2 = load. Set by the host UI and consumed by run().
std::atomic<int> g_state_action{0};
std::mutex g_state_action_mutex;
std::string g_state_action_path;

// Graphics API/renderer restart: the host sets the request, run() saves the
// machine and halts, then main() re-executes the game with --load-state.
std::atomic<bool> g_restart_request{false};
std::atomic<bool> g_restart_ready{false};
std::mutex g_restart_mutex;
std::string g_restart_path;

bool g_loop_stats = false;
const bool g_gpu_sync = std::getenv("PS2_GPU_SYNC") != nullptr;
// PS2_PERF keeps the same timers as PS2_LOOP_STATS but prints a single
// summary at exit instead of one line per frame. jogar.bat sets it so every
// last_run.log tells us whether the EE, the IOP or the GPU is the bottleneck.
// Read in boot(), not at static init: the Android host sets its environment
// from SDL_main, after the shared library constructors have already run.
bool g_perf_stats = false;
bool g_timing = false;
double g_sum_ev = 0, g_sum_iop = 0, g_sum_sif = 0, g_sum_svc = 0, g_sum_disp = 0, g_sum_idle = 0;
std::uint64_t g_sum_frames = 0;
std::chrono::steady_clock::time_point g_perf_start{};
double g_perf_idle0 = 0;
std::uint64_t g_perf_wait0 = 0;
std::uint64_t g_perf_disc0 = 0, g_perf_discb0 = 0;
std::uint64_t g_perf_vu0 = 0;
std::clock_t g_perf_cpu0 = 0;

// Process CPU time (all threads), in milliseconds. std::clock() is wall time
// on Mingw, so use GetProcessTimes there.
static double process_cpu_ms() {
#ifdef _WIN32
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) return 0.0;
    ULARGE_INTEGER k, u;
    k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    return static_cast<double>(k.QuadPart + u.QuadPart) / 10000.0;
#else
    return static_cast<double>(std::clock()) / CLOCKS_PER_SEC * 1000.0;
#endif
}
double g_iop_ms = 0, g_sif_ms = 0, g_svc_ms = 0, g_disp_ms = 0, g_ev_ms = 0, g_idle_ms = 0;
std::uint64_t g_disp_calls = 0;
// Time the host spends in on_vblank waiting (pacing + present queue), split so
// a 2-slot frame can be told apart from real emulation work.
double g_wait_pace_ms = 0, g_wait_present_ms = 0;
// Main (render/present) thread: time inside render_pending and inside the
// idle waits, so the present side can be attributed too.
double g_main_render_ms = 0, g_main_wait_ms = 0;
double g_rp_drain0 = 0, g_rp_present0 = 0;
double g_present_acq0 = 0, g_present_sub0 = 0, g_present_surf0 = 0;
std::uint64_t g_iop_calls = 0;

std::uint64_t next_event_time() {
    std::uint64_t t = UINT64_MAX;
    for (const Event &e : g_events) t = std::min(t, e.at);
    return t;
}

void run_due_events() {
    sync_iop();
    for (;;) {
        const std::uint64_t t = now();
        auto it = std::min_element(g_events.begin(), g_events.end(), [](const Event &a, const Event &b) { return a.at < b.at; });
        if (it == g_events.end() || it->at > t) return;
        auto action = std::move(it->action);
        g_events.erase(it);
        action();
    }
}

void refill(Cpu &c) {
    const std::uint64_t t = now(), next = next_event_time();
    std::int64_t slice = kMaxSlice;
    if (next != UINT64_MAX) slice = std::clamp<std::int64_t>(static_cast<std::int64_t>(next - std::min(next, t)), 1, kMaxSlice);
    set_budget(c, slice);
}


void dump_frame() {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!gs::display(rgba, w, h)) return;
    char name[512];
    std::snprintf(name, sizeof name, "%s/frame_%05llu.ppm", g_options.frames_dir.c_str(), static_cast<unsigned long long>(g_frames));
    std::FILE *f = std::fopen(name, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (std::uint32_t p : rgba) {
        const std::uint8_t px[3] = {static_cast<std::uint8_t>(p), static_cast<std::uint8_t>(p >> 8), static_cast<std::uint8_t>(p >> 16)};
        std::fwrite(px, 1, 3, f);
    }
    std::fclose(f);
}

void apply_presses() {
    {
        // Diagnostic: some save states carry a slightly off-centre stick; force
        // all axes to the neutral value so a stale state cannot drive menus.
        static const bool center = std::getenv("PS2_PAD_CENTER") != nullptr;
        if (center) for (int a = 0; a < 4; ++a) iop::sio2::set_axis(0, a, 0x80);
    }
    if (!g_options.presses.empty()) {
        std::uint16_t mask = 0;
        std::uint8_t stick = 0;
        for (const Press &p : g_options.presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) {
                mask |= p.buttons;
                stick |= p.stick;
            }
        iop::sio2::set_buttons(0, mask);
        iop::sio2::set_axis(0, 2, (stick & 4u) ? 0x00 : (stick & 8u) ? 0xFF : 0x80);
        iop::sio2::set_axis(0, 3, (stick & 1u) ? 0x00 : (stick & 2u) ? 0xFF : 0x80);
    }
    if (!g_options.axis_presses.empty()) {
        // Outside a hold the stick rests; within one it takes the given tilt.
        std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
        for (const AxisPress &p : g_options.axis_presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) axes[p.axis] = p.value;
        for (int a = 0; a < 4; ++a) iop::sio2::set_axis(0, a, axes[a]);
    }
}

void time_frames() {
    static const char *spec = std::getenv("PS2_TIME");
    if (!spec) return;
    static const std::uint64_t from = std::strtoull(spec, nullptr, 10);
    static const std::uint64_t count = std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 500;
    static std::chrono::steady_clock::time_point start;
    if (g_frames == from) {
        gs::flush_and_wait();
        start = std::chrono::steady_clock::now();
    } else if (g_frames == from + count) {
        gs::flush_and_wait();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::fprintf(stderr, "[time] frames %llu-%llu: %.2f ms per frame\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(from + count), ms / static_cast<double>(count));
    }
}

void apply_fov_impl() {
// Optional aspect-driven FOV. The widescreen cheat is a static value for
// one aspect; PS2_FOV_ASPECT (or PS2_PRESENT_AR) recomputes the X scale for
// the current aspect and writes it after the file patches, so it wins.
const char *fov_env = std::getenv("PS2_FOV_ASPECT");
if (!fov_env) fov_env = std::getenv("PS2_PRESENT_AR");
if (fov_env && std::strcmp(fov_env, "Auto") == 0) fov_env = std::getenv("PS2_DEVICE_AR");
if (menu_screen_native_aspect()) fov_env = "4:3";
if (fov_env && std::strcmp(fov_env, "fit") != 0) {
    float a = 0.0f, b = 0.0f, aspect = 0.0f;
    if (std::sscanf(fov_env, "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f) aspect = a / b;
    else {
        const float v = std::atof(fov_env);
        if (v > 0.5f && v < 8.0f) aspect = v;
    }
    float xscale = 0.0f;
    if (const char *fs = std::getenv("PS2_FOV_SCALE")) xscale = static_cast<float>(std::atof(fs));
    else if (aspect > 0.5f) xscale = (4.0f / 3.0f) / aspect;
    if (xscale > 0.3f && xscale < 1.5f) {
        const std::uint32_t bits = [&] {
            std::uint32_t v;
            std::memcpy(&v, &xscale, 4);
            return v;
        }();
        st32(0x00B3EF14u, bits);
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[fov] aspect %s -> xscale %.6f (0x%08X)\n", fov_env, xscale, bits);
        }
    }
}
}

void apply_patches(bool boot) {
    static const bool log = std::getenv("PS2_PATCH_LOG") != nullptr;
    static std::uint64_t applies[2] = {0, 0};
    if (!g_options.patches.empty()) {
        const std::uint64_t n = ++applies[boot ? 1 : 0];
        if (log && (n <= 3 || n % 600 == 0)) {
            std::fprintf(stderr, "[patch] apply boot=%d #%llu (%zu patch%s)\n", boot ? 1 : 0,
                         static_cast<unsigned long long>(n), g_options.patches.size(),
                         g_options.patches.size() == 1 ? "" : "es");
        }
        for (const Patch &p : g_options.patches) {
            if (boot ? p.place == 1 : p.place == 0) continue;
            switch (p.bytes) {
            case 1: st8(p.address, static_cast<std::uint8_t>(p.value)); break;
            case 2: st16(p.address, static_cast<std::uint16_t>(p.value)); break;
            case 4: st32(p.address, static_cast<std::uint32_t>(p.value)); break;
            default: st64(p.address, p.value); break;
            }
            if (log && (n <= 3 || n % 600 == 0)) {
                std::fprintf(stderr, "[patch]   place %u addr %08X bytes %u value %08X -> memory %08X\n",
                             p.place, p.address, p.bytes, static_cast<std::uint32_t>(p.value),
                             ld32(p.address & 0x0FFFFFFFu));
            }
        }
    }
    apply_fov_impl();
}

void dump_ram_series() {
    static bool init = false;
    static std::string dir, hash_path;
    static std::vector<unsigned long long> frames;
    if (!init) {
        init = true;
        if (const char *d = std::getenv("PS2_RAM_SERIES")) dir = d;
        if (const char *h = std::getenv("PS2_RAM_HASH")) hash_path = h;
        if (const char *f = std::getenv("PS2_RAM_FRAMES")) {
            const std::string list = f;
            std::size_t at = 0;
            while (at <= list.size()) {
                const std::size_t comma = list.find(',', at);
                const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                if (!item.empty()) frames.push_back(std::strtoull(item.c_str(), nullptr, 10));
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
        }
    }
    if (dir.empty() && hash_path.empty()) return;
    if (std::find(frames.begin(), frames.end(), g_frames) == frames.end()) return;
    if (!hash_path.empty()) {
        std::uint64_t h = 1469598103934665603ull;
        for (std::uint32_t i = 0; i < kRamSize; ++i) {
            h ^= g_ram[i];
            h *= 1099511628211ull;
        }
        if (std::FILE *f = std::fopen(hash_path.c_str(), "a")) {
            std::fprintf(f, "%llu %016llx\n", static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(h));
            std::fclose(f);
        }
    }
    if (dir.empty()) return;
    char name[512];
    std::snprintf(name, sizeof name, "%s/ram_%05llu.bin", dir.c_str(), static_cast<unsigned long long>(g_frames));
    if (std::FILE *f = std::fopen(name, "wb")) {
        std::fwrite(g_ram, 1, kRamSize, f);
        std::fclose(f);
    }
    // Generic porting diagnostic: also snapshot the 16 KB scratchpad, since the
    // scratchpad holds the CPU pose/scene state that the scene builder reads.
    std::snprintf(name, sizeof name, "%s/spr_%05llu.bin", dir.c_str(), static_cast<unsigned long long>(g_frames));
    if (std::FILE *f = std::fopen(name, "wb")) {
        std::fwrite(g_spr, 1, kScratchpadSize, f);
        std::fclose(f);
    }
}

std::mutex g_present_log_mutex;
std::FILE *g_present_log = nullptr;
bool g_present_log_init = false;
std::chrono::steady_clock::time_point g_present_log_start;
void present_log(char kind, int mode) {
    if (!g_present_log_init) {
        g_present_log_init = true;
        if (const char *path = std::getenv("PS2_PRESENT_LOG")) {
            g_present_log = std::fopen(path, "w");
            if (g_present_log) {
                g_present_log_start = std::chrono::steady_clock::now();
                std::fprintf(g_present_log, "kind,us,mode,frame\n");
            }
        }
    }
    if (!g_present_log) return;
    std::lock_guard<std::mutex> lock(g_present_log_mutex);
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - g_present_log_start).count();
    std::fprintf(g_present_log, "%c,%lld,%d,%llu\n", kind, static_cast<long long>(us), mode,
                 static_cast<unsigned long long>(g_frames));
    std::fflush(g_present_log);
}

void vblank() {
    present_log('V', 0);
    ++g_frames;
    {
        // Diagnostic: measure how many logic updates (thread 7 wakeups) the
        // engine performs per video field. PS2_LOGIC_RATE=1 prints one line
        // every 300 fields; with the retime off this is the native rate.
        static const bool lr = std::getenv("PS2_LOGIC_RATE") != nullptr;
        static std::uint64_t last_f = 0, last_u = 0;
        if (lr && g_frames % 300 == 0) {
            const std::uint64_t up = kernel::logic_updates();
            if (last_f) {
                const double df = static_cast<double>(g_frames - last_f);
                std::fprintf(stderr, "[logic] %llu fields, %llu updates (%.3f per field)\n",
                             static_cast<unsigned long long>(g_frames - last_f),
                             static_cast<unsigned long long>(up - last_u),
                             static_cast<double>(up - last_u) / df);
            }
            last_f = g_frames;
            last_u = up;
        }
    }
    if (g_timing) {
        if (g_loop_stats) {
            // Wall time since the previous vblank plus the VU thread's idle
            // delta, so the 2-slot frames can be attributed (EE vs VU vs wait).
            static std::chrono::steady_clock::time_point last_wall{};
            static double last_vu_idle = 0.0;
            static bool have_prev = false;
            const auto now_wall = std::chrono::steady_clock::now();
            const double wall = have_prev ? std::chrono::duration<double, std::milli>(now_wall - last_wall).count() : 0.0;
            const double vu_idle = vu_thread_idle_ms();
            const double vu_delta = have_prev ? vu_idle - last_vu_idle : 0.0;
            last_wall = now_wall;
            last_vu_idle = vu_idle;
            have_prev = true;
            double drain = 0.0, present_cb = 0.0, drain_now = 0.0, present_now = 0.0;
            double acq = 0.0, sub = 0.0, surf = 0.0;
            double gpusync_ms = 0.0;
            if (g_gpu_sync) {
                // PS2_GPU_SYNC=1: wait for the GPU to finish this frame and
                // report how long that took (the real GPU cost of the frame).
                const auto t0 = std::chrono::steady_clock::now();
                gs::flush_and_wait();
                gpusync_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            }
            gs::render_pending_stats(drain_now, present_now);
            drain = drain_now - g_rp_drain0;
            present_cb = present_now - g_rp_present0;
            g_rp_drain0 = drain_now;
            g_rp_present0 = present_now;
            double acq_now = 0.0, sub_now = 0.0, surf_now = 0.0;
            gs::gpu_present_stats(acq_now, sub_now, surf_now);
            acq = acq_now - g_present_acq0;
            sub = sub_now - g_present_sub0;
            surf = surf_now - g_present_surf0;
            g_present_acq0 = acq_now;
            g_present_sub0 = sub_now;
            g_present_surf0 = surf_now;
            std::fprintf(stderr, "[loop] frame %llu wall %.2f vu_idle %.2f ev %.2f (iop %.2f sif %.2f calls %llu) svc %.2f disp %.2f calls %llu idle %.2f pace %.2f present %.2f main %.2f main_wait %.2f | drain %.2f present_cb %.2f | acq %.2f sub %.2f surf %.2f gpu %.2f\n",
                         (unsigned long long)g_frames, wall, vu_delta, g_ev_ms, g_iop_ms, g_sif_ms, (unsigned long long)g_iop_calls, g_svc_ms, g_disp_ms, (unsigned long long)g_disp_calls, g_idle_ms, g_wait_pace_ms, g_wait_present_ms, g_main_render_ms, g_main_wait_ms, drain, present_cb, acq, sub, surf, gpusync_ms);
        }
        if (!g_sum_frames) { g_perf_start = std::chrono::steady_clock::now(); g_perf_idle0 = vu_thread_idle_ms(); g_perf_wait0 = gs::queue::producer_wait_ns(); g_perf_cpu0 = static_cast<std::clock_t>(process_cpu_ms());
            g_perf_disc0 = disc::read_ns(); g_perf_discb0 = disc::read_bytes(); g_perf_vu0 = vu::aot_misses(); }
        g_sum_ev += g_ev_ms; g_sum_iop += g_iop_ms; g_sum_sif += g_sif_ms;
        g_sum_svc += g_svc_ms; g_sum_disp += g_disp_ms; g_sum_idle += g_idle_ms;
        ++g_sum_frames;
        g_iop_ms = g_sif_ms = g_svc_ms = g_disp_ms = g_ev_ms = g_idle_ms = 0; g_disp_calls = 0;
        g_iop_calls = 0;
        g_wait_pace_ms = g_wait_present_ms = 0;
        g_main_render_ms = g_main_wait_ms = 0;
    }
    if (const char *b = g_env_bench) {
        static unsigned long long from = 0, to = 0;
        static std::chrono::steady_clock::time_point start;
        static double idle0 = 0.0;
        static bool init = false, started = false;
        if (!init) {
            unsigned long long a = 0, z = 0;
            if (std::sscanf(b, "%llu,%llu", &a, &z) == 2) { from = a; to = z; }
            init = true;
        }
        if (!started && g_frames >= from) { start = std::chrono::steady_clock::now(); idle0 = vu_thread_idle_ms(); started = true; }
        if (g_frames == to) {
            const double wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const double idle = vu_thread_idle_ms() - idle0;
            const double n = static_cast<double>(to - from);
            std::fprintf(stderr, "[bench] frames %llu..%llu wall %.1f ms (%.2f ms/frame) VU idle %.1f ms busy %.2f ms/frame\n",
                         from, to, wall, wall / n, idle, (wall - idle) / n);
        }
    }
    if (const char *tl = g_env_bench_tl) {
        static unsigned long long start = 0, step = 100;
        static std::chrono::steady_clock::time_point last;
        static bool init = false;
        if (!init) {
            unsigned long long a = 0, s = 100;
            if (std::sscanf(tl, "%llu,%llu", &a, &s) == 2) { start = a; step = s ? s : 100; }
            last = std::chrono::steady_clock::now();
            init = true;
        }
        if (g_frames >= start && (g_frames - start) % step == 0 && g_frames > start) {
            const auto now = std::chrono::steady_clock::now();
            const double wall = std::chrono::duration<double, std::milli>(now - last).count();
            last = now;
            std::fprintf(stderr, "[tl] frame %llu wall %.1f ms (%.2f ms/frame)\n",
                         static_cast<unsigned long long>(g_frames), wall, wall / static_cast<double>(step));
        }
    }
    dump_ram_series();
    time_frames();
    // PS2_LOAD_STATE_AT=<frame>:<path>: load a state with the game already
    // running (the in-game menu path). Reproduces the first frames after a
    // state load, when streamed textures may still be missing from VRAM.
    if (const char *lsa = std::getenv("PS2_LOAD_STATE_AT")) {
        static bool loaded = false;
        if (!loaded) {
            const unsigned long long at = std::strtoull(lsa, nullptr, 10);
            if (g_frames >= at) {
                loaded = true;
                const char *colon = std::strchr(lsa, ':');
                if (colon && colon[1]) {
                    std::fprintf(stderr, "[state] deferred load at frame %llu <- %s\n",
                                 static_cast<unsigned long long>(g_frames), colon + 1);
                    request_load_state(colon + 1);
                }
            }
        }
    }
    // PS2_OUT_AT=<frame>:<W>x<H>: change the configured Resolution at run time
    // (what the Recomp Settings menu does). Used to verify that the GSdx
    // backend follows a resolution change made after the game started.
    if (const char *oa = std::getenv("PS2_OUT_AT")) {
        static bool done = false;
        unsigned long long at = 0;
        unsigned w = 0, h = 0;
        if (!done && std::sscanf(oa, "%llu:%ux%u", &at, &w, &h) == 3 && g_frames >= at && w && h) {
            done = true;
            std::fprintf(stderr, "[out] frame %llu: resolution -> %ux%u\n", static_cast<unsigned long long>(g_frames), w, h);
            g_options.out_width = static_cast<int>(w);
            g_options.out_height = static_cast<int>(h);
            set_render_scale_for_size(w, h);
        }
    }
    // PS2_SCALE_AT=<frame>:<scale>[,<frame>:<scale>...]: change the internal
    // scale at run time, the same path the Recomp Settings resolution change
    // takes (set_scale rewrites VRAM and recreates the device resources).
    if (const char *sa = std::getenv("PS2_SCALE_AT")) {
        static std::vector<std::pair<unsigned long long, int>> plan = [] {
            std::vector<std::pair<unsigned long long, int>> out;
            const char *p = std::getenv("PS2_SCALE_AT");
            while (p && *p) {
                unsigned long long at = 0;
                int scale = 0;
                const int used = 0;
                (void)used;
                if (std::sscanf(p, "%llu:%d", &at, &scale) == 2 && scale > 0) out.emplace_back(at, scale);
                p = std::strchr(p, ',');
                if (p) ++p;
            }
            return out;
        }();
        for (std::pair<unsigned long long, int> &step : plan) {
            if (step.first && g_frames >= step.first) {
                const unsigned long long at = step.first;
                step.first = 0;
                std::fprintf(stderr, "[scale] frame %llu: %u -> %d\n",
                             static_cast<unsigned long long>(at), internal_scale(), step.second);
                set_render_scale(static_cast<unsigned>(step.second));
            }
        }
    }
    apply_presses();
    apply_patches(false);
    const std::uint64_t prims = gs::primitives_drawn();
    g_new_frame = prims != g_last_prims;
    g_last_prims = prims;
    if (g_options.on_vblank) g_options.on_vblank();
    iop::sio2::flush_cards();
    if (g_options.trace_iop_modules && g_frames % 25 == 0) std::fprintf(stderr, "[frame] %llu prims %llu\n", static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(gs::primitives_drawn()));
    if (const char *range = g_env_frame_range) {
        unsigned long long a = 0, z = 0;
        if (std::sscanf(range, "%llu,%llu", &a, &z) == 2 && g_frames >= a && g_frames <= z) dump_frame();
    }
    if (!g_options.frames_dir.empty() && g_options.frame_every && g_frames % g_options.frame_every == 0) dump_frame();
    hw::vblank_start();
    iop::vblank(true);
    schedule(hw::kEventVblankEnd + 100, now() + hblank_cycles() * 22u, [] { iop::vblank(false); });
    kernel::on_vblank_start();
    if (g_env_retime_anim) {
        static const std::uint32_t anim_lui[] = {0x76CEC0u, 0x76CED4u, 0x76CF14u, 0x76CF30u, 0x76CF4Cu};
        for (std::uint32_t a : anim_lui) store<std::uint32_t>(g_ram + a, 0x3C023F00u); // lui $2, 0x3F00 (0.5)
    }
    if (g_env_retime_test) {
        // Experimental movement retiming: halve the Master Mode walk/run speeds.
        store<float>(g_ram + 0x89A0A0u + 32u, 2.35f);
        store<float>(g_ram + 0x89A0A0u + 36u, 15.0f);
        if (g_env_retime_dt) {
            store<float>(g_ram + 0x89A0A0u + 56u, 0.02f);
            store<float>(g_ram + 0x89A0A0u + 60u, 0.01f);
        }
    }
    if (const char *fw = g_env_force_wake) {
        const int id = std::atoi(fw);
        if (id > 0) kernel::force_wake(id);
    }
    const bool native_pal = g_options.pal;
    gen::g_time_scale = (!g_retime_enabled || native_pal) ? anim_dt_scale() : g_retime_scale;
    const bool retime = g_retime_enabled && !native_pal;
    // g_retime_active means "the retime is driving the logic THIS frame", not
    // just "enabled". During loads/transitions the beat gate turns the extra
    // updates off; the animation clock must then advance at the native rate or
    // the node timelines lose phase (feet slide / wrong rhythm).
    bool retime_driving = false;
    if (retime) {
        // Only run the double-rate logic while the engine is actually in its
        // gameplay loop. The vblank chain wakes the logic dispatcher (thread 7)
        // every second field; during loads/transitions that beat disappears, so
        // staying within a few frames of the last beat keeps us out of the
        // non-re-entrant load paths.
        const unsigned long long beat = kernel::logic_beat_frame();
        // The engine's own vblank wake can drift to ~1 per 32 fields once we
        // inject one update per field, so keep the gate wide enough to cover
        // it. A load/transition has no beat at all, hence the 120-field guard.
        // Loads and file streaming are not re-entrant: keep the extra update
        // off for half a second after any file I/O so a load cannot run twice.
        const bool quiet_after_io = g_frames - g_last_file_io_frame > 30;
        // Scene/ADV clocks (face, mouth, dialogue timers) are tick-driven and
        // not all halfsteppable. Gameplay uses a 0x100 node delta; story scenes
        // use 0x133/0x170, so drop to the native 30 Hz logic there to keep them
        // in sync with the audio instead of running them at 2x.
        // Cutscenes now run at the native 60 Hz logic: the tick-driven ADV
        // sprite layer and the dialogue typewriter are held on the extra tick
        // (anim_scene_gate), and the character step is half-stepped, so the
        // scene keeps the native speed with a pose every field.
        // PS2_SCENE_NATIVE30=1 falls back to the old 30 Hz scene logic.
        static const bool native30 = std::getenv("PS2_SCENE_NATIVE30") != nullptr;
        static const bool any_cut = std::getenv("PS2_SCENE_ANY_CUT") != nullptr;
        // Diagnostic/fallback: keep the native 30 Hz logic in every screen and
        // present 60 Hz by interpolating the pose, instead of driving the logic
        // at 60 Hz and compensating each tick-driven animation.
        static const bool force30 = std::getenv("PS2_FORCE_NATIVE30") != nullptr;
        const bool scene_cut = force30 ||
                               (native30 && g_scene_delta >= 0x120u && g_scene_delta <= 0x200u) ||
                               (any_cut && g_scene_delta != 0x100u && g_scene_delta != 0u) ||
                               g_frames <= g_transition_until.load(std::memory_order_relaxed);
        // Scene clocks need the native 30 Hz logic; present 60 Hz by replaying
        // the draw list with the bone palette blended (SAFE interpolation).
        g_scene_interp = scene_cut;
        const bool active = beat != 0 && g_frames - beat <= 120 && quiet_after_io && !scene_cut;
        retime_driving = active;
        {
            static const bool st = std::getenv("PS2_SCENE_TRACE") != nullptr;
            if (st && g_frames % 30 == 0)
                std::fprintf(stderr, "[scene] f%llu delta %08X cut %d beat %llu active %d\n",
                             (unsigned long long)g_frames, g_scene_delta, scene_cut ? 1 : 0,
                             (unsigned long long)beat, active ? 1 : 0);
        }
        if (active) {
            {
                // Diagnostic: drain the VU queue before the next logic update so
                // the previous field's character passes finish before the pose
                // advances (tests an EE/VU race as the source of the ghost).
                static const bool vu_sync = std::getenv("PS2_VU_SYNC_PREWAKE") != nullptr;
                if (vu_sync) { void sync_vu_thread(); sync_vu_thread(); }
            }
            kernel::force_wake(7);
            // There are seven 0x64-byte character parameter slots starting at
            // 0x89A0A0; patch all of them so NPCs and battle characters are
            // retimed too, not only the first one.
            const float scale = gen::g_time_scale;
            for (unsigned k = 0; k < 7; ++k) {
                const std::uint32_t base = 0x89A0A0u + k * 0x64u;
                store<float>(g_ram + base + 32u, 4.7f * scale);
                store<float>(g_ram + base + 36u, 30.0f * scale);
                store<float>(g_ram + base + 56u, 0.04f * scale);
                store<float>(g_ram + base + 60u, 0.02f * scale);
            }
        }
    }
    static bool was_driving = false;
    if (retime_driving && !was_driving && g_retime_anim_jump)
        g_retime_anim_jump_frames = 1;
    else if (g_retime_anim_jump_frames)
        g_retime_anim_jump_frames = 0;
    was_driving = retime_driving;
    g_retime_active = retime_driving;
    if (retime_driving) {
        // Content runs at 30 Hz; present/pose at N Hz. The clip counter advances
        // only on content ticks; intermediate updates use a sub-frame phase.
        static unsigned long long tick = 0;
        const int target = g_options.hz > 0 ? g_options.hz : 60;
        const int div = std::max(1, (target + 15) / 30);
        const int slot = static_cast<int>(tick % static_cast<unsigned long long>(div));
        g_anim_phase = div > 1 ? static_cast<float>(slot) / static_cast<float>(div) : 0.0f;
        g_anim_content_tick = (slot == 0);
        ++tick;
    } else {
        g_anim_phase = 0.0f;
        g_anim_content_tick = true;
    }
    g_hold_writes = g_retime_active && !g_anim_content_tick;
    if (g_hold_writes) g_mem_flags |= kMemHold; else g_mem_flags &= ~kMemHold;
    update_mem_hooks();
    vif::unpack_set_geom_gate_tick(vif::unpack_geom_gate_enabled() && g_retime_active && !g_anim_content_tick);
    // Stop recording VU unpack blocks when the scene interpolation is not in
    // use (manual PS2_INTERP_POSE keeps it on).
    if (const char *ds = std::getenv("PS2_MEMDUMP")) {
        static bool dumped = false;
        unsigned at = 17740, base = 0, len = 0;
        if (const char *a = std::getenv("PS2_MEMDUMP_AT")) at = static_cast<unsigned>(std::atoi(a));
        if (!dumped && std::sscanf(ds, "%x,%x", &base, &len) == 2 && g_frames >= at) {
            dumped = true;
            std::fprintf(stderr, "[memdump] frame %llu base %08X len %X\n", (unsigned long long)g_frames, base, len);
            for (std::uint32_t a = base & ~3u; a < base + len && a + 4 <= kRamSize; a += 4) {
                std::uint32_t w; float f;
                std::memcpy(&w, g_ram + a, 4);
                std::memcpy(&f, g_ram + a, 4);
                std::fprintf(stderr, "[memdump] %08X  %08X  %12.6f\n", a, w, static_cast<double>(f));
            }
        }
    }
    if (const char *pk = std::getenv("PS2_POKE")) {
        static bool done = false;
        static unsigned addr = 0, when = 0;
        static float delta = 0.0f;
        static bool init = false;
        if (!init) {
            init = true;
            if (std::sscanf(pk, "%x,%f,%u", &addr, &delta, &when) != 3) addr = 0;
        }
        if (addr && !done && g_frames >= when) {
            done = true;
            float v;
            std::memcpy(&v, g_ram + (addr & (kRamSize - 1)), 4);
            const float nv = v + delta;
            std::memcpy(g_ram + (addr & (kRamSize - 1)), &nv, 4);
            std::fprintf(stderr, "[poke] %08X %.3f -> %.3f at frame %llu\n", addr, static_cast<double>(v),
                         static_cast<double>(nv), (unsigned long long)g_frames);
        }
    }
    if (const char *pk = std::getenv("PS2_POKEI")) {
        static bool done = false;
        static unsigned addr = 0, when = 0;
        static int delta = 0;
        static bool init = false;
        if (!init) {
            init = true;
            if (std::sscanf(pk, "%x,%d,%u", &addr, &delta, &when) != 3) addr = 0;
        }
        if (addr && !done && g_frames >= when) {
            done = true;
            int v;
            std::memcpy(&v, g_ram + (addr & (kRamSize - 1)), 4);
            const int nv = v + delta;
            std::memcpy(g_ram + (addr & (kRamSize - 1)), &nv, 4);
            std::fprintf(stderr, "[pokei] %08X %d -> %d at frame %llu\n", addr, v, nv,
                         (unsigned long long)g_frames);
        }
    }
    if (const char *pl = std::getenv("PS2_POKE_LIST")) {
        static bool done = false, init = false;
        static std::vector<std::uint32_t> addrs;
        static float delta = 0.0f;
        static unsigned when = 0;
        if (!init) {
            init = true;
            char path[256] = {};
            float d = 0.0f; unsigned w = 0;
            if (std::sscanf(pl, "%255[^,],%f,%u", path, &d, &w) == 3) {
                delta = d; when = w;
                std::ifstream in(path);
                std::string line;
                while (std::getline(in, line)) {
                    std::uint32_t a = 0;
                    if (std::sscanf(line.c_str(), "%x", &a) == 1) addrs.push_back(a);
                }
            }
        }
        if (!addrs.empty() && !done && g_frames >= when) {
            done = true;
            for (std::uint32_t a : addrs) {
                float v;
                std::memcpy(&v, g_ram + (a & (kRamSize - 1)), 4);
                v += delta;
                std::memcpy(g_ram + (a & (kRamSize - 1)), &v, 4);
            }
            std::fprintf(stderr, "[pokelist] %zu addrs, delta %.3f at frame %llu\n", addrs.size(),
                         static_cast<double>(delta), (unsigned long long)g_frames);
        }
    }
    if (const char *sp = std::getenv("PS2_SAMPLE")) {
        // PS2_SAMPLE=addr,len,from,to : per-frame dump of a small block, one
        // line per frame, so a series can be measured in a single run.
        static bool init = false;
        static unsigned base = 0, len = 0, from = 0, to = 0;
        if (!init) {
            init = true;
            if (std::sscanf(sp, "%x,%x,%u,%u", &base, &len, &from, &to) != 4) base = 0;
            if (len > 0x1000) len = 0x1000;
        }
        if (base && g_frames >= from && g_frames <= to) {
            std::fprintf(stderr, "[sample] %llu", (unsigned long long)g_frames);
            for (unsigned off = 0; off + 4 <= len; off += 4) {
                std::uint32_t w;
                const std::uint32_t a = base + off;
                const std::uint8_t *src = ((a >> 14) == (kScratchpadBase >> 14))
                                              ? (g_spr + (a & (kScratchpadSize - 1)))
                                              : (g_ram + (a & (kRamSize - 1)));
                std::memcpy(&w, src, 4);
                std::fprintf(stderr, " %08X", w);
            }
            std::fprintf(stderr, "\n");
        }
    }
    if (const char *os = std::getenv("PS2_OBJ_SAMPLE")) {
        // Generic diagnostic: per-frame quaternion of a list of object/bone
        // addresses (hex, comma separated). Used to find a scene object whose
        // animation is frozen while its twin keeps animating.
        static bool init = false;
        static std::vector<std::uint32_t> addrs;
        if (!init) {
            init = true;
            const char *p = os;
            while (*p) {
                unsigned a = 0; int used = 0;
                if (std::sscanf(p, "%x%n", &a, &used) == 1) { addrs.push_back(a); p += used; }
                while (*p == ',' || *p == ' ') ++p;
                if (!used) break;
            }
        }
        std::fprintf(stderr, "[objs] %llu", static_cast<unsigned long long>(g_frames));
        for (std::uint32_t a : addrs) {
            float v[4] = {};
            for (int i = 0; i < 4; ++i)
                std::memcpy(&v[i], g_ram + ((a + static_cast<std::uint32_t>(i) * 4u) & (kRamSize - 1)), 4);
            std::fprintf(stderr, " %08X=% .4f,% .4f,% .4f,% .4f", a, v[0], v[1], v[2], v[3]);
        }
        std::fputc('\n', stderr);
    }
    if (const char *ps = std::getenv("PS2_POSE")) {
        // PS2_POSE=model,from,to : per-frame delta of the whole 20-bone pose,
        // split into rotation (3x3 of rows 0..2) and translation (row 3).
        static bool init = false;
        static unsigned model = 0, from = 0, to = 0;
        static float prev[24][16];
        static bool has_prev = false;
        if (!init) {
            init = true;
            if (std::sscanf(ps, "%x,%u,%u", &model, &from, &to) != 3) model = 0;
        }
        if (model && g_frames >= from && g_frames <= to) {
            float cur[24][16] = {};
            int count = 0;
            for (int i = 0; i < 20; ++i) {
                std::uint32_t node = 0;
                std::memcpy(&node, g_ram + ((model + 108u + static_cast<unsigned>(i) * 4u) & (kRamSize - 1)), 4);
                if (!node) continue;
                for (int r = 0; r < 4; ++r)
                    std::memcpy(&cur[count][r * 4], g_ram + ((node + static_cast<unsigned>(r) * 16u) & (kRamSize - 1)), 16);
                ++count;
            }
            if (has_prev) {
                float drot = 0.0f, dtra = 0.0f;
                for (int n = 0; n < count; ++n) {
                    for (int r = 0; r < 4; ++r)
                        for (int c = 0; c < 4; ++c) {
                            const float d = cur[n][r * 4 + c] - prev[n][r * 4 + c];
                            if (r < 3 && c < 3) drot += d < 0 ? -d : d;
                            else if (r == 3 && c < 3) dtra += d < 0 ? -d : d;
                        }
                }
                std::fprintf(stderr, "[pose] %llu %d %.6f %.6f\n",
                             (unsigned long long)g_frames, count, static_cast<double>(drot), static_cast<double>(dtra));
            }
            std::memcpy(prev, cur, sizeof prev);
            has_prev = true;
        }
    }
    if (const char *pl = std::getenv("PS2_POKEI_LIST")) {
        static bool done = false, init = false;
        static std::vector<std::uint32_t> addrs;
        static int delta = 0;
        static unsigned when = 0;
        if (!init) {
            init = true;
            char path[256] = {};
            int d = 0; unsigned w = 0;
            if (std::sscanf(pl, "%255[^,],%d,%u", path, &d, &w) == 3) {
                delta = d; when = w;
                std::ifstream in(path);
                std::string line;
                while (std::getline(in, line)) {
                    std::uint32_t a = 0;
                    if (std::sscanf(line.c_str(), "%x", &a) == 1) addrs.push_back(a);
                }
            }
        }
        if (!addrs.empty() && !done && g_frames >= when) {
            done = true;
            for (std::uint32_t a : addrs) {
                std::int32_t v;
                std::memcpy(&v, g_ram + (a & (kRamSize - 1)), 4);
                v += delta;
                std::memcpy(g_ram + (a & (kRamSize - 1)), &v, 4);
            }
            std::fprintf(stderr, "[pokeilist] %zu addrs, delta %d at frame %llu\n", addrs.size(), delta,
                         (unsigned long long)g_frames);
        }
    }
    if (const char *al = std::getenv("PS2_ADJ_LIST")) {
        // PS2_ADJ_LIST=file,delta,from,to : add delta (int) to every address in
        // the file on every frame in [from,to]. Used to halve fixed-point
        // per-object phase accumulators without touching the recompiled code.
        static bool init = false;
        static std::vector<std::uint32_t> addrs;
        static int delta = 0;
        static unsigned from = 0, to = 0;
        if (!init) {
            init = true;
            char path[256] = {};
            int d = 0; unsigned f0 = 0, f1 = 0;
            if (std::sscanf(al, "%255[^,],%d,%u,%u", path, &d, &f0, &f1) == 4) {
                delta = d; from = f0; to = f1;
                std::ifstream in(path);
                std::string line;
                while (std::getline(in, line)) {
                    std::uint32_t a = 0;
                    if (std::sscanf(line.c_str(), "%x", &a) == 1) addrs.push_back(a);
                }
            }
        }
        if (!addrs.empty() && g_frames >= from && g_frames <= to) {
            for (std::uint32_t a : addrs) {
                std::int32_t v;
                std::memcpy(&v, g_ram + (a & (kRamSize - 1)), 4);
                v += delta;
                std::memcpy(g_ram + (a & (kRamSize - 1)), &v, 4);
            }
        }
    }
    if (const char *ph = std::getenv("PS2_POSE_HASH")) {
        // PS2_POSE_HASH=model,from,to : exact per-frame hash of the 20 bone
        // rotations (9 floats, raw bits) and translations (3 floats), so base
        // and retime can be compared byte-for-byte at content ticks.
        static bool init = false;
        static unsigned model = 0, from = 0, to = 0;
        if (!init) {
            init = true;
            if (std::sscanf(ph, "%x,%u,%u", &model, &from, &to) != 3) model = 0;
        }
        if (model && g_frames >= from && g_frames <= to) {
            std::uint64_t hr = 1469598103934665603ull, ht = 1469598103934665603ull;
            int nodes = 0;
            for (int i = 0; i < 20; ++i) {
                std::uint32_t node = 0;
                std::memcpy(&node, g_ram + ((model + 108u + static_cast<unsigned>(i) * 4u) & (kRamSize - 1)), 4);
                if (!node) continue;
                ++nodes;
                for (int r = 0; r < 4; ++r) {
                    std::uint32_t w[4];
                    std::memcpy(w, g_ram + ((node + static_cast<unsigned>(r) * 16u) & (kRamSize - 1)), 16);
                    for (int c = 0; c < 4; ++c) {
                        if (r < 3 && c < 3) { hr ^= w[c]; hr *= 1099511628211ull; }
                        else if (r == 3 && c < 3) { ht ^= w[c]; ht *= 1099511628211ull; }
                    }
                }
            }
            std::fprintf(stderr, "[posehash] %llu %d %016llX %016llX\n",
                         (unsigned long long)g_frames, nodes,
                         (unsigned long long)hr, (unsigned long long)ht);
        }
    }
    if (std::getenv("PS2_RETIME_LOG")) {
        static unsigned last = ~0u;
        static int printed = 0;
        const unsigned f = static_cast<unsigned>(g_frames);
        if (f != last && printed++ < 200) {
            last = f;
            std::fprintf(stderr, "[retime] f%u active=%d content_tick=%d hz=%d\n",
                         f, g_retime_active ? 1 : 0, g_anim_content_tick ? 1 : 0, g_options.hz);
        }
    }
    if (const char *dl = std::getenv("PS2_DUMP_LIST")) {
        // PS2_DUMP_LIST=file,frame : dump 0x40 bytes of every address listed in
        // the file (one hex per line), plus the +108 bone-list field.
        static bool done = false, init = false;
        static std::vector<std::uint32_t> addrs;
        static unsigned when = 0;
        if (!init) {
            init = true;
            char path[256] = {};
            unsigned f = 0;
            if (std::sscanf(dl, "%255[^,],%u", path, &f) == 2) {
                when = f;
                std::ifstream in(path);
                std::string line;
                while (std::getline(in, line)) {
                    std::uint32_t a = 0;
                    if (std::sscanf(line.c_str(), "%x", &a) == 1) addrs.push_back(a);
                }
            }
        }
        if (!done && !addrs.empty() && g_frames >= when) {
            done = true;
            for (std::uint32_t a : addrs) {
                std::uint32_t w[28], bones = 0;
                std::memcpy(w, g_ram + (a & (kRamSize - 1)), sizeof w);
                std::memcpy(&bones, g_ram + ((a + 108u) & (kRamSize - 1)), 4);
                std::fprintf(stderr, "[objdump] %08X", a);
                for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %08X", w[i]);
                std::fprintf(stderr, " | +6C=%08X bones108=%08X\n", w[27], bones);
            }
        }
    }
    if (const char *cs = std::getenv("PS2_CENSUS")) {
        // PS2_CENSUS=lo,hi,frames : per-frame census of the words in [lo,hi).
        // For every word that changes, records the gap between changes, so a
        // counter driven by logic ticks (gap halves in the retime) can be told
        // apart from one already scaled (same gap).
        static bool init = false;
        static std::uint32_t lo = 0, hi = 0, end_frame = 0;
        struct Cell { std::uint32_t last; std::uint32_t last_frame; std::uint16_t changes; std::uint16_t min_gap; std::uint16_t max_gap; };
        static std::vector<Cell> cells;
        if (!init) {
            init = true;
            unsigned a = 0, b = 0, n = 0;
            if (std::sscanf(cs, "%x,%x,%u", &a, &b, &n) == 3 && b > a) {
                lo = a; hi = b;
                cells.assign((hi - lo) / 4u, Cell{0xFFFFFFFFu, 0, 0, 0xFFFFu, 0});
                for (std::size_t i = 0; i < cells.size(); ++i)
                    std::memcpy(&cells[i].last, g_ram + (lo + static_cast<std::uint32_t>(i) * 4u), 4);
                end_frame = static_cast<std::uint32_t>(g_frames) + n;
                std::fprintf(stderr, "[census] %zu words from %08X to %08X, %u frames\n", cells.size(), lo, hi, n);
            }
        }
        if (!cells.empty() && g_frames <= end_frame) {
            const std::uint32_t f = static_cast<std::uint32_t>(g_frames);
            for (std::size_t i = 0; i < cells.size(); ++i) {
                Cell &c = cells[i];
                std::uint32_t v;
                std::memcpy(&v, g_ram + (lo + static_cast<std::uint32_t>(i) * 4u), 4);
                if (v == c.last) continue;
                if (c.last_frame) {
                    const std::uint32_t gap = f - c.last_frame;
                    if (gap > 0xFFFFu) continue;
                    if (gap < c.min_gap) c.min_gap = static_cast<std::uint16_t>(gap);
                    if (gap > c.max_gap) c.max_gap = static_cast<std::uint16_t>(gap);
                }
                c.last = v;
                c.last_frame = f;
                if (c.changes < 0xFFFFu) ++c.changes;
            }
            if (f == end_frame) {
                std::vector<std::pair<unsigned,int>> hist;   // gap -> count
                int total = 0, slow_listed = 0;
                for (std::size_t i = 0; i < cells.size(); ++i) {
                    const Cell &c = cells[i];
                    if (c.changes < 3 || c.max_gap > 0xFFF0u) continue;
                    ++total;
                    bool found = false;
                    for (auto &h : hist) if (h.first == c.min_gap) { ++h.second; found = true; break; }
                    if (!found) hist.push_back({c.min_gap, 1});
                }
                std::fprintf(stderr, "[census] total regular=%d\n", total);
                for (auto &h : hist) std::fprintf(stderr, "[censush] gap=%u count=%d\n", h.first, h.second);
                if (std::getenv("PS2_CENSUS_FAST")) {
                    int fast = 0;
                    for (std::size_t i = 0; i < cells.size() && fast < 200; ++i) {
                        const Cell &c = cells[i];
                        if (c.changes < 8 || c.min_gap > 2) continue;
                        std::uint32_t v; std::memcpy(&v, g_ram + (lo + static_cast<std::uint32_t>(i) * 4u), 4);
                        if (v > 100000u) continue;
                        std::fprintf(stderr, "[censusfast] %08X changes=%u gap=%u..%u v=%u\n",
                                     lo + static_cast<std::uint32_t>(i) * 4u, c.changes, c.min_gap, c.max_gap, v);
                        ++fast;
                    }
                }
                // The interesting ones are the slow counters (gap >= 4 frames).
                for (std::size_t i = 0; i < cells.size() && slow_listed < 60; ++i) {
                    const Cell &c = cells[i];
                    if (c.changes < 3 || c.max_gap > 0xFFF0u || c.min_gap < 4) continue;
                    std::fprintf(stderr, "[censusslow] %08X changes=%u gap=%u..%u\n",
                                 lo + static_cast<std::uint32_t>(i) * 4u, c.changes, c.min_gap, c.max_gap);
                    ++slow_listed;
                }
                cells.clear();
            }
        }
    }
    if (const char *rv = std::getenv("PS2_VU_REPLAY")) {
        // Frame-replay experiment: snapshot the VU state at the start of one
        // frame, capture that frame's VU-ring commands, then restore and replay
        // them and compare the resulting VU state. Proves the display list is
        // self-sufficient before interpolating matrices into it.
        void sync_vu_thread();   // defined below
        static bool init = false;
        static unsigned target = 0;
        static int stage = 0;
        static std::vector<std::uint8_t> snapA, snapB, snapC;
        // The VU state alone misses the VIF unit state (tops/offsets/pending),
        // so snapshot both: with only the VU part 17 bytes still differed.
        const auto save = [](std::vector<std::uint8_t> &out) {
            state::Writer w;
            vu::state(w);
            vif::state(w);
            out.swap(w.out);
        };
        const auto load = [](const std::vector<std::uint8_t> &in) {
            state::Reader r(in.data(), in.size());
            vu::state(r);
            vif::state(r);
        };
        if (!init) { init = true; target = static_cast<unsigned>(std::atoi(rv)); }
        if (stage == 0 && g_frames == target) {
            sync_vu_thread();
            save(snapA);
            gs::queue::capture_begin();
            stage = 1;
        } else if (stage == 1 && g_frames == target + 1) {
            stage = 2;
            gs::queue::capture_end();
            sync_vu_thread();
            save(snapB);
            const auto &cmds = gs::queue::captured();
            load(snapA);
            for (const auto &c : cmds) {
                const auto type = static_cast<gs::queue::Type>(c.type);
                if (type == gs::queue::kVif1) gs::queue::vu().post(type, c.arg0, c.arg1, c.data.data(), c.data.size());
                else gs::queue::vu().post(type, c.arg0, c.arg1, nullptr, 0);
            }
            sync_vu_thread();
            save(snapC);
            std::size_t diff = 0, first = ~std::size_t(0);
            const std::size_t n = std::min(snapB.size(), snapC.size());
            // VU state layout: tag(8) + regs + top/itop + VU0 code(4K) + VU0 mem(4K)
            // + VU1 code(16K) + VU1 mem(16K). The VU1 part is what the renderer
            // consumes, so report the two regions separately.
            const std::size_t vu1_begin = snapB.size() >= 32768 + 8192 ? snapB.size() - 32768 : 0;
            std::size_t diff_vu0 = 0, diff_vu1 = 0, first_vu1 = ~std::size_t(0);
            for (std::size_t i = 0; i < n; ++i)
                if (snapB[i] != snapC[i]) {
                    if (first == ~std::size_t(0)) first = i;
                    ++diff;
                    if (i >= vu1_begin) { ++diff_vu1; if (first_vu1 == ~std::size_t(0)) first_vu1 = i; }
                    else ++diff_vu0;
                }
            std::fprintf(stderr,
                         "[replay] frame %u: %zu commands, snap %zu bytes, diff total %zu (VU0 %zu, VU1 %zu)%s\n",
                         target, cmds.size(), snapB.size(), diff, diff_vu0, diff_vu1,
                         diff_vu1 ? "  <-- VU1 DIFFERS" : "  VU1 identical");
            load(snapB);
            gs::queue::capture_clear();
        }
    }
    if (const char *vd = std::getenv("PS2_VU1_DUMP")) {
        // PS2_VU1_DUMP=frame,path : dump the 16 KB VU1 data memory at the start
        // of that frame, to locate which region carries the animation palette.
        static bool done = false, init = false;
        static unsigned when = 0;
        static char path[256] = {};
        if (!init) {
            init = true;
            unsigned f = 0;
            if (std::sscanf(vd, "%u,%255s", &f, path) == 2) when = f;
        }
        if (!done && when && g_frames >= when) {
            done = true;
            if (std::FILE *fp = std::fopen(path, "wb")) {
                std::fwrite(g_vu1_mem, 1, 16u << 10, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[vu1dump] frame %llu -> %s\n", (unsigned long long)g_frames, path);
            }
        } else if (when == 0 && g_frames >= 1) {
            // when==0: dump every frame as <path>_<frame>.bin
            char every[320];
            std::snprintf(every, sizeof every, "%s_%llu.bin", path, (unsigned long long)g_frames);
            if (std::FILE *fp = std::fopen(every, "wb")) {
                std::fwrite(g_vu1_mem, 1, 16u << 10, fp);
                std::fclose(fp);
            }
        }
    }
    if (const char *bd = std::getenv("PS2_BINDUMP")) {
        // PS2_BINDUMP=addr,len,frame,path : raw binary dump of a RAM range.
        static bool done = false, init = false, ok = false;
        static unsigned base = 0, len = 0, when = 0;
        static char path[256] = {};
        if (!init) {
            init = true;
            ok = std::sscanf(bd, "%x,%x,%u,%255s", &base, &len, &when, path) == 4 && len;
        }
        if (ok && !done && g_frames >= when) {
            done = true;
            if (std::FILE *fp = std::fopen(path, "wb")) {
                std::fwrite(g_ram + (base & (kRamSize - 1)), 1, len, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[bindump] %08X len %X frame %llu -> %s\n", base, len,
                             (unsigned long long)g_frames, path);
            }
        }
    }
    if (const char *fh = std::getenv("PS2_FRAME_HASH")) {
        // Per-frame hashes for regression checks: displayed framebuffer plus the
        // VU1/VU0 data memories at the end of the tick (before any extra draw).
        static bool init = false;
        static std::FILE *fp = nullptr;
        if (!init) {
            init = true;
            fp = std::fopen(fh, "w");
            if (fp) std::fprintf(fp, "frame,framebuf,vu1,vu0,prims\n");
        }
        if (fp) {
            void sync_vu_thread();
            sync_vu_thread();
            const auto fnv = [](const void *data, std::size_t n, std::uint64_t h) {
                const auto *p = static_cast<const std::uint8_t *>(data);
                for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
                return h;
            };
            std::vector<std::uint32_t> rgba;
            std::uint32_t w = 0, h = 0;
            std::uint64_t fb = 0;
            if (gs::display(rgba, w, h)) fb = fnv(rgba.data(), rgba.size() * 4, 1469598103934665603ull);
            const std::uint64_t v1 = fnv(g_vu1_mem, kVu1MemBytes, 1469598103934665603ull);
            const std::uint64_t v0 = fnv(g_vu0_mem, sizeof g_vu0_mem, 1469598103934665603ull);
            std::fprintf(fp, "%llu,%016llx,%016llx,%016llx,%llu\n",
                         (unsigned long long)g_frames, (unsigned long long)fb,
                         (unsigned long long)v1, (unsigned long long)v0,
                         (unsigned long long)gs::primitives_drawn());
            if (g_frames % 30 == 0) std::fflush(fp);
        }
    }
    if (const char *xd = std::getenv("PS2_XYZ_DUMP")) {
        // Dump the XYZ2 vertices captured during the last tick, then clear.
        static bool init = false;
        static unsigned target = 0;
        static int dumped = 0;
        if (!init) { init = true; target = static_cast<unsigned>(std::atoi(xd)); }
        if (dumped < 3 && g_frames == target + 1u + dumped) {
            const std::string path = ps2::debug::pathf("xyz_%d.csv", dumped);
            const auto &list = gif::xyz_list();
            if (std::FILE *fp = std::fopen(path.c_str(), "w")) {
                std::fprintf(fp, "i,x,y,z,w\n");
                const std::size_t n = list.size();
                std::size_t i = 0;
                while (i < n) {
                    if (list[i] == 0xFFFFFFFFu) {
                        std::size_t j = i + 1;
                        std::size_t verts = 0;
                        while (j + 4 <= n && list[j] != 0xFFFFFFFFu) { j += 4; ++verts; }
                        std::fprintf(fp, "group,%zu\n", verts);
                        for (std::size_t k = i + 1; k + 4 <= j; k += 4)
                            std::fprintf(fp, "v,%08X,%08X,%08X,%08X\n", list[k], list[k + 1], list[k + 2], list[k + 3]);
                        i = j;
                    } else {
                        ++i;
                    }
                }
                std::fclose(fp);
                std::fprintf(stderr, "[xyz] frame %llu %zu words (%zu vertices) -> %s\n",
                             (unsigned long long)g_frames, list.size(), list.size() / 4, path.c_str());
                const auto &ctx = gs::g_state.ctx[0];
                std::fprintf(stderr, "[xyz] xyoffset %016llX scissor %016llX frame %016llX\n",
                             (unsigned long long)ctx.xyoffset, (unsigned long long)ctx.scissor,
                             (unsigned long long)ctx.frame);
            }
            ++dumped;
        }
        gif::xyz_clear();
    }
    if (const char *pm = std::getenv("PS2_POSE_MAP")) {
        // Dump the chunk map observed during the last tick (dest, source, count,
        // matrix used) once, then clear it each tick.
        static bool init = false;
        static unsigned target = 0;
        static int want = 3;
        static int dumped = 0;
        if (!init) {
            init = true;
            target = static_cast<unsigned>(std::atoi(pm));
            const char *comma = std::strchr(pm, ',');
            if (comma) want = std::atoi(comma + 1);
            if (want < 1) want = 1;
            if (want > 300) want = 300;
        }
        if (dumped < want && g_frames == target + 1u + dumped) {
            const std::string path = ps2::debug::pathf("pose_map_%d.csv", dumped);
            if (std::FILE *fp = std::fopen(path.c_str(), "w")) {
                const auto *c = static_cast<const PoseChunkView *>(pose_chunks_raw());
                const std::size_t n = pose_chunks_size();
                std::fprintf(fp, "dest,src,count,mat");
                for (int i = 0; i < 16; ++i) std::fprintf(fp, ",m%d", i);
                for (int i = 0; i < 96; ++i) std::fprintf(fp, ",d%d", i);
                std::fputc('\n', fp);
                for (std::size_t i = 0; i < n; ++i) {
                    std::fprintf(fp, "%08X,%08X,%u,%08X", c[i].dest, c[i].src, c[i].count, c[i].mat);
                    for (int k = 0; k < 16; ++k) std::fprintf(fp, ",%08X", c[i].m[k]);
                    for (int k = 0; k < 96; ++k) std::fprintf(fp, ",%08X", c[i].data[k]);
                    std::fputc('\n', fp);
                }
                std::fclose(fp);
                const std::string gpath = ps2::debug::pathf("geom_seq_%d.csv", dumped);
                if (std::FILE *gf = std::fopen(gpath.c_str(), "w")) {
                    std::fprintf(gf, "addr,words,vn,vl,first,src\n");
                    for (const auto &g : vif::geom_seq())
                        std::fprintf(gf, "%03X,%u,%u,%u,%08X,%08X\n", g.addr, g.words, g.vn, g.vl, g.first, g.src);
                    std::fclose(gf);
                }
                std::fprintf(stderr, "[posemap] frame %llu %zu chunks, %zu geom24 -> %s / %s\n",
                             (unsigned long long)g_frames, n, vif::geom_seq().size(), path.c_str(), gpath.c_str());
            }
            ++dumped;
        }
        pose_map_clear();
        vif::geom_seq_clear();
    }
    if (std::getenv("PS2_INTERP_SYNC")) {
        // Synchronous variant: the extra draw is triggered right after the
        // field's present (see gs::queue::Ring::post) and executed by the VU
        // thread in the same batch, so it cannot lose the field to a lagging
        // render thread.
        static bool init = false;
        if (!init) {
            init = true;
            gs::queue::interp_sync(true);
            vif::unpack_track(true);
            vif::unpack_set_safe(std::getenv("PS2_INTERP_SAFE") != nullptr);
            if (const char *gt = std::getenv("PS2_GIF_TRACE")) gs::queue::gif_trace(gt);
        }
        gs::queue::vu().post(gs::queue::kVuTickStart, 0, 0, nullptr, 0);
        gs::queue::interp_arm(true);
    }
    if (std::getenv("PS2_VIF_TRACK")) vif::unpack_track(true);
    if (std::getenv("PS2_GEOM_HALFSTEP")) { vif::unpack_track(true); vif::unpack_set_geom_halfstep(true); }
    if (std::getenv("PS2_INTERP_POSE") && !std::getenv("PS2_INTERP_SYNC")) {
        // Pose interpolation for 60 fps output with 30 Hz logic.
        //
        // The title bakes the whole scene for each tick into VU1 UNPACK uploads
        // (bone-matrix palette at 0x050 plus the transformed vertex buffers).
        // We record every VU1 UNPACK of a content tick and, right after that
        // frame was presented, replay the same draw list with each upload
        // blended against the previous tick. The free field that follows then
        // shows a pose half a tick ahead, so the 60 Hz display is monotonic
        // without changing the game logic.
        void sync_vu_thread();   // defined below
        static bool init = false;
        static float alpha = 0.5f;
        if (!init) {
            init = true;
            vif::unpack_track(true);
            if (std::getenv("PS2_INTERP_CLIP")) { g_pose_map_on = true; g_mem_flags |= kMemPoseMap; update_mem_hooks(); }
            vif::unpack_set_safe(std::getenv("PS2_INTERP_SAFE") != nullptr);
            if (const char *al = std::getenv("PS2_INTERP_ALPHA"))
                alpha = static_cast<float>(std::atof(al));
        }
        vif::unpack_track(true);
        static std::vector<gs::queue::CapturedCmd> pending;
        static std::vector<vif::UnpackBlock> blocks_prev, blocks_cur;
        static std::vector<std::uint8_t> snap_cur, snap_pending;
        static std::uint64_t replays = 0, blended_total = 0;

        // Close the window for the interval that just ended.
        sync_vu_thread();
        std::vector<gs::queue::CapturedCmd> list;
        gs::queue::capture_end();
        gs::queue::capture_take(list);
        const gs::DisplayRegs saved_display = gs::display_regs();

        bool content = false;
        for (const auto &c : list)
            if (c.type == static_cast<std::uint32_t>(gs::queue::kVif1) && !c.data.empty()) { content = true; break; }

        // Clip-space blend (PS2_INTERP_CLIP): snapshot the chunk map and the final
        // 16.16 packet words per chunk (dest) at the end of each tick.
        static std::vector<PoseChunkView> clip_prev, clip_cur;
        static const bool clip_mode = std::getenv("PS2_INTERP_CLIP") != nullptr;
        if (clip_mode) {
            std::vector<PoseChunkView> snap(pose_chunks_size());
            const auto *src = static_cast<const PoseChunkView *>(pose_chunks_raw());
            for (std::size_t i = 0; i < snap.size(); ++i) {
                snap[i] = src[i];
                if (snap[i].dest + 96 * 4 <= kRamSize)
                    for (int k = 0; k < 96; ++k) std::memcpy(&snap[i].data[k], g_ram + snap[i].dest + k * 4, 4);
            }
            pose_map_clear();
            if (!snap.empty()) { clip_prev = std::move(clip_cur); clip_cur = std::move(snap); }
        }
        static std::FILE *ilog = [] () -> std::FILE * {
            const char *p = std::getenv("PS2_INTERP_LOG");
            if (!p) return nullptr;
            std::FILE *f = std::fopen(p, "w");
            if (f) std::fprintf(f, "frame,list_cmds,content,replayed,paired,uploads\n");
            return f;
        }();

        if (content) {
            pending.swap(list);
            blocks_prev = std::move(blocks_cur);
            blocks_cur = vif::unpack_tick();
            snap_pending.swap(snap_cur);
            static const bool report = std::getenv("PS2_INTERP_REPORT") != nullptr;
            if (report) {
                static int shown = 0;
                if (shown < 6 || (g_frames % 60) == 0) {
                    ++shown;
                    vif::print_blend_info(vif::analyze_unpacks(blocks_cur, blocks_prev, shown <= 3));
                }
            }
        }

        std::size_t paired = 0;
        bool replayed = false;
        if (content) {
            // Match each upload of this tick to the same (addr, size, occurrence)
            // in the previous tick. A plain index pairing breaks as soon as the
            // upload sequence shifts by one, which killed the extra frame after a
            // few seconds.
            // Identity = (object, occurrence of that object). The same model is
            // uploaded in several chunks per frame at the same VU1 address, so
            // (addr, size) alone cannot tell two chunks apart; the object tag
            // plus the order within that object can.
            using Key = std::pair<std::uint32_t, std::uint32_t>;   // (obj/addr, occurrence)
            std::map<Key, std::vector<std::size_t>> prev_index;
            {
                std::map<std::uint32_t, std::uint32_t> occ;
                for (std::size_t i = 0; i < blocks_prev.size(); ++i) {
                    const std::uint32_t who = blocks_prev[i].obj ? blocks_prev[i].obj : blocks_prev[i].addr;
                    prev_index[{who, occ[who]++}].push_back(i);
                }
            }
            std::map<std::uint32_t, std::uint32_t> seen;
            static std::vector<int> match;
            match.assign(blocks_cur.size(), -1);
            for (std::size_t i = 0; i < blocks_cur.size(); ++i) {
                const std::uint32_t who = blocks_cur[i].obj ? blocks_cur[i].obj : blocks_cur[i].addr;
                const Key key{who, seen[who]++};
                auto it = prev_index.find(key);
                if (it == prev_index.end()) continue;
                // require same size as well (different LODs are different data)
                if (it->second.size() == 1 && blocks_prev[it->second[0]].words == blocks_cur[i].words) {
                    match[i] = static_cast<int>(it->second[0]); ++paired;
                }
            }

            if (!blocks_prev.empty() && paired * 4 >= blocks_cur.size() * 3) {
                // Keep the exact end-of-tick state: the extra draw leaves VU1
                // memory with blended data, and the next tick does not
                // necessarily re-upload every word.
                std::vector<std::uint8_t> end_state;
                {
                    state::Writer w;
                    vu::state(w);
                    vif::state(w);
                    end_state.swap(w.out);
                }
                state::Reader r(snap_pending.data(), snap_pending.size());
                vu::state(r);
                vif::state(r);
                std::size_t clip_patched = 0;
                if (clip_mode) {
                    // replace each chunk's 16.16 words by the blend against the
                    // previous tick of the same bone record (r6)
                    struct Entry { const PoseChunkView *cur; const PoseChunkView *prev; };
                    std::vector<Entry> entries;
                    for (const auto &c : clip_cur) {
                        for (const auto &p : clip_prev)
                            if (p.mat == c.mat && p.count == c.count) { entries.push_back({&c, &p}); break; }
                    }
                    if (std::getenv("PS2_INTERP_CLIP_DEBUG")) {
                        std::size_t diff = 0, tot = 0;
                        for (const auto &e : entries)
                            for (int k = 0; k < 96; ++k) { ++tot; if (e.cur->data[k] != e.prev->data[k]) ++diff; }
                        std::fprintf(stderr, "[clip] entries %zu, words %zu, different %zu\n", entries.size(), tot, diff);
                        if (!entries.empty()) {
                            const auto &e = entries[0];
                            std::fprintf(stderr, "[clip] cur0 %08X %08X prev0 %08X %08X\n",
                                         e.cur->data[0], e.cur->data[1], e.prev->data[0], e.prev->data[1]);
                        }
                    }
                    if (!entries.empty()) {
                        for (auto &cmd : pending) {
                            if (cmd.type != static_cast<std::uint32_t>(gs::queue::kVif1) || cmd.data.size() < 96 * 4) continue;
                            auto *d = cmd.data.data();
                            const std::size_t n = cmd.data.size();
                            for (std::size_t at = 0; at + 96 * 4 <= n; at += 4) {
                                for (const auto &e : entries) {
                                    if (std::memcmp(d + at, e.cur->data, 96 * 4) != 0) continue;
                                    std::uint32_t out[96];
                                    static const bool zero = std::getenv("PS2_INTERP_CLIP_ZERO") != nullptr;
                                    for (int k = 0; k < 96; ++k) {
                                        if (zero) { out[k] = 0; continue; }
                                        const std::uint32_t a = e.cur->data[k], b = e.prev->data[k];
                                        if (a == b) { out[k] = a; continue; }
                                        const double ai = static_cast<std::int32_t>(a);
                                        const double bi = static_cast<std::int32_t>(b);
                                        double v = ai + alpha * (ai - bi);
                                        if (v > 2147483647.0) v = 2147483647.0;
                                        if (v < -2147483648.0) v = -2147483648.0;
                                        const std::int32_t iv = static_cast<std::int32_t>(v);
                                        std::memcpy(&out[k], &iv, 4);
                                    }
                                    std::memcpy(d + at, out, 96 * 4);
                                    ++clip_patched;
                                    at += 96 * 4 - 4;
                                    break;
                                }
                            }
                        }
                    }
                } else {
                    vif::unpack_substitute(&blocks_cur, &blocks_prev, alpha, &match);
                }
                for (const auto &c : pending) {
                    const auto type = static_cast<gs::queue::Type>(c.type);
                    // Replay the GS setup and the VIF1 uploads; the present
                    // already happened for this field and must not repeat.
                    if (type == gs::queue::kPresent) continue;
                    gs::queue::vu().post(type, c.arg0, c.arg1,
                                         c.data.empty() ? nullptr : c.data.data(),
                                         static_cast<std::uint32_t>(c.data.size()));
                }
                sync_vu_thread();
                {
                    static const bool present_extra = std::getenv("PS2_INTERP_PRESENT") != nullptr;
                    if (present_extra) {
                        gs::queue::render().post(gs::queue::kRestoreDisplay, 0, 0,
                                                 &saved_display, sizeof saved_display);
                        gs::post_present(1);
                    }
                }
                std::uint64_t mismatch = 0;
                if (!clip_mode) vif::unpack_substitute_end();
                const std::uint64_t calls = clip_mode ? clip_patched : vif::unpack_substitute_stats(&mismatch);
                {
                    state::Reader r(end_state.data(), end_state.size());
                    vu::state(r);
                    vif::state(r);
                }
                ++replays;
                replayed = true;
                blended_total += paired;
                if (replays <= 8 || replays % 60 == 0)
                    std::fprintf(stderr, "[interp] frame %llu replay %zu cmds, %llu/%llu uploads substituted (mismatch %llu), paired %zu/%zu\n",
                                 (unsigned long long)g_frames, pending.size(),
                                 (unsigned long long)calls, (unsigned long long)blocks_cur.size(),
                                 (unsigned long long)mismatch, paired, blocks_cur.size());
            }
        }

        if (ilog)
            std::fprintf(ilog, "%llu,%zu,%d,%d,%zu,%zu\n", (unsigned long long)g_frames,
                         list.size(), content ? 1 : 0, replayed ? 1 : 0, paired, blocks_cur.size());
        // Snapshot the state at the start of the interval that begins now, then
        // open its capture window.
        {
            state::Writer w;
            vu::state(w);
            vif::state(w);
            snap_cur.swap(w.out);
        }
        vif::unpack_clear();
        gs::queue::capture_begin();
    }
    ramdiff_tick(g_frames);
    // Development aid: find a magic in guest RAM once gameplay is reached, so a
    // read watch can be placed on the resident asset (e.g. CCSF clip data).
    if (const char *scan = std::getenv("PS2_SCAN_MAGIC")) {
        static bool done = false;
        static const unsigned long long scan_from = [] {
            const char *s = std::getenv("PS2_SCAN_FRAME");
            return s ? std::strtoull(s, nullptr, 0) : 17700ull;
        }();
        if (!done && g_frames >= scan_from) {
            done = true;
            unsigned magic = 0;
            int limit = 8;
            if (const char *lim = std::getenv("PS2_SCAN_LIMIT")) limit = std::atoi(lim);
            if (std::sscanf(scan, "%x", &magic) == 1) {
                int found = 0;
                for (std::uint32_t a = 0; a + 4 <= kRamSize && found < limit; a += 4) {
                    std::uint32_t v;
                    std::memcpy(&v, g_ram + a, 4);
                    if (v == magic) {
                        std::fprintf(stderr, "[scan] magic %08X at 0x%08X\n", magic, a);
                        ++found;
                    }
                }
                std::fprintf(stderr, "[scan] %d hit(s)\n", found);
            }
        }
    }
    // Animation rate control.
    //
    // The skeleton phases are fixed-point (8.8) counters advanced by 0x100 once
    // per logic update (writers in unit_002F/unit_002A). With the retime running
    // the logic twice per field they advance twice as fast, so the clip plays at
    // 2x. While the retime drives the logic we remove half of that advance from
    // every counter that integrates 0x100 per update, which restores the native
    // wall-clock rate.
    anim_autoscale(retime_driving);
    if (retime_driving) {
        static std::uint64_t win_frame = 0, win_updates = 0;
        const std::uint64_t up = kernel::logic_updates();
        if (win_frame && g_frames > win_frame) {
            const std::uint64_t dv = g_frames - win_frame, du = up - win_updates;
            if (dv >= 30 && du) {
                // Desired: updates/s * step = 30 * 0x100 (NTSC 30 fps content).
                const int target = static_cast<int>((0x100ull * 30ull * dv) / (du * 60ull > 0 ? du * 60ull : 1ull));
                const int clamped = target < 0x40 ? 0x40 : (target > 0x100 ? 0x100 : target);
                g_retime_anim_step = (g_retime_anim_step * 3 + clamped) / 4;
                win_frame = g_frames;
                win_updates = up;
            }
        } else {
            win_frame = g_frames;
            win_updates = up;
        }
    }
    if (g_options.max_frames && g_frames >= g_options.max_frames) halt("frame limit reached");
    if (g_options.save_state_frame && g_frames == g_options.save_state_frame) g_state_request = true;
    schedule(hw::kEventVblank, now() + frame_cycles(), vblank);
}

void idle(Cpu &c) {
    std::uint64_t next = next_event_time();
    if (next == UINT64_MAX && iop::idle()) {
        halt("deadlock: every thread waits and no event is pending");
        return;
    }
    next = std::min(next, now() + kEeClock / 2000);
    g_base = std::max(now(), next);
    g_given = 0;
    c.budget = 0;
    run_due_events();
}

}

void save_context(const Cpu &c, ThreadContext &t) {
    std::memcpy(t.r, c.r, sizeof t.r);
    t.hi = c.hi;
    t.lo = c.lo;
    t.sa = c.sa;
    t.pc = c.pc & ~kUnwind;
    std::memcpy(t.f, c.f, sizeof t.f);
    t.facc = c.facc;
    t.fcr31 = c.fcr31;
}

void load_context(Cpu &c, const ThreadContext &t) {
    std::memcpy(c.r, t.r, sizeof t.r);
    c.hi = t.hi;
    c.lo = t.lo;
    c.sa = t.sa;
    c.pc = t.pc;
    std::memcpy(c.f, t.f, sizeof t.f);
    c.facc = t.facc;
    c.fcr31 = t.fcr31;
}

std::uint64_t now() { return g_base + static_cast<std::uint64_t>(g_given - g_cpu.budget); }

std::uint64_t hblank_cycles() { return frame_cycles() * 2u / (g_options.pal ? 625u : 525u); }

void set_budget(Cpu &c, std::int64_t cycles) {
    g_base = now();
    g_given = cycles;
    c.budget = static_cast<std::int32_t>(cycles);
}

void schedule(int event, std::uint64_t at, std::function<void()> action) {
    g_events.erase(std::remove_if(g_events.begin(), g_events.end(), [&](const Event &e) { return e.id == event; }), g_events.end());
    g_events.push_back({event, at, std::move(action)});
}

std::uint64_t scheduled_at(int event) {
    for (const Event &e : g_events)
        if (e.id == event) return e.at;
    return UINT64_MAX;
}

namespace {
constexpr std::uint64_t kPaceSliceCycles = kEeClock / 250u;  // 4 ms of emulated time
std::uint64_t g_pace_next = 0;
}

// Called from the run loop and from branch preemption inside a long guest
// routine; without the latter a 25 Hz logic update can execute several ms of
// emulated time (and wall time on slower cores) without giving the host's
// pacing/audio callback a chance to run.
void check_pace() {
    if (!g_options.on_pace) return;
    const std::uint64_t pt = now();
    if (g_pace_next == 0 || pt + kPaceSliceCycles < g_pace_next) g_pace_next = pt;
    if (pt < g_pace_next) return;
    const std::uint64_t steps = (pt - g_pace_next) / kPaceSliceCycles + 1u;
    g_pace_next += steps * kPaceSliceCycles;
    g_options.on_pace(pt);
}

bool preempt(Cpu &c) {
    check_pace();
    run_due_events();
    refill(c);
    return g_halted || g_state_request || kernel::must_unwind();
}

void halt(const std::string &reason) {
    if (!g_halted) std::fprintf(stderr, "[ee] halted: %s\n", reason.c_str());
    g_halted = true;
    g_halt_reason = reason;
}

void set_retime(bool on, float scale) {
    // Command-line overrides win over the menu/ini, as documented: a bench or
    // debug run must be able to force the native 30 fps path even with
    // retime = On saved, and PS2_60FPS* must be able to force it on.
    static const bool forced_off = std::getenv("PS2_NO_RETIME") != nullptr;
    static const bool forced_on = std::getenv("PS2_60FPS") != nullptr ||
                                  std::getenv("PS2_60FPS_PAL") != nullptr ||
                                  std::getenv("PS2_60FPS_NTSC") != nullptr;
    if (forced_off)
        on = false;
    else if (forced_on) {
        on = true;
        if (std::getenv("PS2_60FPS_NTSC")) scale = 0.5f;
        else scale = 25.0f / 60.0f;
    }
    g_retime_enabled = on;
    if (scale > 0.0f) g_retime_scale = scale;
}

bool retime_enabled() { return g_retime_enabled; }
bool retime_active() { return g_retime_active; }


unsigned long long logic_updates() { return kernel::logic_updates(); }
float retime_scale() { return g_retime_scale; }

const char *retime_label() {
    if (g_options.pal) return "PAL-native";
    if (!g_retime_enabled) return "30";
    return g_retime_scale == 0.5f ? "NTSC60" : "PAL60";
}

bool halted() { return g_halted; }
const std::string &halt_reason() { return g_halt_reason; }

void apply_fov() { apply_fov_impl(); }

namespace {

constexpr char kStateMagic[8] = {'P', 'S', '2', 'S', 'T', 'A', 'T', 'E'};
// Compact container around the raw machine state (zlib). Files with the old
// raw PS2STATE header are still accepted by load_state().
constexpr char kStatePackMagic[8] = {'N', '5', 'S', 'T', 'Z', '0', '1', '\0'};
constexpr std::uint32_t kStateVersion = 3;

std::function<void()> event_action(int id, std::uint64_t at) {
    if (id == hw::kEventVblank) return vblank;
    if (id == hw::kEventVblankEnd + 100) return [] { iop::vblank(false); };
    if (id >= hw::kEventCount) return kernel::alarm_action(id - hw::kEventCount);
    return hw::event_action(id, at);
}

std::atomic<std::uint32_t> g_vu_fence{0};

void sync_vu_thread() {
    if (!gs::queue::vu_active()) return;
    const std::uint32_t seen = g_vu_fence.load();
    gs::queue::vu().post(gs::queue::kVuFence, 0, 0, nullptr, 0);
    // Short spin first: the VU worker is normally finishing this microprogram,
    // and on Windows the condition-variable/futex wake can cost milliseconds
    // under load (MTVU On then drops 3D scenes to ~30 fps). After a few
    // thousand probes fall back to the blocking wait.
    for (int i = 0; i < 4096; ++i) {
        if (g_vu_fence.load(std::memory_order_acquire) != seen) return;
        if ((i & 63) == 63) std::this_thread::yield();
    }
    while (g_vu_fence.load() == seen) gs::queue::wait(g_vu_fence, seen);
}

void machine_state(state::Stream &s) {
    char magic[8];
    std::memcpy(magic, kStateMagic, sizeof magic);
    s.bytes(magic, sizeof magic);
    std::uint32_t version = kStateVersion;
    s.pod(version);
    if (std::memcmp(magic, kStateMagic, sizeof magic) != 0) throw std::runtime_error("not a state file");
    if (version != kStateVersion && !(s.loading() && version == 2)) throw std::runtime_error("state file from another version");
    s.set_version(version);
    s.tag("ee");
    s.pod(g_cpu);
    s.bytes(g_ram, kRamSize);
    s.bytes(g_spr, kScratchpadSize);
    s.pod(g_base);
    s.pod(g_given);
    s.pod(g_frames);
    s.pod(g_iop_synced);
    {
        // The video mode is detected by the game at boot (this PAL release
        // runs native 50 Hz / 25 logic updates). Old savestates created while
        // the PAL->NTSC video-mode patch was active stored pal=false; keep the
        // current boot mode on load so cutscenes stay in step with the 48 kHz
        // audio stream.
        const bool current_pal = g_options.pal;
        s.pod(g_options.pal);
        if (s.loading()) g_options.pal = current_pal;
    }
    s.vec(g_events, [&s](Event &e) {
        s.pod(e.id);
        s.pod(e.at);
        if (s.loading()) e.action = event_action(e.id, e.at);
    });
    kernel::state(s);
    hw::state(s);
    dmac::state(s);
    sync_vu_thread();
    vif::state(s);
    vu::state(s);
    ipu::state(s);
    gs::state(s);
    gif::state(s);
    iop::state(s);
    sif::state(s);
    s.tag("end");
}

}

bool save_state(const std::string &path) {
    try {
        state::Writer w;
        machine_state(w);
        const std::size_t rawSize = w.out.size();
        uLongf compCap = compressBound(static_cast<uLong>(rawSize));
        std::vector<Bytef> comp(compCap);
        const int zr = compress2(comp.data(), &compCap,
                                 reinterpret_cast<const Bytef *>(w.out.data()),
                                 static_cast<uLong>(rawSize), 6);
        if (zr != Z_OK) throw std::runtime_error("zlib compression failed");
        const std::uint64_t compSize = static_cast<std::uint64_t>(compCap);
        std::ofstream out(path, std::ios::binary);
        out.write(kStatePackMagic, sizeof kStatePackMagic);
        auto write_u64le = [&out](std::uint64_t v) {
            unsigned char b[8];
            for (int i = 0; i < 8; ++i) { b[i] = static_cast<unsigned char>(v & 0xFFu); v >>= 8; }
            out.write(reinterpret_cast<const char *>(b), 8);
        };
        write_u64le(rawSize);
        write_u64le(compSize);
        out.write(reinterpret_cast<const char *>(comp.data()), static_cast<std::streamsize>(compSize));
        if (!out) throw std::runtime_error("cannot write " + path);
        std::fprintf(stderr, "[state] saved frame %llu to %s (%zu KB -> %zu KB, %.1f%%)\n",
                     static_cast<unsigned long long>(g_frames), path.c_str(), rawSize >> 10,
                     static_cast<std::size_t>(compSize) >> 10,
                     rawSize ? 100.0 * static_cast<double>(compSize) / static_cast<double>(rawSize) : 0.0);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot save: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::uint8_t *data, std::size_t size) {
    try {
        state::Reader r(data, size);
        // The custom state only carries VRAM, not the backend's GS registers
        // and texture cache. Reset GSdx first so a stale/partial environment
        // cannot corrupt the cache on the first draw; the VRAM upload that
        // follows repopulates the textures.
        if (gs::gsdx_ipc::active())
            gs::gsdx_ipc::send_reset();
        machine_state(r);
        // The GSdx backend starts with empty GIF path state; a savestate saved
        // in the middle of a GIF tag would make the next packet a continuation
        // and desync the backend (a huge NLOOP then reads past the ring). Start
        // both sides on a tag boundary.
        gif::reset();
        g_resumed = true;
        std::fprintf(stderr, "[state] loaded frame %llu\n", static_cast<unsigned long long>(g_frames));
        // Opt-in: the HUD lives in the saved framebuffer and is not redrawn by
        // the game every frame. A quick START/START toggles the Master Mode
        // menu, which makes the game redraw the HUD at the current aspect and
        // internal scale (needed after changing PS2_PRESENT_AR or resolution).
        if (const char *refresh = std::getenv("PS2_HUD_REFRESH")) {
            unsigned long long a = 30, b = 90;
            if (std::sscanf(refresh, "%llu,%llu", &a, &b) != 2) { a = 30; b = 90; }
            const std::uint64_t f = g_frames + a;
            g_options.presses.push_back(Press{f, 4, static_cast<std::uint16_t>(1u << 3), 0});
            g_options.presses.push_back(Press{g_frames + b, 4, static_cast<std::uint16_t>(1u << 3), 0});
            std::fprintf(stderr, "[hud] refresh: START at %llu and %llu\n",
                         static_cast<unsigned long long>(f), static_cast<unsigned long long>(g_frames + b));
        }
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot load: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "[state] cannot open %s\n", path.c_str());
        return false;
    }
    char magic[8] = {};
    if (!in.read(magic, sizeof magic)) {
        std::fprintf(stderr, "[state] cannot read %s\n", path.c_str());
        return false;
    }
    if (std::memcmp(magic, kStatePackMagic, sizeof magic) == 0) {
        auto read_u64le = [&in, &path](std::uint64_t &v) -> bool {
            unsigned char b[8];
            if (!in.read(reinterpret_cast<char *>(b), 8)) return false;
            v = 0;
            for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
            return true;
        };
        std::uint64_t rawSize = 0, compSize = 0;
        if (!read_u64le(rawSize) || !read_u64le(compSize) || rawSize > (256ull << 20) || compSize == 0) {
            std::fprintf(stderr, "[state] corrupt compressed state header: %s\n", path.c_str());
            return false;
        }
        std::vector<Bytef> comp(static_cast<std::size_t>(compSize));
        if (!in.read(reinterpret_cast<char *>(comp.data()), static_cast<std::streamsize>(compSize))) {
            std::fprintf(stderr, "[state] compressed state truncated: %s\n", path.c_str());
            return false;
        }
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(rawSize));
        uLongf destLen = static_cast<uLongf>(rawSize);
        if (uncompress(raw.data(), &destLen, comp.data(), static_cast<uLong>(compSize)) != Z_OK || destLen != rawSize) {
            std::fprintf(stderr, "[state] cannot decompress state: %s\n", path.c_str());
            return false;
        }
        return load_state(raw.data(), raw.size());
    }
    in.seekg(0, std::ios::beg);
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(in), {}};
    return load_state(data.data(), data.size());
}

void request_save_state(const std::string &path) {
    {
        std::lock_guard<std::mutex> lock(g_state_action_mutex);
        g_state_action_path = path;
    }
    g_state_action.store(1);
}

void request_load_state(const std::string &path) {
    {
        std::lock_guard<std::mutex> lock(g_state_action_mutex);
        g_state_action_path = path;
    }
    g_state_action.store(2);
}

void request_restart(const std::string &state_path) {
    {
        std::lock_guard<std::mutex> lock(g_restart_mutex);
        g_restart_path = state_path;
    }
    g_restart_ready.store(false);
    g_restart_request.store(true);
}

bool restart_ready() { return g_restart_ready.load(std::memory_order_acquire); }

const std::string &restart_state_path() { return g_restart_path; }

std::uint64_t frame_count() { return g_frames; }

bool load_elf(const std::string &path, std::uint32_t &entry) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) return false;
    const auto u32 = [&](std::size_t o) { std::uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    const auto u16 = [&](std::size_t o) { std::uint16_t v; std::memcpy(&v, data.data() + o, 2); return v; };
    entry = u32(24);
    const std::uint32_t phoff = u32(28);
    for (std::uint32_t i = 0; i < u16(44); ++i) {
        const std::size_t ph = phoff + i * u16(42);
        if (u32(ph) != 1) continue;
        const std::uint32_t offset = u32(ph + 4), vaddr = physical(u32(ph + 8)), filesz = u32(ph + 16), memsz = u32(ph + 20);
        if (vaddr + memsz > kRamSize || offset + filesz > data.size()) return false;
        std::memcpy(g_ram + vaddr, data.data() + offset, filesz);
        watch_span(vaddr, filesz, "boot:load_exec");
        std::memset(g_ram + vaddr + filesz, 0, memsz - filesz);
    }
    return true;
}

void sync_iop() {
    const std::uint64_t t = now();
    if (t > g_iop_synced) {
        if (g_timing) {
            const auto a = std::chrono::steady_clock::now();
            iop::run(t - g_iop_synced);
            g_iop_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count();
            ++g_iop_calls;
        } else {
            iop::run(t - g_iop_synced);
        }
        g_iop_synced = t;
    }
    if (g_timing) {
        const auto a = std::chrono::steady_clock::now();
        sif::pump();
        g_sif_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count();
    } else {
        sif::pump();
    }
}

void request_iop_sync() {
    if (g_cpu.budget > 64) set_budget(g_cpu, 64);
}

void boot(std::uint32_t entry, const std::vector<std::string> &args) {
    g_loop_stats = std::getenv("PS2_LOOP_STATS") != nullptr;
    g_perf_stats = std::getenv("PS2_PERF") != nullptr;
    g_timing = g_loop_stats || g_perf_stats;
    init_watch();
    hw::reset();
    kernel::reset();
    disc::set_overlay_root(g_options.disc_overlay_path);
    if (!g_options.disc_path.empty() && !disc::open(g_options.disc_path))
        std::fprintf(stderr, "[ee] cannot open disc image %s\n", g_options.disc_path.c_str());
    iop::set_trace(g_options.trace_iop_modules, g_options.trace_iop_hle);
    iop::reset();
    std::vector<std::string> guest_args = args;
    if (!guest_args.empty() && guest_args[0].find(':') == std::string::npos) {
        std::string name = guest_args[0].substr(guest_args[0].find_last_of("/\\") + 1);
        for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        guest_args[0] = "cdrom0:\\" + name + ";1";
    }
    std::uint32_t argv = 0x00000800u, payload = argv + 4u * static_cast<std::uint32_t>(guest_args.size() + 1);
    for (std::size_t i = 0; i < guest_args.size(); ++i) {
        store<std::uint32_t>(g_ram + argv + 4 * i, payload);
        std::memcpy(g_ram + payload, guest_args[i].c_str(), guest_args[i].size() + 1);
        payload += static_cast<std::uint32_t>(guest_args[i].size() + 1);
    }
    store<std::uint32_t>(g_ram + argv + 4 * guest_args.size(), 0);
    kernel::start_main_thread(entry, 0, static_cast<std::uint32_t>(guest_args.size()), argv);
    apply_patches(true);
    schedule(hw::kEventVblank, frame_cycles(), vblank);
}

int run() {
    Cpu &c = g_cpu;
    {
        const char *ntsc = std::getenv("PS2_60FPS_NTSC");
        gen::g_time_scale = g_retime_enabled ? g_retime_scale : anim_dt_scale();
        std::fprintf(stderr, "[retime] mode %s (scale %.4f) PS2_60FPS=%s PS2_60FPS_NTSC=%s\n",
                     retime_label(), gen::g_time_scale,
                     std::getenv("PS2_60FPS") ? "1" : "(unset)", ntsc ? ntsc : "(unset)");
    }
    if (!g_resumed) set_budget(c, kMaxSlice);
    // Smooth real-time pacing: host callback every 4 ms of emulated time.
    // Sleeping in sub-frame slices keeps audio burst latency small instead of
    // queueing a whole 20 ms field at once.
    g_pace_next = now() + kPaceSliceCycles;
    while (!g_halted) {
        check_pace();
        if (g_state_action.load(std::memory_order_acquire)) {
            if (const int action = g_state_action.exchange(0)) {
                std::string path;
                {
                    std::lock_guard<std::mutex> lock(g_state_action_mutex);
                    path = g_state_action_path;
                }
                if (action == 1) save_state(path);
                else if (action == 2) load_state(path);
            }
        }
        if (g_restart_request.load(std::memory_order_acquire)) {
            if (g_restart_request.exchange(false)) {
                std::string path;
                {
                    std::lock_guard<std::mutex> lock(g_restart_mutex);
                    path = g_restart_path;
                }
                bool saved = false;
                if (!path.empty()) {
                    std::error_code ec;
                    const auto parent = std::filesystem::path(path).parent_path();
                    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
                    saved = save_state(path);
                }
                if (saved) {
                    g_restart_ready.store(true, std::memory_order_release);
                    halt("restart for graphics API/renderer");
                    break;
                }
                std::fprintf(stderr, "[restart] state save failed; keeping the current backend\n");
            }
        }
        if (g_state_request) {
            g_state_request = false;
            save_state(g_options.save_state_path);
        }
        c.pc &= ~kUnwind;
        const auto la = g_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        run_due_events();
        const auto lb = g_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        kernel::service(c);
        const auto lc = g_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (g_timing) {
            g_ev_ms += std::chrono::duration<double, std::milli>(lb - la).count();
            g_svc_ms += std::chrono::duration<double, std::milli>(lc - lb).count();
        }
        if (g_halted) break;
        if (c.pc == kIdle) {
            const auto ia = g_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            idle(c);
            if (g_timing) g_idle_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ia).count();
            continue;
        }
        if (c.budget <= 0) refill(c);
        dispatch(c, 0, 0);
        if (g_timing) ++g_disp_calls;
        if (g_timing) g_disp_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lc).count();
    }
    kernel::dump();
    iop::dump();
    sif::dump();
    if (const char *peek = std::getenv("PS2_PEEK")) {
        std::uint32_t at = 0, len = 0;
        if (std::sscanf(peek, "%x,%x", &at, &len) == 2)
            for (std::uint32_t i = 0; i < len; i += 16) {
                std::fprintf(stderr, "[peek] %08X:", at + i);
                for (std::uint32_t j = 0; j < 16 && i + j < len; j += 4) std::fprintf(stderr, " %08X", ld32(at + i + j));
                std::fprintf(stderr, "\n");
            }
    }
    if (const char *path = std::getenv("PS2_DUMP")) {
        if (std::FILE *f = std::fopen(path, "wb")) {
            std::fwrite(g_ram, 1, kRamSize, f);
            std::fwrite(iop::ram_ptr(0), 1, iop::kRamSize, f);
            std::fwrite(iop::spu2::ram(), 2, 1u << 20, f);
            std::fclose(f);
        }
    }
    gs::stats();
    ipu::stats();
    if (const char *path = std::getenv("PS2_DUMP_AUDIO")) iop::spu2::dump_audio(path);
    if (std::getenv("PS2_TRACE_SPU2")) iop::spu2::dump_voices();
    dmac::stats();
    gif::stats();
    vif::stats();
    std::fprintf(stderr, "[ee] stopped after %llu frames, %llu cycles: %s\n",
                 static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(now()), g_halt_reason.c_str());
    if (g_timing && g_sum_frames) {
        const double wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_perf_start).count();
        const double n = static_cast<double>(g_sum_frames);
        const double vu_idle = vu_thread_idle_ms() - g_perf_idle0;
        const double gs_wait = (gs::queue::producer_wait_ns() - g_perf_wait0) / 1.0e6 / n;
        const double cpu = (process_cpu_ms() - static_cast<double>(g_perf_cpu0)) / n;
        const double disc_ms = static_cast<double>(disc::read_ns() - g_perf_disc0) / 1.0e6 / n;
        const double disc_mb = static_cast<double>(disc::read_bytes() - g_perf_discb0) / 1048576.0 / n;
        std::fprintf(stderr,
                     "[perf] %llu frames, %.2f ms/frame | cpu %.2f | ee %.2f | gs-wait %.2f | disc %.2fms/%.1fMB | iop %.2f | sif %.2f | svc %.2f | idle %.2f | vu busy %.1f%% aot %llu/%llu\n",
                     (unsigned long long)g_sum_frames, wall / n, cpu, g_sum_disp / n, gs_wait, disc_ms, disc_mb, g_sum_iop / n, g_sum_sif / n, g_sum_svc / n,
                     g_sum_idle / n, wall > 0 ? (wall - vu_idle) / wall * 100.0 : 0.0,
                     (unsigned long long)vu::aot_hits(), (unsigned long long)vu::aot_misses());
    }
    return 0;
}

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::display(rgba, width, height); }
bool attach_window(const WindowTarget &t) { return gs::attach_window(static_cast<int>(t.kind), t.display, t.window, t.surface, t.selector, t.width, t.height); }
void detach_window() { gs::detach_window(); }
void resize_window(std::uint32_t width, std::uint32_t height) { gs::resize_window(width, height); }
bool present_frame(int mode) { return gs::present(mode); }
bool direct_present() { return gs::gsdx_ipc::direct_present(); }
void set_android_surface(void *window, int width, int height) { gs::gsdx_ipc::set_android_surface(window, width, height); }
void set_screen_size(int width, int height) { gs::gsdx_ipc::set_screen_size(width, height); }
int max_upscale_for_screen() { return gs::gsdx_ipc::max_upscale_for_screen(); }
void set_android_video_settings(int upscale, int filter, int aniso) {
    gs::gsdx_ipc::set_upscale_preference(upscale);
    g_options.filter = filter;
    g_options.aniso = aniso;
    gs::gsdx_ipc::set_filter(filter < 0 ? 2 : filter == 0 ? 0 : 1, aniso);
}
void set_android_aspect(const char *mode) {
    const char *m = mode ? mode : "Auto";
    int code = 0; // Auto -> Stretch (FOV follows the device aspect)
    float ratio = 16.0f / 9.0f;
    if (std::strcmp(m, "16:9") == 0) code = 3;
    else if (std::strcmp(m, "4:3") == 0) code = 2;
    else if (std::strcmp(m, "21:9") == 0) code = 5;
    else if (std::strcmp(m, "32:9") == 0) { code = 8; ratio = 32.0f / 9.0f; }
    gs::gsdx_ipc::set_aspect(code, ratio);
}
void init_graphics() { gs::init(); }
void shutdown_graphics() { gs::shutdown_graphics(); }
void start_render_thread() { gs::start_thread(); }
void start_vu_thread() { gs::queue::vu().start(32u << 20); }

std::atomic<double> g_vu_idle_ms{0.0};

double vu_thread_idle_ms() { return g_vu_idle_ms.load(); }
std::uint64_t vu1_interpreted_calls() { return vu::interpreted_calls(); }

namespace {

// ---- Pose interpolation, synchronous variant (PS2_INTERP_SYNC) ------------
// The extra draw is executed by the VU thread right after the content frame's
// present, inside the same ring batch. That removes the one-field lag of the
// vblank-driven variant (the render thread never gets to overwrite the extra
// draw before the next display field).
bool g_interp_rec = false;
std::vector<gs::queue::CapturedCmd> g_interp_list;
std::vector<std::uint8_t> g_interp_snap;
std::vector<vif::UnpackBlock> g_interp_prev, g_interp_cur;

float interp_sync_alpha() {
    static const float a = [] {
        const char *e = std::getenv("PS2_INTERP_ALPHA");
        return static_cast<float>(e ? std::atof(e) : 0.5);
    }();
    return a;
}

void interp_sync_tick_start() {
    if (std::getenv("PS2_INTERP_SYNC_DEBUG")) std::fprintf(stderr, "[sync] tick start\n");
    state::Writer w;
    vu::state(w);
    vif::state(w);
    gif::state(w);
    g_interp_snap.swap(w.out);
    g_interp_list.clear();
    g_interp_list.reserve(32768);
    vif::unpack_clear();
    g_interp_rec = true;
}

void interp_sync_extra() {
    g_interp_rec = false;
    if (std::getenv("PS2_INTERP_SYNC_DEBUG"))
        std::fprintf(stderr, "[sync] extra draw: list %zu cmds\n", g_interp_list.size());
    bool content = false;
    for (const auto &c : g_interp_list)
        if (c.type == static_cast<std::uint32_t>(gs::queue::kVif1) && !c.data.empty()) { content = true; break; }
    if (!content) return;   // spare field: nothing to interpolate

    g_interp_prev = std::move(g_interp_cur);
    g_interp_cur = vif::unpack_tick();
    if (g_interp_prev.empty() || g_interp_cur.empty()) return;

    std::size_t paired = 0;
    for (std::size_t i = 0; i < g_interp_cur.size() && i < g_interp_prev.size(); ++i)
        if (g_interp_cur[i].addr == g_interp_prev[i].addr && g_interp_cur[i].words == g_interp_prev[i].words)
            ++paired;
    if (paired * 4 < g_interp_cur.size() * 3) return;

    // Keep the exact end-of-tick state so the extra draw cannot contaminate the
    // next tick even if the game does not re-upload everything.
    std::vector<std::uint8_t> end_state;
    {
        state::Writer w;
        vu::state(w);
        vif::state(w);
        gif::state(w);
        end_state.swap(w.out);
    }
    {
        state::Reader r(g_interp_snap.data(), g_interp_snap.size());
        vu::state(r);
        vif::state(r);
        gif::state(r);
    }
    // The VU1 output carries GS register writes (DISPFB/DISPLAY/PMODE), which
    // would otherwise switch the displayed buffer/size mid-field.
    const gs::DisplayRegs saved_regs = gs::display_regs();
    gs::queue::trace_phase(1);
    vif::unpack_substitute(&g_interp_cur, &g_interp_prev, interp_sync_alpha());
    for (const auto &c : g_interp_list) {
        switch (c.type) {
        case gs::queue::kVif1:
            if (!c.data.empty()) vif::transfer(1, c.data.data(), c.arg0);
            break;
        case gs::queue::kVif1Write:
            vif::write(1, c.arg0, c.arg1);
            break;
        case gs::queue::kGif:
            // The EE-side GS setup (path 3) is part of the tick's state machine:
            // without it the VU1 packets land on a different GS state and the
            // extra draw corrupts. Replay it, then restore the display regs.
            if (!c.data.empty())
                gs::queue::render().post(gs::queue::kGif, c.arg0, c.arg1, c.data.data(),
                                         static_cast<std::uint32_t>(c.data.size()));
            break;
        case gs::queue::kGifReset:
            gs::queue::render().post(gs::queue::kGifReset, 0, 0, nullptr, 0);
            break;
        default:
            break;   // present / vblank are not repeated
        }
    }
    vif::unpack_substitute_end();
    gs::queue::trace_phase(0);
    gs::queue::render().post(gs::queue::kRestoreDisplay, 0, 0, &saved_regs, sizeof saved_regs);
    {
        state::Reader r(end_state.data(), end_state.size());
        vu::state(r);
        vif::state(r);
        gif::state(r);
    }
    static std::uint64_t replays = 0;
    ++replays;
    if (replays <= 5 || replays % 120 == 0)
        std::fprintf(stderr, "[interpsync] replay %zu cmds, %zu/%zu uploads paired\n",
                     g_interp_list.size(), paired, g_interp_cur.size());
}

}  // namespace

void run_vu_thread() {
#if defined(__aarch64__)
    // Must be active before any recompiled VU1 program runs (vout/vnorm use
    // hardware denormal flush instead of the full vfix on the VU thread).
    {
        std::uint64_t fpcr;
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        fpcr |= 1ull << 24;
        asm volatile("msr fpcr, %0" :: "r"(fpcr));
        asm volatile("isb" ::: "memory");
    }
#endif
    gs::queue::role() = gs::queue::Role::Vu;
    gs::queue::Ring &in = gs::queue::vu();
    for (;;) {
        gs::queue::Header h;
        const std::uint8_t *payload = nullptr;
        while (in.peek(h, payload)) {
            if (h.type == gs::queue::kVuTickStart) {
                interp_sync_tick_start();
            } else if (h.type == gs::queue::kVuExtraDraw) {
                interp_sync_extra();
            } else if (g_interp_rec) {
                gs::queue::CapturedCmd c;
                c.type = h.type; c.arg0 = h.arg0; c.arg1 = h.arg1;
                if (h.bytes && payload) c.data.assign(payload, payload + h.bytes);
                g_interp_list.push_back(std::move(c));
            }
            switch (h.type) {
            case gs::queue::kVuTickStart: case gs::queue::kVuExtraDraw: break;
            case gs::queue::kVif1: vif::set_source_tag(h.arg1); vif::transfer(1, payload, h.arg0); break;
            case gs::queue::kVif1Write: vif::write(1, h.arg0, h.arg1); break;
            case gs::queue::kVuReset:
                vif::reset_vu_side();
                vu::reset();
                break;
            case gs::queue::kVuFence:
                g_vu_fence.fetch_add(1);
                gs::queue::notify(g_vu_fence);
                break;
            default: gs::queue::render().post(static_cast<gs::queue::Type>(h.type), h.arg0, h.arg1, payload, h.bytes); break;
            }
            in.pop(h);
        }
        const auto start = std::chrono::steady_clock::now();
        in.wait_for_work(50);
        g_vu_idle_ms.store(g_vu_idle_ms.load() + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
}
void present_log_mark(char kind) { present_log(kind, 0); }
bool loop_stats_on() {
    // Called from the host thread (window.cpp) and the runtime; the Android
    // host sets PS2_LOOP_STATS in SDL_main, after library load.
    static const bool on = std::getenv("PS2_LOOP_STATS") != nullptr || std::getenv("PS2_PERF") != nullptr;
    return on;
}
void note_pace_wait(double ms) { g_wait_pace_ms += ms; }
void note_main_render(double ms) { g_main_render_ms += ms; }
void note_main_wait(double ms) { g_main_wait_ms += ms; }
void note_present_wait(double ms) { g_wait_present_ms += ms; }

void post_present(int mode) {
    present_log('E', mode);
    gs::post_present(mode);
}
bool game_frame_new() { return g_new_frame; }

Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> &copy,
                        const std::function<void()> &before_present, double budget_ms) {
    static std::vector<std::uint32_t> frame;
    return gs::render_pending([&](const gs::DisplayRegs &regs, int mode) {
        if (before_present) before_present();
        if (surface) {
            present_log('P', mode);
            gs::present(regs, mode);
            present_log('Q', mode);
            return;
        }
        std::uint32_t width = 0, height = 0;
        if (copy && gs::copy_frame(regs, frame, width, height)) copy(frame.data(), width, height);
    }, budget_ms);
}

void wait_render_work(int timeout_ms) { gs::queue::render().wait_for_work(timeout_ms); }
void wake_render_thread() { gs::queue::render().wake(); }
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::copy_frame(rgba, width, height); }

bool parse_press(const std::string &spec, Press &press) {
    static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    const auto colon = spec.find(':');
    if (colon == std::string::npos) return false;
    press.frame = std::strtoull(spec.c_str(), nullptr, 10);
    std::string rest = spec.substr(colon + 1);
    press.frames = 6;
    const auto second = rest.find(':');
    if (second != std::string::npos) {
        press.frames = static_cast<std::uint32_t>(std::strtoul(rest.c_str() + second + 1, nullptr, 10));
        rest = rest.substr(0, second);
    }
    press.buttons = 0;
    press.stick = 0;
    static const char *const kStick[4] = {"lup", "ldown", "lleft", "lright"};
    std::size_t start = 0;
    while (start <= rest.size()) {
        const auto plus = rest.find('+', start);
        const std::string name = rest.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        int bit = -1;
        for (int i = 0; i < 16; ++i)
            if (name == kNames[i]) bit = i;
        int axis = -1;
        for (int i = 0; i < 4; ++i)
            if (name == kStick[i]) axis = i;
        if (bit < 0 && axis < 0) return false;
        if (bit >= 0) press.buttons |= static_cast<std::uint16_t>(1u << bit);
        else press.stick |= static_cast<std::uint8_t>(1u << axis);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return true;
}

bool load_patches(const std::string &path) {
    std::ifstream in(path);
    if (!in) return false;
    const bool log = std::getenv("PS2_PATCH_LOG") != nullptr;
    const auto add = [&](unsigned place, unsigned bytes, unsigned long address, unsigned long long value) {
        g_options.patches.push_back({static_cast<std::uint8_t>(place), static_cast<std::uint8_t>(bytes),
                                     static_cast<std::uint32_t>(address), value});
        if (log)
            std::fprintf(stderr, "[patch] loaded place %u addr %08lX bytes %u value %08llX\n",
                         place, address & 0x0FFFFFFFu, bytes, value & 0xFFFFFFFFull);
    };
    std::string line;
    while (std::getline(in, line)) {
        std::size_t a = 0, z = line.size();
        while (a < z && std::isspace(static_cast<unsigned char>(line[a]))) ++a;
        while (z > a && std::isspace(static_cast<unsigned char>(line[z - 1]))) --z;
        std::string text = line.substr(a, z - a);
        if (text.empty() || text[0] == '#' || text[0] == ';' || text[0] == '[')
            continue;
        // Drop trailing comments (both pnach/cheat styles use // and #).
        const std::size_t slash = text.find("//");
        if (slash != std::string::npos) text.resize(slash);
        const std::size_t hash = text.find('#');
        if (hash != std::string::npos) text.resize(hash);
        z = text.size();
        while (z && std::isspace(static_cast<unsigned char>(text[z - 1]))) --z;
        text.resize(z);
        if (text.empty()) continue;
        // PCSX2 pnach: patch=<place>,EE,<address>,<type>,<value>
        if (text.rfind("patch=", 0) == 0) {
            char place[16] = {}, cpu[8] = {}, addr[24] = {}, type[16] = {}, value[32] = {};
            if (std::sscanf(text.c_str() + 6, "%15[^,],%7[^,],%23[^,],%15[^,],%31[^,]",
                            place, cpu, addr, type, value) != 5)
                continue;
            if (std::strcmp(cpu, "EE") != 0) continue;
            unsigned long address = std::strtoul(addr, nullptr, 16);
            unsigned long long data = std::strtoull(value, nullptr, 16);
            unsigned bytes = 0;
            if (std::strcmp(type, "byte") == 0) bytes = 1;
            else if (std::strcmp(type, "short") == 0) bytes = 2;
            else if (std::strcmp(type, "word") == 0) bytes = 4;
            else if (std::strcmp(type, "double") == 0) bytes = 8;
            else if (std::strcmp(type, "extended") == 0) {
                // The leading nibble of the address carries the width; the rest
                // is the physical EE address (0x2aaaaaaa -> 32-bit write).
                const unsigned width = static_cast<unsigned>(address >> 28);
                if (width > 3) continue;
                bytes = 1u << width;
                address &= 0x0FFFFFFFu;
            } else continue;
            const unsigned place_n = static_cast<unsigned>(std::strtoul(place, nullptr, 10));
            if (place_n == 2) { add(0, bytes, address, data); add(1, bytes, address, data); }
            else add(place_n == 0 ? 0u : 1u, bytes, address, data);
            continue;
        }
        // PCSX2 cheat lines: "<8 hex digits> <value>". Only the data-write
        // forms (leading nibble 0..3) are used; mastercodes/conditionals are
        // skipped. These are applied continuously so a later game store does
        // not undo them.
        {
            char t1[16] = {}, t2[32] = {};
            const int n = std::sscanf(text.c_str(), "%15s %31s", t1, t2);
            const auto hexlen = [](const char *t) {
                std::size_t k = 0;
                while (t[k] && std::isxdigit(static_cast<unsigned char>(t[k]))) ++k;
                return k;
            };
            if (n >= 1 && hexlen(t1) == 8 && t1[8] == 0) {
                // A cheat line. Mastercodes/conditionals (leading nibble 8 and
                // up) are not data writes, so they are ignored here.
                if (n == 2 && hexlen(t2) >= 1 && t2[hexlen(t2)] == 0) {
                    const unsigned long address = std::strtoul(t1, nullptr, 16);
                    const unsigned width = static_cast<unsigned>(address >> 28);
                    if (width <= 3)
                        add(1, 1u << width, address & 0x0FFFFFFFu, std::strtoull(t2, nullptr, 16));
                }
                continue;
            }
        }
        // Legacy recomp format: place address bytes value.
        unsigned place = 0, bytes = 0;
        unsigned long address = 0;
        unsigned long long value = 0;
        if (std::sscanf(text.c_str(), "%u %lx %u %llx", &place, &address, &bytes, &value) == 4)
            add(place, bytes, address, value);
    }
    if (log)
        std::fprintf(stderr, "[patch] %s: %zu patch%s\n", path.c_str(), g_options.patches.size(),
                     g_options.patches.size() == 1 ? "" : "es");
    return true;
}

bool parse_axis(const std::string &spec, AxisPress &press) {
    static const char *const kNames[4] = {"rx", "ry", "lx", "ly"};
    std::size_t at = 0;
    const auto field = [&](std::string &out) {
        const auto colon = spec.find(':', at);
        if (colon == std::string::npos) return false;
        out = spec.substr(at, colon - at);
        at = colon + 1;
        return true;
    };
    std::string frame, axis, value;
    if (!field(frame) || !field(axis)) return false;
    const auto tail = spec.find(':', at);
    value = spec.substr(at, tail == std::string::npos ? std::string::npos : tail - at);
    press.frame = std::strtoull(frame.c_str(), nullptr, 10);
    press.axis = -1;
    for (int i = 0; i < 4; ++i)
        if (axis == kNames[i]) press.axis = i;
    if (press.axis < 0) return false;
    press.value = static_cast<std::uint8_t>(std::strtoul(value.c_str(), nullptr, 0));
    press.frames = 6;
    if (tail != std::string::npos) press.frames = static_cast<std::uint32_t>(std::strtoul(spec.c_str() + tail + 1, nullptr, 10));
    return press.frame || press.frames;
}

std::uint32_t internal_scale() { return gs::gpu::scale(); }
std::uint32_t internal_width() { return gs::gpu::internal_width(); }
std::uint32_t internal_height() { return gs::gpu::internal_height(); }
std::uint32_t present_width() { return gs::gpu::present_width(); }
std::uint32_t present_height() { return gs::gpu::present_height(); }

void set_render_scale_for_width(unsigned width) { set_render_scale_for_size(width, 0); }

void set_render_scale_for_size(unsigned width, unsigned height) {
    // Hidden benchmark override; not a user setting.
    if (const char *env = std::getenv("PS2_INTERNAL_SCALE")) {
        const auto forced = static_cast<std::uint32_t>(std::atoi(env));
        if (forced && forced != gs::gpu::scale()) gs::gpu::set_scale(forced);
        return;
    }
    const std::uint32_t scale = gs::gpu::preferred_scale_for_size(width, height);
    if (scale != gs::gpu::scale()) gs::gpu::set_scale(scale);
}

void refresh_hud_scale() { gs::gpu::refresh_hud_scale(); }

void set_render_scale(unsigned scale) {
    if (scale > 0 && scale != gs::gpu::scale()) gs::gpu::set_scale(scale);
}

void set_vsync(bool on) {
    g_options.vsync = on;
    gs::gpu::set_vsync(on);
}

void set_texture_filter(int filter) {
    g_options.filter = filter;
    // The per-texture native grid is selected inside the GPU draw path from
    // g_options.filter; the global grid stays on the supersampled default.
}

bool mode_select_active() {
    // The top-level Mode Select screen keeps a live mode object and the scene
    // manager reports scene 1 with the transition flag cleared. Other menus
    // (character select, battle) report different values.
    const std::uint32_t object = ld32(0x00617D0Cu);
    if (object == 0) return false;
    if (ld32(object) != 4u) return false;
    const std::uint32_t manager = ld32(0x00617D00u);
    if (manager == 0) return false;
    return ld32(manager + 12u) == 1u && ld32(manager + 16u) == 0u;
}

bool master_mode_active() {
    // Scene 4 is the Master Mode 3D world and its pause overlay; object type 2
    // with the hub checks keeps this out of battles and other screens.
    const std::uint32_t object = ld32(0x00617D0Cu);
    if (object == 0 || ld32(object) != 2u) return false;
    const std::uint32_t manager = ld32(0x00617D00u);
    if (manager == 0) return false;
    return ld32(manager + 12u) == 4u && ld32(manager + 16u) == 1u;
}

bool master_mode_menu_active() {
    // 0x617CE8 is the game's menu-state word: the Master Mode pause sets bit
    // 0x800, while the world, the opening cutscene and Mode Select keep it
    // clear (battle uses other bits, e.g. 0x2020).
    return master_mode_active() && (ld32(0x00617CE8u) & 0x800u) != 0;
}

bool recomp_menu_available() { return mode_select_active() || master_mode_active(); }

bool menu_screen_native_aspect() {
    // The game's 2D screens are native 4:3. Scene ids seen in this build:
    // 0 title/loading, 1 Mode Select, 2 battle/gameplay (3D), 3 character
    // select/VS/Practice, 4 Master Mode (3D world + 2D pause overlay).
    const std::uint32_t manager = ld32(0x00617D00u);
    if (manager == 0) return mode_select_active();
    const std::uint32_t scene = ld32(manager + 12u);
    if (scene == 0u || scene == 1u || scene == 3u) return true;
    // Everything else (battle, Master Mode world AND its pause overlay) uses
    // the chosen presentation aspect/FOV. The pause menu must stay 16:9/21:9.
    return false;
}

void dump_recomp_menu() {
    menu::menu().print(stderr);
}

double gpu_busy_ms() { return gs::gpu_busy_ms(); }
bool gs_threaded_present() { return gs::gpu_threaded_present(); }
bool update_overlay() { return gs::gpu_update_overlay(); }
bool present_surface_wait(int timeout_ms) { return gs::gpu_present_surface_wait(timeout_ms); }
bool present_surface_repeat() { return gs::gpu_present_surface_repeat(); }
std::uint64_t present_backlog() { return gs::gpu_present_backlog(); }

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_browser_yield, (), {
    if (!Module.yieldPort) {
        const channel = new MessageChannel();
        Module.yieldWaiters = [];
        channel.port1.onmessage = () => Module.yieldWaiters.shift()();
        Module.yieldPort = channel.port2;
    }
    await new Promise((resolve) => { Module.yieldWaiters.push(resolve); Module.yieldPort.postMessage(0); });
});
void browser_yield() { ps2_browser_yield(); }
#else
void browser_yield() {}
#endif

std::uint64_t frames_run() { return g_frames; }
std::uint64_t primitives_drawn() { return gs::primitives_drawn(); }
void set_pad_buttons(std::uint16_t pressed, int pad) { iop::sio2::set_buttons(pad, pressed); }
void set_pad_axis(int axis, std::uint8_t value, int pad) { iop::sio2::set_axis(pad, axis, value); }
void set_pad_pressure(int button, std::uint8_t value, int pad) { iop::sio2::set_pressure(pad, button, value); }
void set_pad_connected(int pad, bool connected) { iop::sio2::set_connected(pad, connected); }
std::uint16_t pad_rumble(int pad) { return iop::sio2::rumble(pad); }
void set_audio_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { iop::spu2::set_sink(std::move(sink)); }

}

namespace gen {
// Animation step per logic update: 1.0 at 30 fps, 0.5 at 60 fps (NTSC speed)
// and 25/60 at 60 fps (original PAL speed).
std::uint32_t g_anim_dt_bits = 0x3F800000u;
// The disc is PAL (25 fps): PS2_60FPS defaults to the original PAL speed.
// PS2_60FPS_NTSC selects the 30 fps NTSC speed instead.
// 60 fps at the original PAL speed is the default now. PS2_NO_RETIME restores
// the plain 30 fps NTSC behaviour, PS2_60FPS_NTSC selects 60 fps at NTSC speed.
float g_time_scale = [] {
    if (const char *s = std::getenv("PS2_SPEED")) {
        const float v = std::strtof(s, nullptr);
        if (v > 0.0f && v < 4.0f) return v;
    }
    if (g_env_no_retime) return 1.0f;
    if (g_env_60fps_ntsc) return 0.5f;
    return 25.0f / 60.0f;
}();
}
