#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ps2::gs::queue {

enum Type : std::uint32_t { kWrap, kGif, kGifReset, kReset, kVertexReset, kVblank, kPresent, kDownload, kVif1, kVif1Write, kVuReset, kState, kVuFence, kDownloadAsync,
                            // Pose interpolation (PS2_INTERP_SYNC): markers consumed
                            // by the VU thread so the extra draw is queued in the
                            // same batch as the content frame, right after its present.
                            kVuTickStart, kVuExtraDraw,
                            // Restore the display registers after an extra draw so the
                            // replay cannot change which buffer/size is displayed.
                            kRestoreDisplay };

enum class Role { Emulation, Vu, Render };

struct Header {
    std::uint32_t type, bytes, arg0, arg1;
};

class Ring {
public:
    void start(std::size_t capacity);
    bool active() const { return capacity_ != 0; }
    void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);
    bool peek(Header &header, const std::uint8_t *&payload);
    void pop(const Header &header);
    void wait_for_work(int timeout_ms);
    void wake();

private:
    std::unique_ptr<std::uint8_t[]> buffer_;
    std::uint64_t capacity_ = 0;
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    alignas(64) std::atomic<std::uint32_t> posted_{0};
    alignas(64) std::atomic<std::uint32_t> freed_{0};
    alignas(64) std::atomic<std::uint32_t> consumer_waiting_{0};
    alignas(64) std::atomic<std::uint32_t> producer_waiting_{0};
};

Ring &render();
Ring &vu();
// Inline so the per-command VIF/GIF paths do not pay a call + TLS lookup:
// role() is read for every unpack/transfer to tell the emulation thread apart
// from the VU and render threads.
inline Role &role() {
    static thread_local Role value = Role::Emulation;
    return value;
}
Ring &outbox();

bool active();
bool vu_active();
void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);

void wait(std::atomic<std::uint32_t> &value, std::uint32_t seen);

// In-memory capture of the VU ring (frame-replay experiment).
struct CapturedCmd { std::uint32_t type, arg0 = 0, arg1 = 0; std::vector<std::uint8_t> data; };
void capture_begin();
void capture_end();
void capture_clear();
const std::vector<CapturedCmd> &captured();
void capture_take(std::vector<CapturedCmd> &out);

// Pose interpolation: hold the frame presents so an interpolated redraw can be
// queued before them (keeps the displayed sequence monotonic with 1 frame of
// latency instead of shifting the extra draw to the next field).
void present_hold(bool on);
void present_flush();

// Synchronous pose interpolation: the extra draw is queued right after the
// field's present so the VU thread can run it in the same batch.
void interp_sync(bool on);
void interp_arm(bool on);

// Diagnostic: tag the GIF packets posted to the render ring with a phase
// (0 = normal draw, 1 = interpolation replay) so the two streams can be diffed.
void trace_phase(int phase);
void gif_trace(const char *path);
// Total time the emulation thread spent blocked waiting for ring space.
std::uint64_t producer_wait_ns();
void notify(std::atomic<std::uint32_t> &value);

}
