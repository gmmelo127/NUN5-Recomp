#include "queue.hpp"

#include "../debug_path.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <chrono>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#elif defined(__linux__)
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
// windows.h is included below, after all standard headers.
#else
#include <chrono>
#include <thread>
#endif

namespace ps2::gs::queue {

// In-memory capture of the VU ring commands, used by the frame-replay test.
static std::vector<CapturedCmd> g_captured;
static bool g_capture_active = false;

void capture_begin() { g_captured.clear(); g_captured.reserve(32768); g_capture_active = true; }
void capture_end() { g_capture_active = false; }
void capture_clear() { g_captured.clear(); g_captured.shrink_to_fit(); }
const std::vector<CapturedCmd> &captured() { return g_captured; }
void capture_take(std::vector<CapturedCmd> &out) { out.swap(g_captured); g_captured.clear(); }

namespace {

constexpr std::uint64_t align16(std::uint64_t n) { return (n + 15) & ~15ull; }

Ring g_render, g_vu;
static bool g_present_hold = false;
static std::vector<CapturedCmd> g_held_presents;
static bool g_interp_sync = false;
static bool g_interp_armed = false;
static int g_trace_phase = 0;
static std::FILE *g_trace_fp = nullptr;
static std::uint64_t g_trace_seq = 0;

std::atomic<std::uint64_t> g_producer_wait_ns{0};

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
void futex_wait(std::atomic<std::uint32_t> &word, std::uint32_t seen, int timeout_ms) {
    timespec limit{timeout_ms / 1000, static_cast<long>(timeout_ms % 1000) * 1000000L};
    syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&word), FUTEX_WAIT_PRIVATE, seen, timeout_ms < 0 ? nullptr : &limit, nullptr, 0);
}

void futex_wake(std::atomic<std::uint32_t> &word) { syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(&word), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0); }
#elif defined(_WIN32)
// MinGW's kernel32 import library may not expose WaitOnAddress even though
// Windows 8+ has it. Load it at run time; on older systems (or Wine) use a
// condition variable keyed by address instead of a 1 ms poll, which is much
// too slow for the GS queue.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using WaitOnAddressFn = BOOL(WINAPI *)(volatile void *, void *, SIZE_T, DWORD);
using WakeByAddressAllFn = void(WINAPI *)(void *);

struct WaitTable {
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<const void *, std::uint64_t> generation;

    void notify(const void *key) {
        std::lock_guard<std::mutex> lock(mutex);
        ++generation[key];
        cv.notify_all();
    }

    bool wait(std::atomic<std::uint32_t> &word, std::uint32_t seen, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex);
        const void *key = &word;
        const std::uint64_t start = generation[key];
        auto ready = [&] {
            return word.load(std::memory_order_acquire) != seen || generation[key] != start;
        };
        if (timeout_ms < 0) cv.wait(lock, ready);
        else cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
        return word.load(std::memory_order_acquire) != seen;
    }
};

WaitTable &wait_table() {
    static WaitTable table;
    return table;
}

WaitOnAddressFn wait_on_address() {
    static const WaitOnAddressFn fn = [] {
        HMODULE kernel = GetModuleHandleA("kernel32.dll");
        return kernel ? reinterpret_cast<WaitOnAddressFn>(GetProcAddress(kernel, "WaitOnAddress")) : nullptr;
    }();
    return fn;
}

WakeByAddressAllFn wake_by_address_all() {
    static const WakeByAddressAllFn fn = [] {
        HMODULE kernel = GetModuleHandleA("kernel32.dll");
        return kernel ? reinterpret_cast<WakeByAddressAllFn>(GetProcAddress(kernel, "WakeByAddressAll")) : nullptr;
    }();
    return fn;
}

void futex_wait(std::atomic<std::uint32_t> &word, std::uint32_t seen, int timeout_ms) {
    if (const auto fn = wait_on_address()) {
        fn(reinterpret_cast<volatile void *>(&word), &seen, sizeof seen,
           timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
        return;
    }
    wait_table().wait(word, seen, timeout_ms);
}

void futex_wake(std::atomic<std::uint32_t> &word) {
    if (const auto fn = wake_by_address_all()) fn(reinterpret_cast<void *>(&word));
    else wait_table().notify(&word);
}
#endif

}

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_wait_async, (std::atomic<std::uint32_t> *word, std::uint32_t seen, int timeout_ms), {
    const result = Atomics.waitAsync(HEAP32, word >> 2, seen, timeout_ms);
    if (result.async) await result.value;
});
#endif

void wait(std::atomic<std::uint32_t> &value, std::uint32_t seen) {
#ifdef __EMSCRIPTEN__
    emscripten_futex_wait(&value, seen, INFINITY);
#elif defined(__linux__) || defined(_WIN32)
    futex_wait(value, seen, -1);
#else
    value.wait(seen);
#endif
}

void notify(std::atomic<std::uint32_t> &value) {
#ifdef __EMSCRIPTEN__
    emscripten_futex_wake(&value, INT_MAX);
#elif defined(__linux__) || defined(_WIN32)
    futex_wake(value);
#else
    value.notify_all();
#endif
}

std::uint64_t producer_wait_ns() { return g_producer_wait_ns.load(std::memory_order_relaxed); }

void present_hold(bool on) { g_present_hold = on; if (!on) g_held_presents.clear(); }
void trace_phase(int phase) { g_trace_phase = phase; }
void gif_trace(const char *path) {
    if (g_trace_fp) { std::fclose(g_trace_fp); g_trace_fp = nullptr; }
    if (path && *path) {
        g_trace_fp = std::fopen(path, "w");
        if (g_trace_fp) std::fprintf(g_trace_fp, "seq,phase,path,qwc,hash,frame\n");
    }
}
void interp_sync(bool on) { g_interp_sync = on; }
void interp_arm(bool on) { g_interp_armed = on; }
void present_flush() {
    std::vector<CapturedCmd> held;
    held.swap(g_held_presents);
    // The flush itself must bypass the hold, otherwise the present would be
    // re-captured and never reach the render thread (deadlocks the frame pace).
    const bool was = g_present_hold;
    g_present_hold = false;
    for (auto &c : held)
        g_vu.post(static_cast<Type>(c.type), c.arg0, c.arg1, nullptr, 0);
    g_present_hold = was;
}

Ring &render() { return g_render; }
Ring &vu() { return g_vu; }

Ring &outbox() {
    if (role() == Role::Emulation && g_vu.active()) return g_vu;
    return g_render;
}

bool active() { return g_render.active(); }
bool vu_active() { return g_vu.active(); }

void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes) { outbox().post(type, arg0, arg1, data, bytes); }

void Ring::start(std::size_t capacity) {
    buffer_ = std::make_unique<std::uint8_t[]>(capacity);
    capacity_ = capacity;
}

void Ring::post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes) {
    // These are diagnostics and were read with getenv() for every VIF packet;
    // on Android that alone cost several percent of the VU thread (getenv
    // scans the environment with strncmp). Cache them after the host has
    // loaded env.txt.
    static const bool interp_sync_debug = std::getenv("PS2_INTERP_SYNC_DEBUG") != nullptr;
    static const bool capture_debug = std::getenv("PS2_CAPTURE_DEBUG") != nullptr;
    const std::uint64_t need = sizeof(Header) + align16(bytes);
    std::uint64_t head = head_.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t pos = head % capacity_;
        const std::uint64_t pad = pos + need > capacity_ ? capacity_ - pos : 0;
        if (head + pad + need - tail_.load(std::memory_order_acquire) <= capacity_) {
            if (pad) {
                const Header wrap{kWrap, 0, 0, 0};
                std::memcpy(buffer_.get() + pos, &wrap, sizeof wrap);
                head += pad;
            }
            break;
        }
        const std::uint32_t seen = freed_.load(std::memory_order_acquire);
        producer_waiting_.store(1, std::memory_order_seq_cst);
        if (head + pad + need - tail_.load(std::memory_order_acquire) > capacity_) {
            const auto t0 = std::chrono::steady_clock::now();
            wait(freed_, seen);
            g_producer_wait_ns.fetch_add(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
        }
    }
    // Capture support for the "replay the display list with interpolated
    // matrices" path: record the VU ring commands of a frame range so they can
    // be re-posted later with patched payloads.
    if (this == &render() && type == kGif) {
        // PS2_GIF_DUMP=frame,path : full payload of the first packets of a tick,
        // to decode the GS vertex format for the "patch the GIF stream" path.
        static const char *const gd = std::getenv("PS2_GIF_DUMP");
        static const unsigned long long gdf = gd ? std::strtoull(gd, nullptr, 0) : ~0ull;
        static const std::string gdpath_storage = [] () -> std::string {
            const char *c = std::getenv("PS2_GIF_DUMP_PATH");
            return c ? std::string(c) : ps2::debug::path("gif_dump.txt");
        }();
        const char *const gdpath = gdpath_storage.c_str();
        if (gd && ps2::frame_count() == gdf) {
            static int shown = 0;
            if (shown < 400) {
                ++shown;
                if (std::FILE *f = std::fopen(gdpath, shown == 1 ? "w" : "a")) {
                    const auto *p = static_cast<const std::uint8_t *>(data);
                    std::fprintf(f, "PKT path %u qwc %u bytes %u:", arg0, arg1, bytes);
                    for (std::uint32_t i = 0; i < bytes; i += 4) {
                        std::uint32_t w = 0;
                        std::memcpy(&w, p + i, 4);
                        std::fprintf(f, " %08X", w);
                    }
                    std::fputc('\n', f);
                    std::fclose(f);
                }
            }
        }
    }
    if (this == &render() && type == kGif && g_trace_fp) {
        const auto *p = static_cast<const std::uint8_t *>(data);
        std::uint64_t h = 1469598103934665603ull;
        for (std::uint32_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ull; }
        std::fprintf(g_trace_fp, "%llu,%d,%u,%u,%016llx,%llu",
                     (unsigned long long)g_trace_seq++, g_trace_phase, arg0, arg1,
                     (unsigned long long)h, (unsigned long long)ps2::frame_count());
        static const bool raw = std::getenv("PS2_GIF_RAW") != nullptr;
        if (raw) {
            const std::uint32_t words = bytes / 4;
            std::fputc(',', g_trace_fp);
            for (std::uint32_t i = 0; i < 8; ++i) {
                std::uint32_t w = 0;
                if (i < words) std::memcpy(&w, p + i * 4, 4);
                std::fprintf(g_trace_fp, i ? ":%08X" : "%08X", w);
            }
        }
        std::fputc('\n', g_trace_fp);
    }
    if (this == &vu() && type == kPresent && g_interp_sync && g_interp_armed) {
        // Queue the extra draw right after the field's present: the VU thread
        // runs it in this same batch (before the next display field).
        g_interp_armed = false;
        if (interp_sync_debug)
            std::fprintf(stderr, "[sync] present intercepted, queueing extra draw\n");
        post(kPresent, arg0, arg1, data, bytes);
        g_vu.post(kVuExtraDraw, 0, 0, nullptr, 0);
        return;
    }
    if (this == &vu() && g_present_hold && type == kPresent) {
        CapturedCmd c;
        c.type = type; c.arg0 = arg0; c.arg1 = arg1;
        g_held_presents.push_back(std::move(c));
        return;
    }
    if (this == &vu() && capture_debug) {
        static int shown = 0;
        if (shown++ < 12)
            std::fprintf(stderr, "[capdbg] post type %u bytes %u active %d\n", type, bytes, g_capture_active ? 1 : 0);
    }
    if (this == &vu() && g_capture_active) {
        CapturedCmd c;
        c.type = type; c.arg0 = arg0; c.arg1 = arg1;
        if (bytes && data) c.data.assign(static_cast<const std::uint8_t *>(data), static_cast<const std::uint8_t *>(data) + bytes);
        g_captured.push_back(std::move(c));
    }
    if (this == &vu()) {
        static const char *cap = std::getenv("PS2_VIF_CAPTURE");
        static std::uint64_t cap_from = 0, cap_to = 0, cap_total = 0;
        static bool cap_init = false;
        if (cap && !cap_init) {
            cap_init = true;
            std::sscanf(cap, "%llu,%llu", (unsigned long long *)&cap_from, (unsigned long long *)&cap_to);
        }
        if (cap) {
            const std::uint64_t f = ps2::frame_count();
            static std::uint64_t last_mark = ~0ull;
            if (cap && f >= cap_from && f <= cap_to && f != last_mark) {
                last_mark = f;
                const std::string capture_path = ps2::debug::path("vif_capture.bin");
                if (std::FILE *fm = std::fopen(capture_path.c_str(), "ab")) {
                    const std::uint32_t mark[4] = {0xFFFFFFFFu, static_cast<std::uint32_t>(f), 0, 0};
                    std::fwrite(mark, sizeof mark, 1, fm);
                    std::fclose(fm);
                }
            }
            if (f >= cap_from && f <= cap_to) {
                const std::string capture_path = ps2::debug::path("vif_capture.bin");
                if (std::FILE *fp = std::fopen(capture_path.c_str(), "ab")) {
                    const std::uint32_t rec[4] = {type, arg0, arg1, bytes};
                    std::fwrite(rec, sizeof rec, 1, fp);
                    if (bytes && data) std::fwrite(data, 1, bytes, fp);
                    std::fclose(fp);
                    cap_total += bytes;
                    (void)cap_total;
                }
            }
        }
    }
    std::uint8_t *at = buffer_.get() + head % capacity_;
    const Header h{type, bytes, arg0, arg1};
    std::memcpy(at, &h, sizeof h);
    if (bytes) std::memcpy(at + sizeof h, data, bytes);
    head_.store(head + need, std::memory_order_seq_cst);
    // Single producer/consumer ring: the waiting flags are plain atomics and
    // only touch the futex word when the other side is actually sleeping.
    // Atomic exchange/fetch_add outlined to libc helpers on baseline arm64 and
    // was ~7% of the app's cycles during FMV.
    // Plain GIF packets are coalesced: the render thread wakes on its short
    // wait timeout or immediately on kPresent, and drains the accumulated
    // packets in one batch. Waking for every kick cost a futex syscall per
    // GIF packet on the VU thread (most of xgkick time).
    const bool wake_consumer = !(this == &g_render && type == kGif);
    if (wake_consumer && consumer_waiting_.load(std::memory_order_acquire)) {
        posted_.store(posted_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        consumer_waiting_.store(0, std::memory_order_release);
        notify(posted_);
    }
}

bool Ring::peek(Header &header, const std::uint8_t *&payload) {
    std::uint64_t tail = tail_.load(std::memory_order_relaxed);
    const std::uint64_t head = head_.load(std::memory_order_acquire);
    while (tail != head) {
        const std::uint64_t pos = tail % capacity_;
        std::memcpy(&header, buffer_.get() + pos, sizeof header);
        if (header.type != kWrap) {
            payload = buffer_.get() + pos + sizeof header;
            return true;
        }
        tail += capacity_ - pos;
        tail_.store(tail, std::memory_order_release);
    }
    return false;
}

void Ring::pop(const Header &header) {
    tail_.store(tail_.load(std::memory_order_relaxed) + sizeof(Header) + align16(header.bytes), std::memory_order_seq_cst);
    if (producer_waiting_.load(std::memory_order_acquire)) {
        freed_.store(freed_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        producer_waiting_.store(0, std::memory_order_release);
        notify(freed_);
    }
}

void Ring::wake() {
    posted_.store(posted_.load(std::memory_order_relaxed) + 1, std::memory_order_seq_cst);
    if (consumer_waiting_.load(std::memory_order_acquire)) {
        consumer_waiting_.store(0, std::memory_order_release);
        notify(posted_);
    }
}

void Ring::wait_for_work(int timeout_ms) {
    const std::uint32_t seen = posted_.load(std::memory_order_acquire);
    consumer_waiting_.store(1, std::memory_order_seq_cst);
    if (head_.load(std::memory_order_acquire) != tail_.load(std::memory_order_acquire)) {
        consumer_waiting_.store(0, std::memory_order_release);
        return;
    }
#ifdef __EMSCRIPTEN__
    if (emscripten_is_main_browser_thread()) ps2_wait_async(&posted_, seen, timeout_ms);
    else emscripten_futex_wait(&posted_, seen, timeout_ms);
#elif defined(__linux__) || defined(_WIN32)
    futex_wait(posted_, seen, timeout_ms);
#else
    (void)seen;
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 1)));
#endif
    consumer_waiting_.store(0, std::memory_order_release);
}

}
