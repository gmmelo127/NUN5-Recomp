#pragma once

#include <cstdint>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::vif {

void state(ps2::state::Stream &s);

void reset();
void reset_vu_side();
void stats();
void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc);
bool stalled(int unit);
std::uint32_t read(int unit, std::uint32_t reg);
void write(int unit, std::uint32_t reg, std::uint32_t value);

// Pose interpolation: record every VU1 UNPACK of the current interval (address,
// size and payload) so the draw list can be replayed with the data blended
// between two ticks. The pose is baked into these uploads by the EE, so
// blending them interpolates both the skeleton and the camera.
struct UnpackBlock {
    std::uint32_t addr = 0;
    std::uint32_t src = 0;   // EE RAM source of the VIF1 transfer (0 = unknown)
    std::uint32_t obj = 0;   // object that built the packet (0 = unknown)
    std::uint32_t words = 0;
    std::uint32_t cmd = 0;
    std::uint8_t vn = 0, vl = 0;      // element layout (vn components, vl size)
    bool usn = false, masked = false; // unpack flags
    std::vector<std::uint32_t> data;
};

void set_source_tag(std::uint32_t tag);

// Recent VU1 UNPACKs (dest/words/source), for correlating a VU1 kick with the
// EE buffers that fed it.
struct VifRec { std::uint32_t dest, words, src, cmd; };
const VifRec *vif_recent(int &n);

// Geometry upload sequence of the current tick (for chunk alignment tests).
struct GeomUploads { std::uint32_t addr, words, vn, vl, first, src; };
void geom_seq_clear();
const std::vector<GeomUploads> &geom_seq();
void unpack_track(bool on);
void unpack_clear();
void unpack_set_geom_halfstep(bool on);
void unpack_set_geom_gate_tick(bool on);
bool unpack_geom_gate_enabled();
const std::vector<UnpackBlock> &unpack_tick();
// While active, each VIF1 UNPACK replaces its source data with the blend of the
// matching block in `cur` and `prev` (extrapolating by `alpha`).
void unpack_substitute(const std::vector<UnpackBlock> *cur,
                       const std::vector<UnpackBlock> *prev, float alpha,
                       const std::vector<int> *match = nullptr);
void unpack_substitute_end();
std::uint64_t unpack_substitute_stats(std::uint64_t *mismatch);

// Classification/analysis of a pair of ticks (what the blend is touching).
struct BlendInfo {
    std::uint64_t total = 0, affine = 0, float_data = 0, other = 0;
    double max_angle_deg = 0.0, max_translation = 0.0;
    int other_samples = 0;
    std::uint32_t other_addr[4] = {};
    std::uint32_t other_words[4] = {};
    std::uint32_t other_data[4][8] = {};
    int fmt_samples = 0;
    std::uint32_t fmt_vn[40] = {}, fmt_vl[40] = {}, fmt_addr[40] = {}, fmt_words[40] = {};
    std::uint32_t fmt_masked[40] = {}, fmt_usn[40] = {};
    int affine_samples = 0;
    std::uint32_t affine_addr[8] = {};
    std::uint32_t affine_words[8] = {};
    int float_samples = 0;
    std::uint32_t float_addr[8] = {};
    std::uint32_t float_words[8] = {};
    std::uint32_t float_src[8] = {};
    std::uint32_t float_v0[8] = {};
};
BlendInfo analyze_unpacks(const std::vector<UnpackBlock> &cur,
                          const std::vector<UnpackBlock> &prev, bool collect_samples);
void print_blend_info(const BlendInfo &info);

// Safety for the extra frame: renormalise blended rotation blocks and drop the
// blend (alpha 0) when a tick's motion is too large / discontinuous.
void unpack_set_safe(bool on);

}
