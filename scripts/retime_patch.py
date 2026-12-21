#!/usr/bin/env python3
"""Post-process the generated EE code for the 60 fps retime.

The engine is fixed-step: the animation clock accumulator receives a fixed
increment (normally 1.0) per update and fires when it reaches 1.0. Scaling that
increment (0.5) stalls the >=1.0 trigger, so the retime pulses instead: the
increment is applied on every other vblank, keeping 30 Hz playback while the
game logic runs at 60 Hz.

The recompiler emits this accumulator update as:

    c.f[0] = ld32((c.r[N].w[0] + OFFu));
    c.f[1] = fp::add(c.f[0], c.f[12]);
    st32((c.r[N].w[0] + OFFu), c.f[1]);
    ...
    fpu_compare(c, fp::key(c.f[1]) < fp::key(c.f[0]));

This script rewrites those sites (idempotently) to call retime_anim_dt().
It is run by scripts/port.sh after eerecomp, so regenerating the code keeps the
retime working. Usage: retime_patch.py <generated-dir>
"""
import pathlib
import sys

GENERATED = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "generated/naruto")
OLD = "c.f[1] = fp::add(c.f[0], c.f[12]);"
NEW = "c.f[1] = fp::add(c.f[0], retime_anim_dt(c.f[12]));"
DECL = ("namespace ps2 { extern bool g_retime_active; "
        "std::uint64_t frame_count(); }\n\nnamespace gen {\n")
HELPER = '''namespace {
// Retime pulse: the engine is fixed-step, so instead of scaling dt (which
// stalls the >= 1.0 trigger) we advance the animation clock on every other
// vblank, keeping the original 30 Hz playback while logic runs at 60 Hz.
inline float retime_anim_dt(float dt) {
    if (!ps2::g_retime_active) return dt;
    return (ps2::frame_count() & 1ull) ? 0.0f : dt;
}
}
'''


def is_animation_accumulator(lines, i):
    """True when the add is the accumulator update followed by its store."""
    window = "\n".join(lines[i:i + 8])
    return "st32((c.r[" in window and "c.f[1]" in window and "fp::key(c.f[1])" in window


def patch(path):
    text = path.read_text()
    if NEW in text:
        return False
    lines = text.splitlines()
    hits = [i for i, line in enumerate(lines) if line.strip() == OLD and is_animation_accumulator(lines, i)]
    if not hits:
        return False
    for i in hits:
        lines[i] = lines[i].replace(OLD, NEW)
    text = "\n".join(lines) + ("\n" if text.endswith("\n") else "")
    if "namespace ps2 { extern bool g_retime_active;" not in text:
        marker = '#include "units.hpp"\n\nnamespace gen {\n'
        if marker not in text:
            return False
        text = text.replace(marker, '#include "units.hpp"\n\n' + DECL, 1)
        marker = "using namespace ps2;\n"
        text = text.replace(marker, marker + HELPER, 1)
    path.write_text(text)
    return True


VEL_OLD = """    ld128((c.r[16].w[0] + 16u) & ~15u, c.vu0.vf[4]);
    ld128((c.r[16].w[0] + 144u) & ~15u, c.vu0.vf[5]);
    vu::add(c.vu0, 15u, 6u, 4u, 5u);
    st128((c.r[16].w[0] + 16u) & ~15u, c.vu0.vf[6]);"""
VEL_NEW = """    ld128((c.r[16].w[0] + 16u) & ~15u, c.vu0.vf[4]);
    ld128((c.r[16].w[0] + 144u) & ~15u, c.vu0.vf[5]);
    // 60 fps retime: logic runs twice per field, so integrate half of the
    // per-update velocity. The world then moves at the original 30 fps speed,
    // smoothly (a half step every update) instead of doubling.
    if (ps2::g_retime_active) { c.vu0.vf[5].f[0] *= 0.5f; c.vu0.vf[5].f[1] *= 0.5f; c.vu0.vf[5].f[2] *= 0.5f; }
    vu::add(c.vu0, 15u, 6u, 4u, 5u);
    st128((c.r[16].w[0] + 16u) & ~15u, c.vu0.vf[6]);"""


def patch_velocity(generated):
    """Halve the movement integration at the common position update."""
    changed = []
    for path in sorted(generated.glob("*.cpp")):
        text = path.read_text(errors="ignore")
        if VEL_NEW in text or VEL_OLD not in text:
            continue
        if "namespace ps2 { extern bool g_retime_active;" not in text:
            marker = '#include "units.hpp"\n\nnamespace gen {'
            if marker not in text:
                continue
            text = text.replace(marker, '#include "units.hpp"\n' + DECL.split("\n\nnamespace gen {")[0] + "\n\nnamespace gen {", 1)
        text = text.replace(VEL_OLD, VEL_NEW, 1)
        path.write_text(text)
        changed.append(path.name)
    return changed


# Only the common transform-node handler (entry 214). The other handlers
# (195/279, unit_0029 558) cover camera/zoom/effect timelines which are already
# correct; halving them made the camera and L2 zoom deviate from the base.
NODE_TIME_LABELS = {
    # Disabled: pulsing/halving the fixed-step node clock makes the animation
    # state machine cut and restart clips. A faithful 60 fps animation needs a
    # dedicated keyframe/state-machine port, not a timeline hook.
}
NODE_GATE = "    if (ps2::g_retime_active && (ps2::frame_count() & 1ull)) c.r[6].w[0] = 0;  // 60 fps retime: pulse node time (full steps)\n"


def patch_node_times(generated):
    """Halve the per-update delta of scene-graph node timelines.

    unit_002A/unit_0029 advance node times by the delta in r6 (normally 0x100
    per update). Halving it keeps the original 30 Hz wall speed while the logic
    runs at 60 Hz, with smooth half steps. This is what fixes walk/run and
    cutscene animation speed.
    """
    changed = []
    for name, labels in NODE_TIME_LABELS.items():
        path = generated / name
        if not path.exists():
            continue
        text = path.read_text(errors="ignore")
        hits = 0
        for label in labels:
            needle = label + ":\n"
            if needle not in text:
                continue
            if NODE_GATE in text.split(needle, 1)[1][:200]:
                continue
            text = text.replace(needle, needle + NODE_GATE, 1)
            hits += 1
        if not hits:
            continue
        if "namespace ps2 { extern bool g_retime_active;" not in text:
            if '#include "units.hpp"\n' not in text:
                continue
            text = text.replace('#include "units.hpp"\n',
                                '#include "units.hpp"\nnamespace ps2 { extern bool g_retime_active; std::uint64_t frame_count(); }\n', 1)
        path.write_text(text)
        changed.append(name)
    return changed


def patch_anim_step(GENERATED):
    """Retime the character animation step (unit_002F entry 616).

    Default: halve the phase step (`PS2_ANIM_HALFSTEP`), so the engine samples
    its own keyframe interpolation at the field rate - 60 real poses per second,
    same wall-clock speed. Alternative: gate the whole step to the content rate
    (`PS2_ANIM_GATE=1`), which repeats the pose on the second field.

    Both are restricted by caller: the same entry is also reached from the
    interface, effect and scene systems, and touching those made the HUD/map
    disappear. `ps2::anim_halfstep_here` / `anim_gate_here` only return true for
    the character update (unit_00F8)."""
    path = GENERATED / "unit_002F.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "ps2::anim_halfstep_here" in text:
        return "already"
    old = "    case 616u: goto L_001BF9A0;"
    if old not in text:
        return None
    new = (
        "    case 616u:\n"
        "        // Retime: run the whole character animation step (phase advance,\n"
        "        // frame delta, blend and pose write) once per content tick.\n"
        "        // Restricted to the character caller inside anim_gate_here().\n"
        "        // PS2_ANIM_HALFSTEP=1: instead of gating, halve the phase step so the\n"
        "        // engine samples its keyframe interpolation at the field rate.\n"
        "        // note_scene_delta records the original step (0x100 gameplay, 0x133/0x170\n"
        "        // cutscene) so the retime can back off to 30 Hz in scenes.\n"
        "        ps2::note_scene_delta(c.r[5].w[0]);\n"
        "        if (ps2::anim_halfstep_here(c.r[31].w[0], c.r[4].w[0])) { set32(c.r[5], c.r[5].w[0] >> 1); }\n"
        "        else if (ps2::anim_gate_here(c.r[31].w[0], c.r[4].w[0])) { c.pc = c.r[31].w[0]; return; }\n"
        "        goto L_001BF9A0;"
    )
    if '#include "units.hpp"\n' in text:
        text = text.replace(
            '#include "units.hpp"\n',
            '#include "units.hpp"\n'
            'namespace ps2 { bool anim_gate_here(std::uint32_t ra, std::uint32_t obj); }\n'
            'namespace ps2 { bool anim_halfstep_here(std::uint32_t ra, std::uint32_t obj); }\n'
            'namespace ps2 { void note_scene_delta(std::uint32_t delta); }\n',
            1)
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


def patch_node_halfstep(GENERATED):
    """Halve the scene-graph timeline delta in cutscenes.

    unit_002A entry 214 accumulates `r6` into the node time. The retime runs the
    logic twice per field, so cutscene timelines that use a non-0x100 delta
    (0x133/0x170) play at 2x. `ps2::anim_node_halfstep_here` halves only that
    path; gameplay uses 0x100 and is already handled by the character halfstep.
    """
    path = GENERATED / "unit_002A.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "ps2::anim_node_halfstep_here" in text:
        return "already"
    old = "    case 214u: goto L_001A9720;"
    if old not in text:
        return None
    new = (
        "    case 214u:\n"
        "        if (ps2::anim_node_halfstep_here(c.r[31].w[0], c.r[6].w[0])) { set32(c.r[6], c.r[6].w[0] >> 1); }\n"
        "        goto L_001A9720;"
    )
    if '#include "units.hpp"\n' in text:
        text = text.replace(
            '#include "units.hpp"\n',
            '#include "units.hpp"\n'
            'namespace ps2 { bool anim_node_halfstep_here(std::uint32_t ra, std::uint32_t delta); }\n',
            1)
    path.write_text(text)
    return path.name


def patch_scene_anim_timing(GENERATED):
    """Scale PAL 25 Hz-compensated scene animation steps under NTSC logic.

    The title intro and other MAX/animation scene nodes store a per-tick step
    of 0x133/0x170 so their clips keep the authored 30 fps wall speed while
    the PAL engine ticks at 25 Hz.  Under PC --ntsc the logic ticks at 30 Hz,
    so those steps run 20% fast and drift ahead of the real-time audio stream.
    Scale the compensated range by 25/30 in ps2::scene_anim_step(), keeping
    the original delta in note_scene_delta() for scene/retime detection.
    """
    path = GENERATED / "unit_002F.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "ps2::scene_anim_step" in text:
        return "already"
    needle = "        ps2::note_scene_delta(c.r[5].w[0]);\n"
    if needle not in text:
        return None
    line = "        set32(c.r[5], ps2::scene_anim_step(c.r[4].w[0], c.r[5].w[0]));\n"
    text = text.replace(needle, needle + line, 1)
    decl = "namespace ps2 { std::uint32_t scene_anim_step(std::uint32_t obj, std::uint32_t step); }\n"
    if decl not in text:
        if '#include "units.hpp"\n' not in text:
            return None
        text = text.replace('#include "units.hpp"\n', '#include "units.hpp"\n' + decl, 1)
    path.write_text(text)
    return path.name


def patch_actor_anim_timing(GENERATED):
    """Scale the PAL actor animation frame accumulator (unit_002E entry 218).

    The PC build uses 30 fps CCS streams ported from the NTSC-J ISO, matching
    the native 30 Hz logic rate.  Replace the engine's signed-byte frame
    accumulator at 0x001B8FFC with ps2::anim_step_accum(), which keeps the
    original behaviour at 30 Hz and applies an exact 1/2 step during the 60 Hz
    retime (two logic updates per field).
    """
    path = GENERATED / "unit_002E.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "ps2::anim_step_accum" in text:
        return "already"
    old = (
        "L_001B8FFC:\n"
        "    c.r[4].sd[0] = static_cast<std::int16_t>(ld16((c.r[18].w[0] + 158u)));\n"
        "    c.r[3].sd[0] = static_cast<std::int16_t>(ld16((c.r[18].w[0] + 156u)));\n"
        "    set32(c.r[3], c.r[4].w[0] + c.r[3].w[0]);\n"
        "    st16((c.r[18].w[0] + 158u), static_cast<std::uint16_t>(c.r[3].w[0]));\n"
        "    c.r[3].sd[0] = static_cast<std::int16_t>(ld16((c.r[18].w[0] + 158u)));\n"
        "    set32(c.r[5], static_cast<std::uint32_t>(static_cast<std::int32_t>(c.r[3].w[0]) >> 8));\n"
        "    c.r[3].d[0] = c.r[3].d[0] << 56;\n"
        "    c.r[3].d[0] = static_cast<std::uint64_t>(c.r[3].sd[0] >> 56);\n"
        "    st16((c.r[18].w[0] + 158u), static_cast<std::uint16_t>(c.r[3].w[0]));"
    )
    new = (
        "L_001B8FFC:\n"
        "    set32(c.r[5], ps2::anim_step_accum(c.r[18].w[0], static_cast<std::int32_t>(static_cast<std::int16_t>(ld16((c.r[18].w[0] + 156u))))));"
    )
    if old not in text:
        return None
    decl = "namespace ps2 { std::uint32_t anim_step_accum(std::uint32_t actor, std::int32_t step); }\n"
    if decl not in text:
        if '#include "units.hpp"\n' not in text:
            return None
        text = text.replace('#include "units.hpp"\n', '#include "units.hpp"\n\n' + decl, 1)
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


CUTSCENE_GATES = {
    # ADV 2D sprite layer (background pan / ADV layers): runs once per logic
    # tick, so the retime would play it at 2x. Hold it on the extra tick.
    "_unit_011E.cpp": [
        ("    case 5u: goto L_007E4E90;",
         "    case 5u:\n"
         "        if (ps2::anim_scene_gate()) { c.pc = c.r[31].w[0]; return; }\n"
         "        goto L_007E4E90;"),
        ("    case 11u: goto L_007E4FE0;",
         "    case 11u:\n"
         "        if (ps2::anim_scene_gate()) { c.pc = c.r[31].w[0]; return; }\n"
         "        goto L_007E4FE0;"),
    ],
    # ADV dialogue typewriter: 1 character per logic tick.
    "_unit_00A1.cpp": [
        ("    case 247u: goto L_003863F0;",
         "    case 247u:\n"
         "        if (ps2::anim_scene_gate()) { c.pc = c.r[31].w[0]; return; }\n"
         "        goto L_003863F0;"),
    ],
}


def patch_cutscene_step(generated):
    """Halve the ADV expression step at the source.

    unit_0149 stores the per-tick animation step at *(obj+4)+148. entry 616
    halves it internally for the 3D pose, but the 2D face texture reads the
    stored step and played at 2x. Halve it where it is stored; the cutscene
    callers of entry 616 then skip their own halving (anim_halfstep_here).
    """
    changed = []
    for path in sorted(generated.glob("*_unit_0149.cpp")):
        text = path.read_text(errors="ignore")
        if "anim_scene_step_half" in text:
            continue
        old = (
            "    set32(c.r[2], ld32((c.r[17].w[0] + 4u)));\n"
            "    st16((c.r[2].w[0] + 148u), static_cast<std::uint16_t>(c.r[3].w[0]));"
        )
        if old not in text:
            continue
        new = (
            "    if (ps2::anim_scene_step_half()) set32(c.r[3], c.r[3].w[0] >> 1);\n"
            + old
        )
        text = text.replace(old, new, 1)
        if '#include "units.hpp"' in text and 'namespace ps2 { bool anim_scene_step_half(); }' not in text:
            text = text.replace('#include "units.hpp"',
                                '#include "units.hpp"\nnamespace ps2 { bool anim_scene_step_half(); }', 1)
        path.write_text(text)
        changed.append(path.name)
    return changed


def patch_face_timer(generated):
    """Half-step the ADV face/expression frame (eyes blink + mouth).

    unit_0147 advances a per-tick frame at *(face+12). With the retime it ran
    2x, so the eyes blinked twice as often and the mouth ran ahead. Advance it
    on content ticks only; both eyes and mouth keep the native 30 Hz rate.
    """
    changed = []
    for path in sorted(generated.glob("*_unit_0147.cpp")):
        text = path.read_text(errors="ignore")
        if "anim_scene_gate" in text:
            continue
        old = (
            "    set32(c.r[3], ld32((c.r[16].w[0] + 12u)));\n"
            "    set32(c.r[3], c.r[3].w[0] + 1u);\n"
            "    st32((c.r[16].w[0] + 12u), c.r[3].w[0]);"
        )
        if old not in text:
            continue
        new = (
            "    set32(c.r[3], ld32((c.r[16].w[0] + 12u)));\n"
            "    if (!ps2::anim_scene_gate()) set32(c.r[3], c.r[3].w[0] + 1u);\n"
            "    st32((c.r[16].w[0] + 12u), c.r[3].w[0]);"
        )
        text = text.replace(old, new)
        if '#include "units.hpp"' in text and 'namespace ps2 { bool anim_scene_gate(); }' not in text:
            text = text.replace('#include "units.hpp"',
                                '#include "units.hpp"\nnamespace ps2 { bool anim_scene_gate(); }', 1)
        path.write_text(text)
        changed.append(path.name)
    return changed


def patch_image_timer(generated):
    """Half-step the ADV 2D drawn-image animation timer.

    unit_014B advances a per-tick timer at *(msg+4) and switches the message
    icon (normal/pressed, the X prompt) at thresholds 11/21. At 60 Hz it ran 2x.
    Gate the increment to content ticks so the drawn-image animation (message
    icon and the cutscene face texture) keeps the native 30 Hz rate.
    """
    changed = []
    for path in sorted(generated.glob("*_unit_014B.cpp")):
        text = path.read_text(errors="ignore")
        if "anim_scene_gate" in text:
            continue
        old = (
            "    set32(c.r[2], ld32((c.r[3].w[0] + 4u)));\n"
            "    set32(c.r[2], c.r[2].w[0] + 1u);\n"
            "    st32((c.r[3].w[0] + 4u), c.r[2].w[0]);"
        )
        if old not in text:
            continue
        new = (
            "    set32(c.r[2], ld32((c.r[3].w[0] + 4u)));\n"
            "    if (!ps2::anim_scene_gate()) set32(c.r[2], c.r[2].w[0] + 1u);\n"
            "    st32((c.r[3].w[0] + 4u), c.r[2].w[0]);"
        )
        text = text.replace(old, new, 1)
        if '#include "units.hpp"' in text and 'namespace ps2 { bool anim_scene_gate(); }' not in text:
            text = text.replace('#include "units.hpp"',
                                '#include "units.hpp"\nnamespace ps2 { bool anim_scene_gate(); }', 1)
        path.write_text(text)
        changed.append(path.name)
    return changed


def patch_cutscene_ticks(generated):
    """Keep the cutscene 2D sprite layer and dialogue typewriter at 30 Hz.

    These ADV updates run once per logic tick. The 60 fps retime runs the logic
    twice per field, so without a gate the background pan and the typewriter
    play at 2x while the character pose is already half-stepped. Gate
    anim_scene_gate() holds them on the non-content tick; gameplay (step
    0x100) is untouched.
    """
    changed = []
    for path in sorted(generated.glob("*.cpp")):
        rules = None
        for suffix, r in CUTSCENE_GATES.items():
            if path.name.endswith(suffix):
                rules = r
                break
        if not rules:
            continue
        text = path.read_text(errors="ignore")
        if "anim_scene_gate" in text:
            continue
        hits = 0
        for old, new in rules:
            if old in text:
                text = text.replace(old, new, 1)
                hits += 1
        if not hits:
            continue
        if '#include "units.hpp"' in text and 'namespace ps2 { bool anim_scene_gate(); }' not in text:
            text = text.replace(
                '#include "units.hpp"',
                '#include "units.hpp"\nnamespace ps2 { bool anim_scene_gate(); }',
                1)
        path.write_text(text)
        changed.append(path.name)
    return changed


def patch_menu_timer(generated):
    """Give the title/menu drawn-image cursor a real 60 Hz animation.

    unit_0039 advances an integer timer at obj+0x44 (phases <11/<21, the same
    drawn-image family as unit_014B) and feeds it to continuous formulas: the
    node time and the scale. Gate the integer to content ticks so the cycle
    keeps its native length, and add a +/-0.5 sub-tick phase only to the float
    inputs. The extra retime field then samples *between* ticks with the
    engine's own formula: a genuinely new pose every field at the original
    speed (no repeated 30 Hz frame, no display interpolation).
    """
    changed = []
    # The timer lives in the main unit_0039.cpp (module variants use different
    # registers and are skipped by the pattern below).
    for path in sorted(generated.glob("*unit_0039.cpp")):
        text = path.read_text(errors="ignore")
        if "anim_subtick_phase" in text:
            continue
        dec = (
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    set32(c.r[2], c.r[2].w[0] - 1u);\n"
            "    st16((c.r[17].w[0] + 68u), static_cast<std::uint16_t>(c.r[2].w[0]));"
        )
        inc = (
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    set32(c.r[2], c.r[2].w[0] + 1u);\n"
            "    st16((c.r[17].w[0] + 68u), static_cast<std::uint16_t>(c.r[2].w[0]));"
        )
        conv = (
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    c.f[0] = c.r[2].w[0];\n"
            "    c.f[2] = fp::cvt_s_w(c.f[0]);"
        )
        if dec not in text or inc not in text or conv not in text:
            continue
        text = text.replace(dec,
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    if (ps2::anim_2d_advance_here(c.r[17].w[0])) set32(c.r[2], c.r[2].w[0] - 1u);\n"
            "    st16((c.r[17].w[0] + 68u), static_cast<std::uint16_t>(c.r[2].w[0]));", 1)
        text = text.replace(inc,
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    if (ps2::anim_2d_advance_here(c.r[17].w[0])) set32(c.r[2], c.r[2].w[0] + 1u);\n"
            "    st16((c.r[17].w[0] + 68u), static_cast<std::uint16_t>(c.r[2].w[0]));", 1)
        text = text.replace(conv,
            "    c.r[2].sd[0] = static_cast<std::int16_t>(ld16((c.r[17].w[0] + 68u)));\n"
            "    c.f[0] = c.r[2].w[0];\n"
            "    c.f[2] = fp::add(fp::cvt_s_w(c.f[0]), ps2::anim_subtick_phase(static_cast<std::uint32_t>(ld8((c.r[17].w[0] + 70u)))));")
        decl = "namespace ps2 { bool anim_2d_advance_here(std::uint32_t obj); float anim_subtick_phase(std::uint32_t dir); }"
        if '#include "units.hpp"' in text and decl not in text:
            text = text.replace('#include "units.hpp"', '#include "units.hpp"\n' + decl, 1)
        path.write_text(text)
        changed.append(path.name)
    return changed



def patch_menu_ticker(GENERATED):
    """Hold the Mode Select / menu tick clock on the extra retime tick.

    unit_00A3 entry L_0038D790 increments a 16-bit tick at the element clock
    (0x00C92210) once per logic update and derives discrete procedure values
    from it (scale wobble and range steps). With the 60 fps retime the clock
    advanced twice per field, so the menu ticker and the procedural wobble ran
    at 2x. Skipping the increment on the non-content tick keeps the native
    wall-clock rate; the scene and the rest of the UI stay at 60 fps.
    """
    path = GENERATED / "unit_00A3.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "ps2::anim_extra_tick" in text:
        return "already"
    old = (
        "L_0038D790:\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x42DC0000u);\n"
        "    st32((c.r[4].w[0]), c.r[3].w[0]);\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x42100000u);\n"
        "    st32((c.r[4].w[0] + 4u), c.r[3].w[0]);\n"
        "    c.r[3].sd[0] = static_cast<std::int16_t>(ld16((c.r[5].w[0])));\n"
        "    set32(c.r[3], c.r[3].w[0] + 1u);\n"
        "    st16((c.r[5].w[0]), static_cast<std::uint16_t>(c.r[3].w[0]));\n"
        "    c.r[6].sd[0] = static_cast<std::int16_t>(ld16((c.r[5].w[0])));"
    )
    if old not in text:
        return None
    new = (
        "L_0038D790:\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x42DC0000u);\n"
        "    st32((c.r[4].w[0]), c.r[3].w[0]);\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x42100000u);\n"
        "    st32((c.r[4].w[0] + 4u), c.r[3].w[0]);\n"
        "    if (!ps2::anim_extra_tick()) {\n"
        "        c.r[3].sd[0] = static_cast<std::int16_t>(ld16((c.r[5].w[0])));\n"
        "        set32(c.r[3], c.r[3].w[0] + 1u);\n"
        "        st16((c.r[5].w[0]), static_cast<std::uint16_t>(c.r[3].w[0]));\n"
        "    }\n"
        "    c.r[6].sd[0] = static_cast<std::int16_t>(ld16((c.r[5].w[0])));"
    )
    if '#include "units.hpp"\n' in text:
        text = text.replace(
            '#include "units.hpp"\n',
            '#include "units.hpp"\n\nnamespace ps2 { bool anim_extra_tick(); }\n',
            1,
        )
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name



def patch_text_scroll(GENERATED):
    """Scale the 2D text ticker phase by the retime speed.

    unit_00A3 entry 304 updates the scrolling text phase:
        phase += speed          (controller+48 += controller+52)
    once per logic update. The 60 fps retime doubles the updates, so the
    ticker text rolled at 2x. Scaling the *local* increment (not the stored
    speed) keeps the native wall-clock rate and still produces one distinct
    position per field (continuous, no repetition/interpolation).
    """
    path = GENERATED / "unit_00A3.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "g_time_scale" in text:
        return "already"
    old = (
        "    c.f[1] = ld32((c.r[16].w[0] + 52u));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 48u));\n"
        "    c.f[0] = fp::add(c.f[0], c.f[1]);\n"
        "    st32((c.r[16].w[0] + 48u), c.f[0]);"
    )
    if old not in text:
        return None
    new = (
        "    c.f[1] = ld32((c.r[16].w[0] + 52u));\n"
        "    c.f[1] = fp::mul(c.f[1], std::bit_cast<std::uint32_t>(g_time_scale));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 48u));\n"
        "    c.f[0] = fp::add(c.f[0], c.f[1]);\n"
        "    st32((c.r[16].w[0] + 48u), c.f[0]);"
    )
    if "namespace gen {" in text:
        text = text.replace(
            "namespace gen {", "namespace gen {\n\nextern float g_time_scale;", 1
        )
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name



def patch_scene_rotation(GENERATED):
    """Scale the scene-node rotation speed by the retime rate.

    unit_00AA L_003AA6E8 updates rotation nodes (the sky/cloud dome among
    them) once per logic update:

        angle += speed        (node+72 += node+80, wrapped to [-pi, pi])

    The 60 fps retime runs the logic twice per field, so the dome rotated at
    2x. Scaling the *local* increment by g_time_scale (0.5 on the retime,
    1.0 native/NTSC) keeps the native wall-clock speed while still producing
    a distinct angle every field - continuous 60 fps, no frame repetition
    and no interpolation of the stored state.
    """
    path = GENERATED / "unit_00AA.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "g_time_scale" in text:
        return "already"
    old = (
        "    c.f[1] = ld32((c.r[16].w[0] + 72u));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 80u));\n"
        "    c.f[1] = fp::add(c.f[1], c.f[0]);"
    )
    new = (
        "    c.f[1] = ld32((c.r[16].w[0] + 72u));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 80u));\n"
        "    c.f[0] = fp::mul(c.f[0], std::bit_cast<std::uint32_t>(g_time_scale));\n"
        "    c.f[1] = fp::add(c.f[1], c.f[0]);"
    )
    if old not in text:
        return None
    if "namespace gen {" in text:
        text = text.replace(
            "namespace gen {", "namespace gen {\n\nextern float g_time_scale;", 1
        )
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


def patch_scene_wave(GENERATED):
    """Scale sine-wave scene nodes (noren/cloth/foliage) by the retime rate.

    unit_00AA L_003ABA48 advances a degree phase and derives the displacement
    with a sine:

        phase(deg) += node+164 * [node+4]+8
        if (phase > 360) phase -= 360
        out = node+168 * sin(phase * pi/180)

    once per logic update. The 60 fps retime runs the logic twice per field, so
    the noren banners (five panels: 0xC5E110/0xC5E3A0/0xC5E630/0xC5E8C0/
    0xC5EB50) waved at 2x. Scaling the *local* increment by g_time_scale keeps
    the native wall-clock speed while still producing a new phase every field
    (continuous 60 fps, no repetition/interpolation).
    """
    path = GENERATED / "unit_00AA.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    marker = "c.f[3] = fp::mul(c.f[3], std::bit_cast<std::uint32_t>(g_time_scale));"
    if marker in text:
        return "already"
    old = (
        "    c.f[0] = 0u;\n"
        "    c.facc = fp::add(c.f[0], c.f[1]);\n"
        "    c.f[1] = fp::add(c.facc, fp::mul(c.f[2], c.f[3]));\n"
        "    st32((c.r[16].w[0] + 160u), c.f[1]);"
    )
    new = (
        "    c.f[0] = 0u;\n"
        "    c.facc = fp::add(c.f[0], c.f[1]);\n"
        "    c.f[3] = fp::mul(c.f[3], std::bit_cast<std::uint32_t>(g_time_scale));\n"
        "    c.f[1] = fp::add(c.facc, fp::mul(c.f[2], c.f[3]));\n"
        "    st32((c.r[16].w[0] + 160u), c.f[1]);"
    )
    if old not in text:
        return None
    if "namespace gen {" in text and "extern float g_time_scale;" not in text:
        text = text.replace(
            "namespace gen {", "namespace gen {\n\nextern float g_time_scale;", 1
        )
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


def patch_scene_swing(GENERATED):
    """Scale the pendulum/wind oscillator (lanterns/signs) by the retime rate.

    unit_00AD L_003B419C advances a radian phase and derives a swing with a
    sine:

        angle += speed          (node+144 += node+148, wrap to [-pi, pi])
        out = amplitude * sin(angle)   (node+132 = node+152 * sin)

    once per logic update. The 60 fps retime doubles the updates, so hanging
    lanterns (the green one and the two red ones above it in bandeiras.ps2)
    and similar swinging props played at 2x. Scaling the local increment by
    g_time_scale keeps the native wall-clock rate while still evaluating a new
    angle every field (continuous 60 fps, no repetition/interpolation).
    """
    path = GENERATED / "unit_00AD.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    marker = "c.f[0] = fp::mul(c.f[0], std::bit_cast<std::uint32_t>(g_time_scale));\n    c.f[12] = fp::add(c.f[1], c.f[0]);"
    if marker in text:
        return "already"
    old = (
        "    c.f[1] = ld32((c.r[16].w[0] + 144u));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 148u));\n"
        "    c.f[12] = fp::add(c.f[1], c.f[0]);"
    )
    new = (
        "    c.f[1] = ld32((c.r[16].w[0] + 144u));\n"
        "    c.f[0] = ld32((c.r[16].w[0] + 148u));\n"
        "    c.f[0] = fp::mul(c.f[0], std::bit_cast<std::uint32_t>(g_time_scale));\n"
        "    c.f[12] = fp::add(c.f[1], c.f[0]);"
    )
    if old not in text:
        return None
    if "namespace gen {" in text and "extern float g_time_scale;" not in text:
        text = text.replace(
            "namespace gen {", "namespace gen {\n\nextern float g_time_scale;", 1
        )
    text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


def patch_menu_subtick(GENERATED):
    """Evaluate the menu logo animation half a tick ahead on the extra tick.

    unit_00A3 L_0038D790 drives the "Elegir modo" deformation with a 16-bit
    tick clock. Segments 0..9 and 10..14 are *linear* in the tick (scale =
    1 - 0.05*t, 1 + 0.03*t, ...), so evaluating the same formulas at t + 0.5
    on the extra retime tick yields an exact intermediate state: the logo
    updates at 60 distinct states/s while keeping the authored 30 Hz timing.
    The 15..19 parity segment (0.95/1.05 flicker) uses the midpoint 1.0 on
    the extra tick. patch_menu_ticker() still holds the tick itself.
    """
    path = GENERATED / "unit_00A3.cpp"
    if not path.exists():
        return None
    text = path.read_text()
    if "anim_subtick_bits" in text:
        return "already"
    if "namespace ps2 { bool anim_extra_tick(); }" in text:
        text = text.replace(
            "namespace ps2 { bool anim_extra_tick(); }",
            "namespace ps2 { bool anim_extra_tick(); std::uint32_t anim_subtick_bits(); }",
            1,
        )
    old1 = (
        "    c.f[0] = c.r[6].w[0];\n"
        "    c.f[3] = fp::cvt_s_w(c.f[0]);\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x3F800000u);"
    )
    new1 = (
        "    c.f[0] = c.r[6].w[0];\n"
        "    c.f[3] = fp::cvt_s_w(c.f[0]);\n"
        "    c.f[3] = fp::add(c.f[3], ps2::anim_subtick_bits());\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x3F800000u);"
    )
    if old1 not in text:
        return None
    text = text.replace(old1, new1, 1)
    old2 = (
        "    c.f[0] = c.r[5].w[0];\n"
        "    c.f[3] = fp::cvt_s_w(c.f[0]);\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x3F000000u);"
    )
    new2 = (
        "    c.f[0] = c.r[5].w[0];\n"
        "    c.f[3] = fp::cvt_s_w(c.f[0]);\n"
        "    c.f[3] = fp::add(c.f[3], ps2::anim_subtick_bits());\n"
        "    c.r[3].sd[0] = static_cast<std::int32_t>(0x3F000000u);"
    )
    if old2 not in text:
        return None
    text = text.replace(old2, new2, 1)
    for lit in ("26214ull", "13107ull"):
        old = (
            "    c.r[3].d[0] = c.r[3].d[0] | %s;\n"
            "    c.f[0] = c.r[3].w[0];\n"
            "    c.budget -= 8;\n"
            "    { const bool t = 0ull == 0ull;  if (t) { goto L_0038D854; } }" % lit
        )
        new = (
            "    c.r[3].d[0] = c.r[3].d[0] | %s;\n"
            "    c.f[0] = c.r[3].w[0];\n"
            "    c.budget -= 8;\n"
            "    if (ps2::anim_extra_tick()) { c.f[4] = 0x3F800000u; c.f[0] = 0x3F800000u; }\n"
            "    { const bool t = 0ull == 0ull;  if (t) { goto L_0038D854; } }" % lit
        )
        if old not in text:
            return None
        text = text.replace(old, new, 1)
    path.write_text(text)
    return path.name


def main():
    patched = []
    for path in sorted(GENERATED.glob("*.cpp")):
        if patch(path):
            patched.append(path.name)
    velocity = patch_velocity(GENERATED)
    node_times = patch_node_times(GENERATED)
    anim_step = patch_anim_step(GENERATED)
    node_scene_anim = patch_scene_anim_timing(GENERATED)
    actor_anim = patch_actor_anim_timing(GENERATED)
    node_halfstep = patch_node_halfstep(GENERATED)
    cutscene_ticks = patch_cutscene_ticks(GENERATED)
    image_timer = patch_image_timer(GENERATED)
    face_timer = patch_face_timer(GENERATED)
    menu_timer = patch_menu_timer(GENERATED)
    menu_ticker = patch_menu_ticker(GENERATED)
    text_scroll = patch_text_scroll(GENERATED)
    menu_subtick = patch_menu_subtick(GENERATED)
    scene_rotation = patch_scene_rotation(GENERATED)
    scene_wave = patch_scene_wave(GENERATED)
    scene_swing = patch_scene_swing(GENERATED)
    if patched:
        print(f"[retime] pulsed animation clocks in {len(patched)} generated file(s)")
        for name in patched:
            print(f"[retime]   {name}")
    else:
        print("[retime] animation clock sites already patched (or not found)")
    if velocity:
        print(f"[retime] halved movement integration in {', '.join(velocity)}")
    if node_times:
        print(f"[retime] halved node timeline deltas in {', '.join(node_times)}")
    if anim_step == "already":
        print("[retime] animation step already gated to the content rate")
    elif anim_step:
        print(f"[retime] gated the animation step to the content rate in {anim_step}")
    if actor_anim == "already":
        print("[retime] PAL actor animation timing already scaled")
    elif actor_anim:
        print(f"[retime] scaled the PAL actor animation accumulator in {actor_anim}")
    if node_scene_anim == "already":
        print("[retime] PAL scene animation step already scaled")
    elif node_scene_anim:
        print(f"[retime] scaled the PAL scene animation step in {node_scene_anim}")
    if face_timer:
        print(f"[retime] gated the face/expression timer (eyes+mouth) in {', '.join(face_timer)}")
    if image_timer:
        print(f"[retime] gated the 2D drawn-image timer in {', '.join(image_timer)}")
    if menu_timer:
        print(f"[retime] 60 Hz menu/title timer (gate + sub-tick phase) in {', '.join(menu_timer)}")
    if menu_ticker == "already":
        print("[retime] menu tick clock already gated to the content rate")
    elif menu_ticker:
        print(f"[retime] gated the menu tick clock (ticker/wobble) in {menu_ticker}")
    if text_scroll == "already":
        print("[retime] text ticker scroll already scaled to the native rate")
    elif text_scroll:
        print(f"[retime] scaled the 2D text ticker scroll in {text_scroll}")
    if menu_subtick == "already":
        print("[retime] menu logo already evaluated at the sub-tick phase")
    elif menu_subtick:
        print(f"[retime] sub-tick phase for the menu logo in {menu_subtick}")
    if scene_rotation == "already":
        print("[retime] scene rotation nodes already scaled to the native rate")
    elif scene_rotation:
        print(f"[retime] scaled the scene rotation nodes (clouds) in {scene_rotation}")
    if scene_wave == "already":
        print("[retime] sine-wave scene nodes already scaled to the native rate")
    elif scene_wave:
        print(f"[retime] scaled the sine-wave scene nodes (noren/cloth) in {scene_wave}")
    if scene_swing == "already":
        print("[retime] pendulum/wind scene nodes already scaled to the native rate")
    elif scene_swing:
        print(f"[retime] scaled the pendulum/wind scene nodes (lanterns) in {scene_swing}")
    if cutscene_ticks:
        print(f"[retime] gated the cutscene sprite/typewriter ticks in {', '.join(cutscene_ticks)}")
    if node_halfstep == "already":
        print("[retime] cutscene node timeline already halfstepped")
    elif node_halfstep:
        print(f"[retime] halfstepped the cutscene node timeline in {node_halfstep}")


if __name__ == "__main__":
    main()
