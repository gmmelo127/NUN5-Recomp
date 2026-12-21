#include "gsdx_ipc.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
// Enabled on Android too: the helper is an arm64 executable shipped in the
// APK's native library directory (libgsrunner.so) and spawned by the app.
#define PS2_GS_HAVE_GSXD_IPC 1
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/un.h>
extern char **environ;
#elif defined(_WIN32)
#define PS2_GS_HAVE_GSXD_IPC 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#endif

namespace ps2::gs::gsdx_ipc {

namespace {

std::atomic<bool> g_active{false};
std::atomic<bool> g_tried{false};
std::atomic<bool> g_direct{false};
std::atomic<int> g_screen_w{0}, g_screen_h{0}, g_upscale_pref{0};
void* g_android_window = nullptr;
int g_android_width = 0, g_android_height = 0;
std::mutex g_android_surface_mtx;
using SetSurfaceFn = void (*)(void*, int, int);
using EmbeddedMainFn = int (*)(int, char**);
SetSurfaceFn g_set_surface_fn = nullptr;
std::thread g_embedded_thread;
// Set when a Windows renderer fails the handshake and we fall back to the next
// one (D3D12 -> D3D11 -> Vulkan). Empty when the user/environment chose one.
std::string g_force_renderer;
// Diagnostic: how many pipe commands the EE thread sends per presented frame
// (each one is a syscall; the figure matters on Windows).
std::atomic<std::uint64_t> g_ipc_cmds{0};
std::atomic<std::uint64_t> g_ipc_bytes{0};
std::atomic<std::uint64_t> g_ipc_flushes{0};
// Command headers are accumulated and written in one syscall. A battle sends
// ~200 GIF segments per frame; one WriteFile each was ~20 ms of EE time on
// Windows/Wine, while the Linux write() path hid it.
std::vector<std::uint8_t> g_cmd_buf;
constexpr std::size_t kCmdBufferLimit = 256u << 10;

#ifdef PS2_GS_HAVE_GSXD_IPC

#if defined(_WIN32)
using IpcPipe = HANDLE;
using IpcMap = HANDLE;
using IpcProc = HANDLE;
// INVALID_HANDLE_VALUE is a cast of -1, which is not a constant expression in
// the C++ sense; a const is enough here (internal linkage in this namespace).
const IpcPipe kInvalidPipe = INVALID_HANDLE_VALUE;
const IpcMap kInvalidMap = INVALID_HANDLE_VALUE;
constexpr IpcProc kInvalidProc = nullptr;
inline bool pipe_ok(IpcPipe h) { return h && h != INVALID_HANDLE_VALUE; }
inline bool map_ok(IpcMap h) { return h && h != INVALID_HANDLE_VALUE; }
inline bool proc_ok(IpcProc p) { return p && p != INVALID_HANDLE_VALUE; }
#else
using IpcPipe = int;
using IpcMap = int;
using IpcProc = pid_t;
constexpr IpcPipe kInvalidPipe = -1;
constexpr IpcMap kInvalidMap = -1;
constexpr IpcProc kInvalidProc = -1;
inline bool pipe_ok(int fd) { return fd >= 0; }
inline bool map_ok(int fd) { return fd >= 0; }
inline bool proc_ok(pid_t p) { return p > 0; }
#endif

IpcPipe g_cmd_fd = kInvalidPipe;    // write end: recomp -> backend stdin
IpcPipe g_frame_fd = kInvalidPipe;  // read end: backend -> recomp frame control pipe
IpcPipe g_ctrl_fd = kInvalidPipe;   // read end: backend -> recomp large control data (VRAM)
IpcProc g_pid = kInvalidProc;
IpcMap g_shm_fd = kInvalidMap;    // shared frame buffers, avoids the pipe copy
std::uint8_t *g_shm = nullptr;
std::size_t g_shm_size = 0;
std::size_t g_shm_capacity = 0;
std::size_t g_slot_size = 0;
std::mutex g_cmd_mtx;
// Consecutive same-path GIF transfers are concatenated: one syscall per DMA
// transfer added milliseconds per frame on a scene with many packets.
std::vector<std::uint8_t> g_batch;
int g_batch_path = -1;
constexpr std::size_t kBatchLimit = 1u << 20;

// Shared-memory GIF ring: the packet payloads are copied once into a memfd
// mapping and the pipe only carries a tiny {path,size,pad} header. This
// replaces the 3.5 MB/frame pipe copy (and its kernel round trip).
struct alignas(64) GifRingHeader {
    std::atomic<std::uint64_t> write{0};
    std::atomic<std::uint64_t> read{0};
    std::uint64_t capacity{0};
    std::uint64_t reserved[5]{};
};
constexpr std::size_t kGifRingPage = 4096;
// This game pushes ~7 MB/frame of GIF data in the village scene, so an 8 MB
// ring left less than one frame of slack and made producer/consumer keep-up
// jitter hit the wrap path constantly. 32 MB gives ~4 frames of headroom; the
// invariant itself is enforced per append in send_gif().
constexpr std::size_t kGifRingBytes = 32u << 20;
IpcMap g_gif_fd = kInvalidMap;
void *g_gif_map = nullptr;
GifRingHeader *g_gif = nullptr;
std::uint8_t *g_gif_data = nullptr;
int g_ring_path = -1;
std::uint64_t g_ring_start = 0;
std::uint64_t g_ring_size = 0;
std::uint64_t g_ring_pad = 0;

// Frame pipeline. The backend downloads a frame while the recomp presents the
// previous one, so the ~6 ms GPU readback overlaps the next frame's emulation.
// A presented frame is therefore one vblank old, which is invisible at 60 Hz.
std::thread g_pump;
std::mutex g_pub_mtx;
std::condition_variable g_pub_cv;
std::vector<std::uint32_t> g_pub; // newest downloaded frame
std::uint32_t g_pub_w = 0, g_pub_h = 0;
std::uint64_t g_recv_seq = 0;  // responses received
std::uint64_t g_pub_seq = 0;   // sequence stored in g_pub
std::uint64_t g_pub_pixels_seq = 0;   // sequence of the pixels in g_pub
std::uint64_t g_taken_seq = 0;        // last sequence handed to a caller
std::uint64_t g_taken_pixels_seq = 0; // pixel sequence already uploaded
std::uint32_t g_taken_w = 0, g_taken_h = 0;
std::uint64_t g_req_seq = 0;   // requests sent
std::uint64_t g_pressure_requests = 0;
std::uint64_t g_pressure_skipped = 0;
std::uint32_t g_next_slot = 0;
int g_upscale = 0;
int g_filter = -1, g_aniso = -1;

constexpr std::uint32_t kCmdGif = 1;
constexpr std::uint32_t kCmdVsync = 2;
constexpr std::uint32_t kCmdFrame = 3;
constexpr std::uint32_t kCmdPriv = 4;
constexpr std::uint32_t kCmdReset = 5;
constexpr std::uint32_t kCmdSoftReset = 6;
constexpr std::uint32_t kCmdVramUpload = 7;
constexpr std::uint32_t kCmdVramDownload = 8;
constexpr std::uint32_t kCmdUpscale = 9;
constexpr std::uint32_t kCmdFilter = 10;
constexpr std::uint32_t kCmdImage = 11;
constexpr std::uint32_t kCmdSuppress = 12;
constexpr std::uint32_t kCmdFmvEnd = 13;
constexpr std::uint32_t kCmdCacheDump = 15;
constexpr std::uint32_t kCmdClearCurrent = 16;
constexpr std::uint32_t kCmdStateReset = 17;
constexpr std::uint32_t kCmdEnvReset = 18;
constexpr std::uint32_t kCmdVertReset = 19;
constexpr std::uint32_t kCmdEnvDump = 20;
constexpr std::uint32_t kCmdEnvMask = 21;
constexpr std::uint32_t kCmdAspect = 22;
constexpr std::uint32_t kCmdQuit = 0;

bool write_all(IpcPipe fd, const void *data, std::size_t bytes) {
#if defined(_WIN32)
    const auto *p = static_cast<const std::uint8_t *>(data);
    while (bytes) {
        DWORD chunk = static_cast<DWORD>(bytes > (1u << 20) ? (1u << 20) : bytes);
        DWORD n = 0;
        if (!::WriteFile(fd, p, chunk, &n, nullptr) || n == 0) return false;
        p += n;
        bytes -= static_cast<std::size_t>(n);
    }
    return true;
#else
    const auto *p = static_cast<const std::uint8_t *>(data);
    while (bytes) {
        const ssize_t n = ::write(fd, p, bytes);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        bytes -= static_cast<std::size_t>(n);
    }
    return true;
#endif
}

bool read_all(IpcPipe fd, void *data, std::size_t bytes) {
#if defined(_WIN32)
    auto *p = static_cast<std::uint8_t *>(data);
    while (bytes) {
        DWORD chunk = static_cast<DWORD>(bytes > (1u << 20) ? (1u << 20) : bytes);
        DWORD n = 0;
        if (!::ReadFile(fd, p, chunk, &n, nullptr) || n == 0) return false;
        p += n;
        bytes -= static_cast<std::size_t>(n);
    }
    return true;
#else
    auto *p = static_cast<std::uint8_t *>(data);
    while (bytes) {
        const ssize_t n = ::read(fd, p, bytes);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        bytes -= static_cast<std::size_t>(n);
    }
    return true;
#endif
}

#if defined(_WIN32)
// Both ends of an anonymous pipe are inheritable so the child can get them;
// the parent-side ends are made private again right after CreatePipe. Shared
// sections are inheritable as well: the child opens its view with the inherited
// HANDLE value (inheritance preserves the numeric value).
bool make_pipe(IpcPipe &read_end, IpcPipe &write_end) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    return ::CreatePipe(&read_end, &write_end, &sa, 0) != 0;
}

void make_private(IpcPipe h) {
    if (pipe_ok(h)) ::SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
}

IpcMap create_mapping(std::size_t size) {
    HANDLE h = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    static_cast<DWORD>(size >> 32),
                                    static_cast<DWORD>(size & 0xffffffffu), nullptr);
    if (!h) return kInvalidMap;
    ::SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    return h;
}

inline void close_pipe(IpcPipe h) {
    if (pipe_ok(h)) ::CloseHandle(h);
}
inline void close_map(IpcMap h) {
    if (map_ok(h)) ::CloseHandle(h);
}
inline void unmap_mem(void *p, std::size_t) {
    if (p) ::UnmapViewOfFile(p);
}
inline void sleep_ms(int ms) { ::Sleep(static_cast<DWORD>(ms)); }
inline void log_last_error(const char *what) {
    std::fprintf(stderr, "[gsdx] %s failed (%lu)\n", what, static_cast<unsigned long>(::GetLastError()));
}
#else
inline void close_pipe(IpcPipe fd) {
    if (pipe_ok(fd)) ::close(fd);
}
inline void close_map(IpcMap fd) {
    if (map_ok(fd)) ::close(fd);
}
inline void unmap_mem(void *p, std::size_t size) {
    if (p) ::munmap(p, size);
}
inline void sleep_ms(int ms) { ::usleep(static_cast<useconds_t>(ms) * 1000); }
#endif

// Header-only command. Callers that append a payload (send_gif) take the lock
// themselves for the header and the payload together, so one write never
// interleaves with another thread's command.
bool flush_cmds_locked();

bool command_locked(std::uint32_t cmd, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    const std::uint32_t hdr[4] = {cmd, a, b, c};
    g_ipc_cmds.fetch_add(1, std::memory_order_relaxed);
    if (g_cmd_buf.size() + sizeof hdr > kCmdBufferLimit && !flush_cmds_locked()) return false;
    const auto *p = reinterpret_cast<const std::uint8_t *>(hdr);
    g_cmd_buf.insert(g_cmd_buf.end(), p, p + sizeof hdr);
    return true;
}

// One WriteFile for every command buffered in this frame. The caller holds
// g_cmd_mtx, so the ordering with send_vsync/send_frame_request is preserved.
bool flush_cmds_locked() {
    if (g_cmd_buf.empty()) return true;
    const bool ok = write_all(g_cmd_fd, g_cmd_buf.data(), g_cmd_buf.size());
    g_cmd_buf.clear();
    if (ok) g_ipc_flushes.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

void disable(const char *why);

void flush_ring_locked() {
    if (!g_gif || g_ring_size == 0) return;
    const bool ok = command_locked(kCmdGif, static_cast<std::uint32_t>(g_ring_path),
                                   static_cast<std::uint32_t>(g_ring_size), static_cast<std::uint32_t>(g_ring_pad));
    g_ring_size = 0;
    g_ring_path = -1;
    g_ring_pad = 0;
    if (!ok) disable("write gif ring header");
}

void flush_batch_locked() {
    if (g_gif) {
        flush_ring_locked();
        return;
    }
    if (g_batch.empty()) return;
    bool ok = command_locked(kCmdGif, static_cast<std::uint32_t>(g_batch_path),
                             static_cast<std::uint32_t>(g_batch.size()), 0);
    if (ok) ok = flush_cmds_locked();
    if (ok) ok = write_all(g_cmd_fd, g_batch.data(), g_batch.size());
    g_batch.clear();
    g_batch_path = -1;
    if (!ok) disable("write gif batch");
}

void disable(const char *why) {
    if (!g_active.exchange(false)) return;
    {
        // Wake wait_frame()/frame() so a failed handshake does not block the
        // caller (and the D3D12 -> D3D11 -> Vulkan retry can run).
        std::lock_guard lock(g_pub_mtx);
        g_pub_cv.notify_all();
    }
    std::fprintf(stderr, "[gsdx] backend disabled: %s", why);
    if (g_gif) {
        const std::uint64_t w = g_gif->write.load(std::memory_order_relaxed);
        const std::uint64_t r = g_gif->read.load(std::memory_order_relaxed);
        std::fprintf(stderr, " (ring write=%llu read=%llu pending=%llu)",
                     static_cast<unsigned long long>(w), static_cast<unsigned long long>(r),
                     static_cast<unsigned long long>(w - r));
    }
    std::fprintf(stderr, "\n");
}

std::string exe_dir() {
#if defined(_WIN32)
    char buf[4096];
    const DWORD n = ::GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof buf));
    if (n == 0 || n >= sizeof buf) return {};
    std::string path(buf, n);
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string{} : path.substr(0, slash);
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    buf[n] = 0;
    std::string path(buf);
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string{} : path.substr(0, slash);
#endif
}

bool executable(const std::string &path) {
#if defined(_WIN32)
    if (path.empty()) return false;
    const DWORD attrs = ::GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
    return !path.empty() && ::access(path.c_str(), X_OK) == 0;
#endif
}

int create_memfd(const char *name) {
#if defined(__ANDROID__)
    // memfd_create() is only exposed in libc from Android 11 (API 30); the
    // syscall exists on the kernels we target.
    return static_cast<int>(::syscall(__NR_memfd_create, name, static_cast<unsigned>(1 /*MFD_CLOEXEC*/)));
#else
    return static_cast<int>(::memfd_create(name, MFD_CLOEXEC));
#endif
}

bool readable(const std::string &path) {
#if defined(_WIN32)
    return executable(path);
#else
    return !path.empty() && ::access(path.c_str(), R_OK) == 0;
#endif
}

std::string find_backend() {
    if (const char *env = std::getenv("PS2_GS_BACKEND_BIN")) {
        if (executable(env)) return env;
        std::fprintf(stderr, "[gsdx] PS2_GS_BACKEND_BIN=%s is not executable\n", env);
    }
    const std::string dir = exe_dir();
#ifdef __ANDROID__
    if (const char *libdir = std::getenv("PS2_NATIVE_LIB_DIR"); libdir && *libdir) {
        const std::string p = std::string(libdir) + "/libgsrunner.so";
        if (executable(p)) return p;
    }
    if (executable(dir + "/libgsrunner.so")) return dir + "/libgsrunner.so";
    if (const char *files = std::getenv("PS2_APP_FILES_DIR"); files && *files) {
        const std::string p = std::string(files) + "/armsx2/libgsrunner.so";
        if (executable(p)) return p;
    }
#endif
#if defined(_WIN32)
    const std::string candidates[] = {
        dir + "\\pcsx2-gsrunner.exe",
        dir + "\\gsdx\\pcsx2-gsrunner.exe",
        dir + "\\pcsx2-gsrunner",
        dir + "\\gsdx\\pcsx2-gsrunner",
        dir + "\\..\\lib\\pcsx2-gsrunner.exe",
        // Backend shipped in toolchain\gsdx (the installer does not copy
        // build\, so this survives a reinstall).
        dir + "\\..\\..\\toolchain\\gsdx\\pcsx2-gsrunner.exe",
    };
#else
    const std::string candidates[] = {
        dir + "/pcsx2-gsrunner",
        dir + "/gsdx/pcsx2-gsrunner",
        dir + "/../lib/pcsx2-gsrunner",
        dir + "/../../toolchain/gsdx/pcsx2-gsrunner",
    };
#endif
    for (const std::string &c : candidates)
        if (executable(c)) return c;
    return {};
}

bool direct_requested() {
#if defined(__ANDROID__)
    const char *e = std::getenv("PS2_GS_DIRECT");
    return e && *e && std::strcmp(e, "0") != 0;
#else
    return false;
#endif
}

bool service_requested() {
#if defined(__ANDROID__)
    const char *m = std::getenv("PS2_GS_MODE");
    if (m && std::strcmp(m, "service") == 0) return true;
    if (m && std::strcmp(m, "inprocess") == 0) return false;
    const char *s = std::getenv("PS2_GS_SERVICE");
    return s && *s && std::strcmp(s, "0") != 0;
#else
    return false;
#endif
}

std::string service_socket_path() {
    if (const char *e = std::getenv("PS2_GS_SERVICE_SOCK"); e && *e) return e;
    if (const char *internal = std::getenv("PS2_INTERNAL_FILES_DIR"); internal && *internal)
        return std::string(internal) + "/gs_backend.sock";
    if (const char *app = std::getenv("PS2_APP_FILES_DIR"); app && *app)
        return std::string(app) + "/gs_backend.sock";
    return "/data/local/tmp/gs_backend.sock";
}

struct ServiceHeader {
    std::uint32_t magic;
    std::uint32_t argc;
    std::uint32_t env_count;
    std::uint32_t fd_count;
    std::uint32_t payload_bytes;
    std::uint32_t reserved[3];
};

bool send_service_config(const std::string &path, const std::vector<std::string> &args,
                         const std::vector<std::string> &envs, const int fds[5], std::string &why) {
    int sock = -1;
    for (int i = 0; i < 240; ++i) {
        sock = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock < 0) { why = std::strerror(errno); return false; }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof addr.sun_path) {
            why = "socket path too long";
            ::close(sock);
            return false;
        }
        std::strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
        if (::connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0)
            break;
        ::close(sock);
        sock = -1;
        if (i == 0) std::fprintf(stderr, "[gsdx] waiting for Android GSdx service %s...\n", path.c_str());
        ::usleep(25000);
    }
    if (sock < 0) {
        why = "service socket connect failed";
        return false;
    }
    std::vector<std::uint8_t> payload;
    auto append = [&](const std::string &text) {
        const std::uint32_t n = static_cast<std::uint32_t>(text.size());
        const std::size_t at = payload.size();
        payload.resize(at + 4 + n);
        std::memcpy(payload.data() + at, &n, 4);
        if (n) std::memcpy(payload.data() + at + 4, text.data(), n);
    };
    for (const std::string &a : args) append(a);
    for (const std::string &e : envs) append(e);
    ServiceHeader hdr{0x4E554E35u, static_cast<std::uint32_t>(args.size()),
                      static_cast<std::uint32_t>(envs.size()), 5u,
                      static_cast<std::uint32_t>(payload.size()), {0, 0, 0}};
    iovec iov{&hdr, sizeof hdr};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 5)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 5);
    std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * 5);
    if (::sendmsg(sock, &msg, MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof hdr)) {
        why = std::strerror(errno);
        ::close(sock);
        return false;
    }
    std::size_t sent = 0;
    while (sent < payload.size()) {
        const ssize_t n = ::write(sock, payload.data() + sent, payload.size() - sent);
        if (n <= 0) { why = std::strerror(errno); ::close(sock); return false; }
        sent += static_cast<std::size_t>(n);
    }
    ::close(sock);
    return true;
}

std::string find_direct_library() {
    if (const char *env = std::getenv("PS2_GS_DIRECT_LIB")) {
        if (readable(env)) return env;
        std::fprintf(stderr, "[gsdx] PS2_GS_DIRECT_LIB=%s not found\n", env);
    }
#if defined(__ANDROID__)
    if (const char *libdir = std::getenv("PS2_NATIVE_LIB_DIR"); libdir && *libdir) {
        const std::string p = std::string(libdir) + "/libgsrunner_direct.so";
        if (readable(p)) return p;
    }
#endif
    const std::string dir = exe_dir();
    for (const std::string &c : {dir + "/libgsrunner_direct.so", dir + "/gsrunner_direct/libgsrunner_direct.so"})
        if (readable(c)) return c;
    return {};
}

std::string find_seed() {
    if (const char *env = std::getenv("PS2_GS_SEED")) return env;
    const std::string dir = exe_dir();
#if defined(_WIN32)
    const std::string candidates[] = {
        dir + "\\gsdx\\seed.gs",
        dir + "\\..\\..\\toolchain\\gsdx\\seed.gs",
    };
#else
    const std::string candidates[] = {
        dir + "/gsdx/seed.gs",
        dir + "/../../toolchain/gsdx/seed.gs",
    };
#endif
    for (const std::string &c : candidates)
        if (readable(c)) return c;
    return {};
}

int upscale_for(int height) {
    // Diagnostic override for experiments (1-8); not a user setting.
    if (const char *forced = std::getenv("PS2_GS_UPSCALE")) {
        const int v = std::atoi(forced);
        if (v >= 1 && v <= 8) return v;
    }
    // PCSX2 native-scale factors: 2x=720p, 3x=1080p, 4x=1440p, 6x=4K.
    // The Windows runner ships with the D3D12 texture-rect guards
    // (GSTexture12.cpp) that make 4x/6x stable.
    if (height >= 2160) return 6;
    if (height >= 1440) return 4;
    if (height >= 1080) return 3;
    if (height >= 720) return 2;
    return 1;
}

// Reads frame responses from the backend into g_pub. The header is four u32s:
// width, height, shared-buffer slot, changed. When changed == 0 the backend
// reused the previous capture (nothing was fed to the GS), so the pixels are
// not transferred again; the presenter can re-blit the last texture.
void pump_loop() {
    for (;;) {
        std::uint32_t dims[4];
        if (!read_all(g_frame_fd, dims, sizeof dims)) {
#if defined(_WIN32)
            DWORD code = 0;
            if (proc_ok(g_pid) && ::GetExitCodeProcess(g_pid, &code) && code != STILL_ACTIVE)
                std::fprintf(stderr, "[gsdx] backend exited with code %lu\n",
                             static_cast<unsigned long>(code));
#else
            int status = 0;
            pid_t r = 0;
            for (int i = 0; i < 10 && r != g_pid; ++i) {
                r = waitpid(g_pid, &status, WNOHANG);
                if (r != g_pid) usleep(2000);
            }
            if (r == g_pid) {
                if (WIFEXITED(status))
                    std::fprintf(stderr, "[gsdx] backend exited with code %d\n", WEXITSTATUS(status));
                else if (WIFSIGNALED(status))
                    std::fprintf(stderr, "[gsdx] backend killed by signal %d\n", WTERMSIG(status));
            }
#endif
            disable("pump read");
            break;
        }
        const std::uint32_t w = dims[0], h = dims[1];
        const std::uint32_t slot = dims[2] & 1u;
        const bool changed = dims[3] != 0;
        const std::uint64_t pixels = static_cast<std::uint64_t>(w) * h;
        const bool valid = w && h && w <= 8192 && h <= 8192 && pixels <= (64ull << 20);
        std::vector<std::uint32_t> buffer;
        if (changed && valid) {
            buffer.resize(static_cast<std::size_t>(pixels));
            const std::size_t bytes = static_cast<std::size_t>(pixels) * 4;
            if (g_shm && bytes <= g_slot_size) {
                std::memcpy(buffer.data(), g_shm + static_cast<std::size_t>(slot) * g_slot_size, bytes);
            } else if (!read_all(g_frame_fd, buffer.data(), bytes)) {
                disable("pump read pixels");
                break;
            }
        }
        {
            std::lock_guard lock(g_pub_mtx);
            ++g_recv_seq;
            if (changed && valid) {
                g_pub.swap(buffer);
                g_pub_w = w;
                g_pub_h = h;
                g_pub_seq = g_recv_seq;
                g_pub_pixels_seq = g_recv_seq;
            } else if (!changed && !g_pub.empty()) {
                // Same pixels: publish only the new presentation sequence.
                g_pub_w = w;
                g_pub_h = h;
                g_pub_seq = g_recv_seq;
            }
        }
        g_pub_cv.notify_all();
        if (!g_active.load(std::memory_order_acquire)) break;
    }
}

std::uint64_t send_frame_request(std::uint32_t width, std::uint32_t height, bool force) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return 0;
    std::uint64_t seq;
    std::uint32_t slot;
    {
        std::lock_guard lock(g_pub_mtx);
        // Backpressure: at most one capture in flight. Without this, a backend
        // slower than the frame rate accumulates requests (each one blocks its
        // serve loop for the GPU readback) and the presented image falls tens
        // of frames behind, which is very visible during transitions.
        ++g_pressure_requests;
        if (g_req_seq - g_recv_seq >= 1) {
            ++g_pressure_skipped;
            return 0;
        }
        seq = ++g_req_seq;
        slot = g_next_slot;
        g_next_slot ^= 1u;
    }
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    // Bit 1 asks the backend to skip the "unchanged frame" shortcut (used by
    // the headless dump path, which needs the pixels even when the GS is idle).
    if (!command_locked(kCmdFrame, width, height, slot | (force ? 2u : 0u)) || !flush_cmds_locked())
        disable("write frame request");
    return seq;
}

bool wait_frame(std::uint64_t seq, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height,
                bool *changed = nullptr) {
    std::unique_lock lock(g_pub_mtx);
    g_pub_cv.wait(lock, [&] { return g_recv_seq >= seq || !g_active.load(std::memory_order_acquire); });
    if (g_pub_seq > g_taken_seq) {
        g_taken_seq = g_pub_seq;
        g_taken_w = g_pub_w;
        g_taken_h = g_pub_h;
    }
    const bool fresh = g_pub_pixels_seq > g_taken_pixels_seq && !g_pub.empty();
    if (fresh) {
        rgba.swap(g_pub);
        g_taken_pixels_seq = g_pub_pixels_seq;
    }
    if (changed) *changed = fresh;
    if (!g_taken_seq) return false;
    width = g_taken_w;
    height = g_taken_h;
    return true;
}

#endif // PS2_GS_HAVE_GSXD_IPC

} // namespace

bool wanted() {
    // The native desktop build tries the GSdx backend by default; if the
    // binary is not installed start() fails and the software raster stays on.
    // PS2_GS_BACKEND=software (or 0/off) forces the software path.
    static const bool on = [] {
        const char *b = std::getenv("PS2_GS_BACKEND");
        if (!b || !*b) return true;
        return std::strcmp(b, "gsdx") == 0 || std::strcmp(b, "GSdx") == 0 || std::strcmp(b, "1") == 0;
    }();
    return on;
}

bool active() { return g_active.load(std::memory_order_acquire); }

bool direct_present() { return g_direct.load(std::memory_order_acquire); }

void set_android_surface(void* window, int width, int height) {
    std::lock_guard lock(g_android_surface_mtx);
    g_android_window = window;
    if (width > 0) g_android_width = width;
    if (height > 0) g_android_height = height;
    if (width > 0 && height > 0) set_screen_size(width, height);
    if (g_set_surface_fn)
        g_set_surface_fn(window, g_android_width, g_android_height);
}

void set_screen_size(int width, int height) {
    if (width > 0) g_screen_w.store(width, std::memory_order_relaxed);
    if (height > 0) g_screen_h.store(height, std::memory_order_relaxed);
}

int max_upscale_for_screen() {
    const int w = g_screen_w.load(std::memory_order_relaxed);
    const int h = g_screen_h.load(std::memory_order_relaxed);
    if (w < 320 || h < 224) return 0;
    // PCSX2 native-scale classes: 1080p class = 3x. The menu marks presets
    // above this class as "acima da tela" but still allows selecting them.
    const int short_edge = std::min(w, h);
    if (short_edge >= 2160) return 6;
    if (short_edge >= 1440) return 4;
    if (short_edge >= 1080) return 3;
    if (short_edge >= 720) return 2;
    return 1;
}

void set_upscale_preference(int multiplier) {
    g_upscale_pref.store(multiplier > 0 ? multiplier : 0, std::memory_order_relaxed);
}

int upscale_preference() {
    return g_upscale_pref.load(std::memory_order_relaxed);
}

#ifdef PS2_GS_HAVE_GSXD_IPC

bool start(const Config &cfg) {
    if (g_active.load()) return true;
    if (g_tried.exchange(true)) return false;
    if (!wanted()) return false;

    const bool service = service_requested();
    const bool direct = service || direct_requested();
    std::string bin;
    if (service) {
        bin = "gsrunner_service";
    } else if (direct) {
        bin = find_direct_library();
        if (bin.empty()) {
            std::fprintf(stderr, "[gsdx] direct backend library not found (set PS2_GS_DIRECT_LIB); using software GS\n");
            return false;
        }
    } else {
        bin = find_backend();
        if (bin.empty()) {
            std::fprintf(stderr, "[gsdx] backend binary not found (set PS2_GS_BACKEND_BIN); using software GS\n");
            return false;
        }
    }

#if !defined(_WIN32)
    // A dead backend must turn into EPIPE on writes, not kill the recomp with
    // SIGPIPE mid-game.
    ::signal(SIGPIPE, SIG_IGN);
#endif

    const std::string seed = find_seed();
    int upscale = cfg.upscale > 0 ? cfg.upscale : upscale_for(cfg.out_height);
    // Prefer the explicit menu preference, otherwise the screen-class max.
    // Explicit preferences > screen max are allowed (marked in the menu).
    const int max_up = max_upscale_for_screen();
    const int pref = upscale_preference();
    if (pref > 0) upscale = pref;
    else if (max_up > 0) upscale = max_up;
    if (const char *e = std::getenv("PS2_GS_UPSCALE")) {
        const int v = std::atoi(e);
        if (v > 0) upscale = v;
    }
    upscale = std::clamp(upscale, 1, 8);
    g_upscale = upscale;
    // The presentation size requested per frame carries the aspect (the blit
    // stretches the source into that rectangle), so PCSX2 must simply fill the
    // requested window without applying its own aspect on top.
    const char *aspect = "stretch";

    // PS2_GS_RENDERER overrides the GSdx renderer ("vulkan" | "d3d12" |
    // "d3d11" | "software"). On Windows D3D12 is the default (PCSX2's native
    // D3D12 backend uses the AMD/NVIDIA driver directly; the Vulkan/LLPC path
    // can be much slower). If the user did not force an API, start() retries
    // D3D11 and then Vulkan when the device creation fails.
    const char *env_renderer = std::getenv("PS2_GS_RENDERER");
    std::string renderer;
    if (!g_force_renderer.empty())
        renderer = g_force_renderer;
    else if (env_renderer && *env_renderer)
        renderer = env_renderer;
    else
#if defined(_WIN32)
        renderer = "d3d12";
#else
        renderer = "vulkan";
#endif

    // PCSX2's GSRunner accepts "dx11"/"dx12"; the menu/env use "d3d11"/"d3d12".
    // Map before spawning so runners without the alias patch also work.
    std::string backend_renderer = renderer;
    if (backend_renderer == "d3d11") backend_renderer = "dx11";
    else if (backend_renderer == "d3d12") backend_renderer = "dx12";

    std::vector<std::string> args;
    args.push_back(bin);
    args.push_back("-renderer");
    args.push_back(backend_renderer);
    args.push_back("-surfaceless");
    args.push_back("-loop");
    args.push_back("1");
    args.push_back("-serve");
    args.push_back("-upscale");
    args.push_back(std::to_string(upscale));
    args.push_back("-aspect");
    args.push_back(aspect);
    args.push_back("-filter");
    {
        static const char *const filter_env = std::getenv("PS2_GS_FILTER");
        args.push_back(std::to_string(filter_env && *filter_env ? std::atoi(filter_env) : cfg.filter));
    }
    args.push_back("-aniso");
    args.push_back(std::to_string(cfg.aniso));
    // The GS helper runs a synthetic PCSX2 VM only to host GSdx: it must not
    // open its own AAudio/Oboe output. The old GSRunner override named a
    // retired key (OutputModule), so the helper opened a second stream next
    // to the recomp's own low-latency track in the same MMAP port.
    args.push_back("-set");
    args.push_back("SPU2/Output/Backend=Null");
    // This game writes a complete frame to the framebuffer every vblank, so
    // the image is already progressive: GSdx must NOT deinterlace it. Weave
    // mixes lines from the previous field and Blend/Adaptive blur or halve the
    // vertical resolution, which is the "blurry while moving" artifact.
    // Off keeps the raw merged frame (sharp, no comb lines). An explicit
    // PS2_GS_OPTS deinterlace_mode overrides this for experiments.
    args.push_back("-gsopt");
    args.push_back("deinterlace_mode=1");
    // Fragment-shader interlock/feedback-loop shaders fail to build with the
    // system glslang on this setup ("Unable to parse built-ins"), which used
    // to kill the backend on the first scene that needs a TFX barrier shader.
    // The copy/non-barrier path avoids those shaders; PS2_GS_OPTS can override
    // with OverrideTextureBarriers=-1/1 for experiments.
    args.push_back("-gsopt");
    args.push_back("OverrideTextureBarriers=0");
    // PCSX2's GameDB entry for SLES-55605 (Naruto Shippuuden: Ultimate Ninja 5)
    // sets halfPixelOffset=2 (Aligns post effects) and nativeScaling=2 (Fixes
    // post effects). The synthetic GSRunner host does not load the GameDB, so
    // without them the upscaled bloom/post-effect pyramid is sampled with the
    // wrong alignment: the glow composite gets duplicated/displaced and leaves
    // a ghost halo around dialogue characters. Apply the same fixes for 2x-4x
    // on desktop and on the Android ARMSX2 backend; the 6x workaround below
    // keeps its existing upscaled variant. PS2_GS_OPTS is parsed later and can
    // still override these values.
    if (upscale < 6) {
        args.push_back("-gsopt");
        args.push_back("UserHacks=1");
        args.push_back("-gsopt");
        args.push_back("UserHacks_HalfPixelOffset=2");
        args.push_back("-gsopt");
        args.push_back("UserHacks_native_scaling=2");
    }
    // 2160p/6x: PCSX2's upscaled render-target sampling of the large plaza
    // ground target shows a fine horizontal line pattern. Native scaling in
    // the "upscaled" variant removes it without breaking the character
    // outline (the plain variant does). Kept to 6x so 2x-4x are untouched;
    // PS2_GS_OPTS can override.
    if (upscale >= 6) {
        args.push_back("-gsopt");
        args.push_back("UserHacks=1");
        args.push_back("-gsopt");
        args.push_back("UserHacks_native_scaling=3");
    }
    if (const char *opts = std::getenv("PS2_GS_OPTS")) {
        // Extra EmuCore/GS settings, separated by commas or spaces:
        // PS2_GS_OPTS="UserHacks=1,UserHacks_align_sprite_X=1"
        std::string token;
        for (const char *p = opts;; ++p) {
            if (*p == ',' || *p == ';' || *p == ' ' || *p == 0) {
                if (!token.empty()) {
                    // "core.Name=Value" targets EmuCore instead of EmuCore/GS.
                    if (token.rfind("core.", 0) == 0) {
                        args.push_back("-coreopt");
                        args.push_back(token.substr(5));
                    } else {
                        args.push_back("-gsopt");
                        args.push_back(token);
                    }
                    token.clear();
                }
                if (*p == 0) break;
            } else {
                token += *p;
            }
        }
    }
    g_filter = cfg.filter;
    g_aniso = cfg.aniso;
    if (!seed.empty()) {
        args.push_back("--");
        args.push_back(seed);
    }

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (std::string &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

#if defined(_WIN32)
    // Win32: anonymous pipes plus pagefile-backed sections. The child gets the
    // read end of stdin and the inherited section/pipe HANDLEs through the
    // environment (PS2_GS_*_HANDLE). Handle values survive inheritance, so the
    // runner can use them directly with ReadFile/MapViewOfFile.
    IpcPipe in_rd = kInvalidPipe, in_wr = kInvalidPipe;
    IpcPipe frame_rd = kInvalidPipe, frame_wr = kInvalidPipe;
    IpcPipe ctrl_rd = kInvalidPipe, ctrl_wr = kInvalidPipe;
    if (!make_pipe(in_rd, in_wr) || !make_pipe(frame_rd, frame_wr) || !make_pipe(ctrl_rd, ctrl_wr)) {
        log_last_error("CreatePipe");
        close_pipe(in_rd);
        close_pipe(in_wr);
        close_pipe(frame_rd);
        close_pipe(frame_wr);
        close_pipe(ctrl_rd);
        close_pipe(ctrl_wr);
        return false;
    }
    // Only the child-side ends are inherited; the ends the recomp writes to or
    // reads from stay private so a dead backend surfaces as EOF/broken pipe.
    make_private(in_wr);
    make_private(frame_rd);
    make_private(ctrl_rd);

    // Frames travel through two shared mapping slots: an 8 MB pipe copy per
    // present costs several milliseconds at 1080p, and two slots let the
    // backend write the next frame while the recomp still reads the previous.
    g_shm_capacity = 128u << 20;
    g_slot_size = g_shm_capacity / 2;
    g_shm_fd = create_mapping(g_shm_capacity);
    if (map_ok(g_shm_fd)) {
        void *map = ::MapViewOfFile(g_shm_fd, FILE_MAP_ALL_ACCESS, 0, 0, g_shm_capacity);
        if (map) {
            g_shm = static_cast<std::uint8_t *>(map);
            g_shm_size = g_shm_capacity;
        }
    }
    if (!g_shm) {
        close_map(g_shm_fd);
        g_shm_fd = kInvalidMap;
        g_slot_size = 0;
        std::fprintf(stderr, "[gsdx] shared frame buffer unavailable; using the pipe\n");
    }

    // Shared-memory GIF ring: default on for the FMV reassembly (the 917 KB
    // synthetic texture upload would otherwise block on the pipe every video
    // frame). PS2_NO_FMV_REASSEMBLE/COMPOSITE or PS2_GS_GIF_RING=0 can disable.
    const char *ring_env = std::getenv("PS2_GS_GIF_RING");
    const bool use_ring = (ring_env && std::strcmp(ring_env, "0") != 0) ||
                          (!std::getenv("PS2_NO_FMV_REASSEMBLE") && !std::getenv("PS2_NO_FMV_COMPOSITE"));
    if (use_ring) {
        const std::size_t total = kGifRingPage + kGifRingBytes;
        g_gif_fd = create_mapping(total);
        if (map_ok(g_gif_fd)) {
            void *map = ::MapViewOfFile(g_gif_fd, FILE_MAP_ALL_ACCESS, 0, 0, total);
            if (map) {
                g_gif_map = map;
                g_gif = new (map) GifRingHeader();
                g_gif->capacity = kGifRingBytes;
                g_gif_data = static_cast<std::uint8_t *>(map) + kGifRingPage;
            }
        }
        if (!g_gif) {
            close_map(g_gif_fd);
            g_gif_fd = kInvalidMap;
            std::fprintf(stderr, "[gsdx] GIF ring unavailable; using the pipe\n");
        }
    }

    auto handle_str = [](IpcPipe h) {
        return std::to_string(static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(h)));
    };
    std::vector<std::string> env_storage;
    char *env_cur = ::GetEnvironmentStringsA();
    if (env_cur) {
        for (const char *e = env_cur; *e; e += std::strlen(e) + 1) {
            std::string entry(e);
            if (entry.rfind("PS2_GS_FRAME_HANDLE=", 0) == 0 ||
                entry.rfind("PS2_GS_CTRL_HANDLE=", 0) == 0 ||
                entry.rfind("PS2_GS_SHM_HANDLE=", 0) == 0 ||
                entry.rfind("PS2_GS_SHM_SIZE=", 0) == 0 ||
                entry.rfind("PS2_GS_GIF_HANDLE=", 0) == 0 ||
                entry.rfind("PS2_GS_GIF_SIZE=", 0) == 0 ||
                entry.rfind("PS2_GS_FRAME_FD=", 0) == 0 ||
                entry.rfind("PS2_GS_CTRL_FD=", 0) == 0 ||
                entry.rfind("PS2_GS_SHM_FD=", 0) == 0 ||
                entry.rfind("PS2_GS_GIF_FD=", 0) == 0)
                continue;
            env_storage.emplace_back(std::move(entry));
        }
        ::FreeEnvironmentStringsA(env_cur);
    }
    env_storage.push_back("PS2_GS_FRAME_HANDLE=" + handle_str(frame_wr));
    env_storage.push_back("PS2_GS_CTRL_HANDLE=" + handle_str(ctrl_wr));
    if (g_shm) {
        env_storage.push_back("PS2_GS_SHM_HANDLE=" + handle_str(g_shm_fd));
        env_storage.push_back("PS2_GS_SHM_SIZE=" + std::to_string(g_shm_capacity));
    }
    if (g_gif) {
        env_storage.push_back("PS2_GS_GIF_HANDLE=" + handle_str(g_gif_fd));
        env_storage.push_back("PS2_GS_GIF_SIZE=" + std::to_string(kGifRingPage + kGifRingBytes));
    }
    // The helper is a serve process driven by the app: disable PCSX2's own
    // thread placement (it can pin the GS thread to the little cores).
    env_storage.push_back("PS2_GS_DISABLE_PLACEMENT=1");
    std::vector<char> env_block;
    for (const std::string &e : env_storage) {
        env_block.insert(env_block.end(), e.begin(), e.end());
        env_block.push_back('\0');
    }
    env_block.push_back('\0');

    auto quote_arg = [](const std::string &a) {
        if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
        std::string out = "\"";
        std::size_t slashes = 0;
        for (char c : a) {
            if (c == '\\') {
                ++slashes;
                continue;
            }
            if (c == '"') {
                out.append(slashes * 2 + 1, '\\');
                out += c;
                slashes = 0;
                continue;
            }
            out.append(slashes, '\\');
            slashes = 0;
            out += c;
        }
        out.append(slashes * 2, '\\');
        out += '"';
        return out;
    };
    std::string cmdline;
    for (const std::string &a : args) {
        if (!cmdline.empty()) cmdline += ' ';
        cmdline += quote_arg(a);
    }

    auto dup_inheritable = [](HANDLE h) -> HANDLE {
        if (!h || h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        HANDLE out = INVALID_HANDLE_VALUE;
        if (!::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &out, 0, TRUE,
                               DUPLICATE_SAME_ACCESS))
            return INVALID_HANDLE_VALUE;
        return out;
    };

    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_rd;
    HANDLE nul = INVALID_HANDLE_VALUE;
    HANDLE log_out = INVALID_HANDLE_VALUE;
    HANDLE log_err = INVALID_HANDLE_VALUE;
    if (!std::getenv("PS2_GS_BACKEND_LOG")) {
        SECURITY_ATTRIBUTES nsa{};
        nsa.nLength = sizeof nsa;
        nsa.bInheritHandle = TRUE;
        nul = ::CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &nsa,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (nul == INVALID_HANDLE_VALUE) {
            log_last_error("open NUL");
            close_pipe(in_rd);
            close_pipe(in_wr);
            close_pipe(frame_rd);
            close_pipe(frame_wr);
            close_pipe(ctrl_rd);
            close_pipe(ctrl_wr);
            return false;
        }
        si.hStdOutput = nul;
        si.hStdError = nul;
    } else {
        // Verbose PCSX2 logs would drown the recomp console. PS2_GS_BACKEND_LOG=1
        // keeps them for debugging.
        log_out = dup_inheritable(::GetStdHandle(STD_OUTPUT_HANDLE));
        log_err = dup_inheritable(::GetStdHandle(STD_ERROR_HANDLE));
        if (log_out == INVALID_HANDLE_VALUE || log_err == INVALID_HANDLE_VALUE) {
            // No usable console (a GUI launch without a terminal): fall back to
            // NUL instead of failing CreateProcess on an invalid std handle.
            SECURITY_ATTRIBUTES nsa{};
            nsa.nLength = sizeof nsa;
            nsa.bInheritHandle = TRUE;
            nul = ::CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &nsa,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (log_out == INVALID_HANDLE_VALUE) log_out = nul;
            if (log_err == INVALID_HANDLE_VALUE) log_err = nul;
        }
        si.hStdOutput = log_out;
        si.hStdError = log_err;
        if (si.hStdOutput == INVALID_HANDLE_VALUE || si.hStdError == INVALID_HANDLE_VALUE) {
            log_last_error("redirect backend logs");
            close_pipe(in_rd);
            close_pipe(in_wr);
            close_pipe(frame_rd);
            close_pipe(frame_wr);
            close_pipe(ctrl_rd);
            close_pipe(ctrl_wr);
            if (nul != INVALID_HANDLE_VALUE) ::CloseHandle(nul);
            if (log_out != INVALID_HANDLE_VALUE && log_out != nul) ::CloseHandle(log_out);
            if (log_err != INVALID_HANDLE_VALUE && log_err != nul && log_err != log_out)
                ::CloseHandle(log_err);
            return false;
        }
    }

    PROCESS_INFORMATION pi{};
    const BOOL spawned = ::CreateProcessA(bin.c_str(), cmdline.data(), nullptr, nullptr, TRUE,
                                          CREATE_NO_WINDOW, env_block.data(), nullptr, &si, &pi);
    // Parent-side bookkeeping is the same whether or not the spawn worked.
    close_pipe(in_rd);
    close_pipe(frame_wr);
    close_pipe(ctrl_wr);
    if (nul != INVALID_HANDLE_VALUE) ::CloseHandle(nul);
    if (log_out != INVALID_HANDLE_VALUE && log_out != nul) ::CloseHandle(log_out);
    if (log_err != INVALID_HANDLE_VALUE && log_err != nul && log_err != log_out) ::CloseHandle(log_err);
    if (!spawned) {
        log_last_error("CreateProcess");
        close_pipe(in_wr);
        close_pipe(frame_rd);
        close_pipe(ctrl_rd);
        if (g_shm) {
            unmap_mem(g_shm, g_shm_capacity);
            g_shm = nullptr;
            g_shm_size = 0;
            g_slot_size = 0;
        }
        close_map(g_shm_fd);
        g_shm_fd = kInvalidMap;
        if (g_gif_map) {
            unmap_mem(g_gif_map, kGifRingPage + kGifRingBytes);
            g_gif_map = nullptr;
            g_gif = nullptr;
            g_gif_data = nullptr;
        }
        close_map(g_gif_fd);
        g_gif_fd = kInvalidMap;
        return false;
    }
    ::CloseHandle(pi.hThread);
    g_cmd_fd = in_wr;
    g_frame_fd = frame_rd;
    g_ctrl_fd = ctrl_rd;
    g_pid = pi.hProcess;
#else
    int in_pipe[2], frame_pipe[2], ctrl_pipe[2];
    if (::pipe2(in_pipe, O_CLOEXEC) != 0) {
        std::fprintf(stderr, "[gsdx] pipe2(stdin) failed: %s\n", std::strerror(errno));
        return false;
    }
    if (::pipe2(frame_pipe, O_CLOEXEC) != 0 || ::pipe2(ctrl_pipe, O_CLOEXEC) != 0) {
        std::fprintf(stderr, "[gsdx] pipe2 failed: %s\n", std::strerror(errno));
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        return false;
    }

    // Frames travel through two shared mapping slots: an 8 MB pipe copy per
    // present costs several milliseconds at 1080p, and two slots let the
    // backend write the next frame while the recomp still reads the previous.
    g_shm_capacity = 128u << 20;
    g_slot_size = g_shm_capacity / 2;
    g_shm_fd = static_cast<int>(create_memfd("ps2-gs-frame"));
    if (map_ok(g_shm_fd) && ::ftruncate(g_shm_fd, static_cast<off_t>(g_shm_capacity)) == 0) {
        void *map = ::mmap(nullptr, g_shm_capacity, PROT_READ | PROT_WRITE, MAP_SHARED, g_shm_fd, 0);
        if (map != MAP_FAILED) {
            g_shm = static_cast<std::uint8_t *>(map);
            g_shm_size = g_shm_capacity;
        }
    }
    if (!g_shm) {
        if (map_ok(g_shm_fd)) ::close(g_shm_fd);
        g_shm_fd = kInvalidMap;
        g_slot_size = 0;
        std::fprintf(stderr, "[gsdx] shared frame buffer unavailable; using the pipe\n");
    }

    // Shared-memory GIF ring: default on for the FMV reassembly (the 917 KB
    // synthetic texture upload would otherwise block on the pipe every video
    // frame). PS2_NO_FMV_REASSEMBLE/COMPOSITE or PS2_GS_GIF_RING=0 can disable.
    const char *ring_env = std::getenv("PS2_GS_GIF_RING");
    const bool use_ring = (ring_env && std::strcmp(ring_env, "0") != 0) ||
                          (!std::getenv("PS2_NO_FMV_REASSEMBLE") && !std::getenv("PS2_NO_FMV_COMPOSITE"));
    if (use_ring) {
        const std::size_t total = kGifRingPage + kGifRingBytes;
        g_gif_fd = static_cast<int>(create_memfd("ps2-gs-gif"));
        if (map_ok(g_gif_fd) && ::ftruncate(g_gif_fd, static_cast<off_t>(total)) == 0) {
            void *map = ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, g_gif_fd, 0);
            if (map != MAP_FAILED) {
                g_gif_map = map;
                g_gif = new (map) GifRingHeader();
                g_gif->capacity = kGifRingBytes;
                g_gif_data = static_cast<std::uint8_t *>(map) + kGifRingPage;
            }
        }
        if (!g_gif) {
            if (map_ok(g_gif_fd)) ::close(g_gif_fd);
            g_gif_fd = kInvalidMap;
            std::fprintf(stderr, "[gsdx] GIF ring unavailable; using the pipe\n");
        }
    }

    if (service) {
        // Android Service process: send args, env and IPC fds (SCM_RIGHTS) to
        // the GPL backend process. The runtime never loads the GSdx library.
        std::vector<std::string> envs;
        envs.emplace_back("PS2_GS_DISABLE_PLACEMENT=1");
        if (g_shm) envs.emplace_back("PS2_GS_SHM_SIZE=" + std::to_string(g_shm_capacity));
        if (g_gif) envs.emplace_back("PS2_GS_GIF_SIZE=" + std::to_string(kGifRingPage + kGifRingBytes));
        {
            const char *internal = std::getenv("PS2_INTERNAL_FILES_DIR");
            const char *external = std::getenv("PS2_APP_FILES_DIR");
            const char *base = (internal && *internal) ? internal : ((external && *external) ? external : nullptr);
            if (base) {
                const std::string root = std::string(base) + "/armsx2";
                const std::string data = std::string(base) + "/armsx2_data";
                envs.emplace_back("PS2_GS_APP_ROOT=" + root);
                envs.emplace_back("XDG_CONFIG_HOME=" + data);
                envs.emplace_back("HOME=" + data);
                envs.emplace_back(std::string("PS2_GS_STATS_PATH=") + base + "/gs_stats.txt");
            }
        }
        if (!g_shm || !g_gif || !map_ok(g_shm_fd) || !map_ok(g_gif_fd)) {
            std::fprintf(stderr, "[gsdx] shared memory setup failed; cannot start service\n");
            ::close(in_pipe[0]); ::close(in_pipe[1]);
            ::close(frame_pipe[0]); ::close(frame_pipe[1]);
            ::close(ctrl_pipe[0]); ::close(ctrl_pipe[1]);
            return false;
        }
        const int send_fds[5] = {in_pipe[0], frame_pipe[1], ctrl_pipe[1], g_shm_fd, g_gif_fd};
        std::string why;
        const std::string sock_path = service_socket_path();
        if (!send_service_config(sock_path, args, envs, send_fds, why)) {
            std::fprintf(stderr, "[gsdx] GSdx service handshake failed (%s): %s\n", sock_path.c_str(), why.c_str());
            ::close(in_pipe[0]); ::close(in_pipe[1]);
            ::close(frame_pipe[0]); ::close(frame_pipe[1]);
            ::close(ctrl_pipe[0]); ::close(ctrl_pipe[1]);
            return false;
        }
        ::close(in_pipe[0]);
        ::close(frame_pipe[1]);
        ::close(ctrl_pipe[1]);
        g_cmd_fd = in_pipe[1];
        g_frame_fd = frame_pipe[0];
        g_ctrl_fd = ctrl_pipe[0];
        g_pid = kInvalidProc;
        g_direct.store(true, std::memory_order_release);
    } else if (direct) {
        // In-process library build: the library runs in this same address
        // space and uses the real file descriptors directly (no dup2/exec).
        auto set_env_num = [](const char *name, long long value) {
            ::setenv(name, std::to_string(value).c_str(), 1);
        };
        set_env_num("PS2_GS_CMD_FD", in_pipe[0]);
        set_env_num("PS2_GS_FRAME_FD", frame_pipe[1]);
        set_env_num("PS2_GS_CTRL_FD", ctrl_pipe[1]);
        if (g_shm) {
            set_env_num("PS2_GS_SHM_FD", g_shm_fd);
            set_env_num("PS2_GS_SHM_SIZE", static_cast<long long>(g_shm_capacity));
        }
        if (g_gif) {
            set_env_num("PS2_GS_GIF_FD", g_gif_fd);
            set_env_num("PS2_GS_GIF_SIZE", static_cast<long long>(kGifRingPage + kGifRingBytes));
        }
        ::setenv("PS2_GS_DISABLE_PLACEMENT", "1", 1);
        {
            const char *internal = std::getenv("PS2_INTERNAL_FILES_DIR");
            const char *external = std::getenv("PS2_APP_FILES_DIR");
            const char *base = (internal && *internal) ? internal : ((external && *external) ? external : nullptr);
            if (base) {
                const std::string root = std::string(base) + "/armsx2";
                const std::string data = std::string(base) + "/armsx2_data";
                ::mkdir(root.c_str(), 0770);
                ::mkdir(data.c_str(), 0770);
                ::setenv("PS2_GS_APP_ROOT", root.c_str(), 1);
                ::setenv("XDG_CONFIG_HOME", data.c_str(), 1);
                ::setenv("HOME", data.c_str(), 1);
                const std::string stats = std::string(base) + "/gs_stats.txt";
                ::setenv("PS2_GS_STATS_PATH", stats.c_str(), 1);
            }
        }
        void *lib = ::dlopen(bin.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            std::fprintf(stderr, "[gsdx] dlopen %s failed: %s\n", bin.c_str(), ::dlerror());
            ::close(in_pipe[0]); ::close(in_pipe[1]);
            ::close(frame_pipe[0]); ::close(frame_pipe[1]);
            ::close(ctrl_pipe[0]); ::close(ctrl_pipe[1]);
            return false;
        }
        const auto set_surface = reinterpret_cast<SetSurfaceFn>(::dlsym(lib, "ps2_gsrunner_set_android_surface"));
        const auto embedded_main = reinterpret_cast<EmbeddedMainFn>(::dlsym(lib, "ps2_gsrunner_embedded_main"));
        if (!set_surface || !embedded_main) {
            std::fprintf(stderr, "[gsdx] %s lacks the embedded direct surface entrypoints\n", bin.c_str());
            ::dlclose(lib);
            ::close(in_pipe[0]); ::close(in_pipe[1]);
            ::close(frame_pipe[0]); ::close(frame_pipe[1]);
            ::close(ctrl_pipe[0]); ::close(ctrl_pipe[1]);
            return false;
        }
        g_set_surface_fn = set_surface;
        {
            std::lock_guard lock(g_android_surface_mtx);
            set_surface(g_android_window, g_android_width, g_android_height);
        }
        std::vector<std::string> args_copy = args;
        g_embedded_thread = std::thread([embedded_main, args_copy = std::move(args_copy)]() mutable {
            std::vector<char *> av;
            av.reserve(args_copy.size() + 1);
            for (std::string &a : args_copy) av.push_back(a.data());
            av.push_back(nullptr);
            embedded_main(static_cast<int>(av.size()) - 1, av.data());
        });
        g_cmd_fd = in_pipe[1];
        g_frame_fd = frame_pipe[0];
        g_ctrl_fd = ctrl_pipe[0];
        g_pid = kInvalidProc;
        g_direct.store(true, std::memory_order_release);
    } else {
    std::vector<std::string> env_storage;
    for (char **e = environ; e && *e; ++e) env_storage.emplace_back(*e);
    // The frame control pipe is dup2()ed to fd 3 in the child, the shared
    // mapping to 4, and the large control pipe (VRAM) to 5.
    env_storage.emplace_back("PS2_GS_FRAME_FD=3");
    env_storage.emplace_back("PS2_GS_CTRL_FD=5");
    env_storage.emplace_back("PS2_GS_DISABLE_PLACEMENT=1");
    if (g_shm) {
        env_storage.emplace_back("PS2_GS_SHM_FD=4");
        env_storage.emplace_back("PS2_GS_SHM_SIZE=" + std::to_string(g_shm_capacity));
    }
    if (g_gif) {
        env_storage.emplace_back("PS2_GS_GIF_FD=6");
        env_storage.emplace_back("PS2_GS_GIF_SIZE=" + std::to_string(kGifRingPage + kGifRingBytes));
    }
    {
        // Resources and data live in the app's private storage: Android's
        // scoped storage denies the helper process access to Android/data
        // subdirectories that were not created by the app itself.
        const char *internal = std::getenv("PS2_INTERNAL_FILES_DIR");
        const char *external = std::getenv("PS2_APP_FILES_DIR");
        const char *base = (internal && *internal) ? internal : ((external && *external) ? external : nullptr);
        if (base) {
            const std::string root = std::string(base) + "/armsx2";
            const std::string data = std::string(base) + "/armsx2_data";
            ::mkdir(root.c_str(), 0770);
            ::mkdir(data.c_str(), 0770);
            env_storage.emplace_back("PS2_GS_APP_ROOT=" + root);
            env_storage.emplace_back("XDG_CONFIG_HOME=" + data);
            env_storage.emplace_back("HOME=" + data);
            env_storage.emplace_back(std::string("PS2_GS_STATS_PATH=") + base + "/gs_stats.txt");
        }
    }
    std::vector<char *> envp;
    envp.reserve(env_storage.size() + 1);
    for (std::string &e : env_storage) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_pipe[0], 0);
    posix_spawn_file_actions_addclose(&fa, in_pipe[0]);
    posix_spawn_file_actions_addclose(&fa, in_pipe[1]);
    posix_spawn_file_actions_adddup2(&fa, frame_pipe[1], 3);
    posix_spawn_file_actions_addclose(&fa, frame_pipe[1]);
    posix_spawn_file_actions_addclose(&fa, frame_pipe[0]);
    posix_spawn_file_actions_adddup2(&fa, ctrl_pipe[1], 5);
    posix_spawn_file_actions_addclose(&fa, ctrl_pipe[1]);
    posix_spawn_file_actions_addclose(&fa, ctrl_pipe[0]);
    if (map_ok(g_shm_fd)) posix_spawn_file_actions_adddup2(&fa, g_shm_fd, 4);
    if (map_ok(g_gif_fd)) posix_spawn_file_actions_adddup2(&fa, g_gif_fd, 6);
    int gs_log_fd = -1;
    if (const char *files = std::getenv("PS2_APP_FILES_DIR"); files && *files) {
        const std::string log_path = std::string(files) + "/gsrunner.log";
        gs_log_fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0660);
    }
    if (gs_log_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, gs_log_fd, 1);
        posix_spawn_file_actions_adddup2(&fa, gs_log_fd, 2);
    } else if (!std::getenv("PS2_GS_BACKEND_LOG")) {
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    }

    pid_t pid = -1;
    const int rc = posix_spawn(&pid, bin.c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (gs_log_fd >= 0) ::close(gs_log_fd);
    ::close(in_pipe[0]);
    ::close(frame_pipe[1]);
    ::close(ctrl_pipe[1]);
    if (rc == 0) {
        // 3.5 MB of GIF data per frame through a 64 KB pipe is many blocking
        // round trips; the kernel allows up to 1 MB unprivileged.
#ifdef F_SETPIPE_SZ
        const int sz = ::fcntl(in_pipe[1], F_SETPIPE_SZ, 1 << 20);
        (void)sz;
#endif
    }
    if (rc != 0) {
        std::fprintf(stderr, "[gsdx] failed to spawn %s: %s\n", bin.c_str(), std::strerror(rc));
        ::close(in_pipe[1]);
        ::close(frame_pipe[0]);
        ::close(ctrl_pipe[0]);
        return false;
    }

    g_cmd_fd = in_pipe[1];
    g_frame_fd = frame_pipe[0];
    g_ctrl_fd = ctrl_pipe[0];
    g_pid = pid;
    } // !direct
#endif

    g_active.store(true, std::memory_order_release);
    std::fprintf(stderr, "[gsdx] backend %s%s (upscale %dx, aspect %s, seed %s)\n", bin.c_str(),
                 service ? " [separate GSdx service]" : direct ? " [in-process GSdx]" : "",
                 upscale, aspect, seed.empty() ? "<synthetic>" : seed.c_str());

    g_pump = std::thread(pump_loop);

    // Handshake: the backend replays its seed and opens the GS before it can
    // answer, which takes long enough that a broken binary would otherwise be
    // discovered only mid-game. The frame itself is discarded.
    std::uint32_t w = 320, h = 240;
    std::vector<std::uint32_t> handshake;
    const std::uint64_t seq = send_frame_request(w, h, true);
    if (!seq || !wait_frame(seq, handshake, w, h)) {
        stop();
        if (!env_renderer && renderer != "vulkan") {
            const std::string next = renderer == "d3d12" ? "d3d11" : "vulkan";
            std::fprintf(stderr, "[gsdx] renderer %s failed; trying %s\n", renderer.c_str(), next.c_str());
            g_force_renderer = next;
            g_tried.store(false, std::memory_order_relaxed);
            return start(cfg);
        }
        std::fprintf(stderr, "[gsdx] backend handshake failed; using software GS\n");
        return false;
    }
    // Drop the handshake frame: it is only a readiness probe. Leaving it
    // "taken" made the first present pass its 320x240 dimensions with an empty
    // buffer (a spurious software fallback); with the sequence cleared, the
    // presenter waits for the first real frame instead.
    {
        std::lock_guard lock(g_pub_mtx);
        g_taken_seq = 0;
        g_taken_w = g_taken_h = 0;
        g_taken_pixels_seq = 0;
    }
    std::fprintf(stderr, "[gsdx] backend ready (%ux%u)\n", w, h);
    return true;
}

void stop() {
    const bool was_active = g_active.exchange(false, std::memory_order_acq_rel);
    if (pipe_ok(g_cmd_fd) && was_active) {
        std::lock_guard lock(g_cmd_mtx);
        command_locked(kCmdQuit, 0, 0, 0);
        flush_cmds_locked();
    }
    if (g_direct.load(std::memory_order_acquire)) {
        // Closing the command pipe makes ServeLoop() finish; wait for the
        // embedded backend thread before tearing down its shared mappings.
        close_pipe(g_cmd_fd);
        g_cmd_fd = kInvalidPipe;
        if (g_embedded_thread.joinable()) g_embedded_thread.join();
        g_direct.store(false, std::memory_order_release);
        g_set_surface_fn = nullptr;
    } else {
        close_pipe(g_cmd_fd);
        g_cmd_fd = kInvalidPipe;
    }
    {
        std::lock_guard lock(g_pub_mtx);
        // A failed handshake calls stop() and start() again with the next
        // renderer; reset the pipeline so the new attempt starts at seq 1 and
        // does not reuse a stale handshake frame.
        g_pub.clear();
        g_pub_w = g_pub_h = 0;
        g_recv_seq = g_pub_seq = g_pub_pixels_seq = 0;
        g_taken_seq = g_taken_pixels_seq = 0;
        g_req_seq = 0;
        g_next_slot = 0;
        g_cmd_buf.clear();
        g_batch.clear();
        g_batch_path = -1;
        g_ring_path = -1;
        g_ring_size = g_ring_start = g_ring_pad = 0;
        g_pub_cv.notify_all();
    }

    // Closing stdin makes the backend shut down; its exit closes the frame
    // pipe and unblocks the pump. Kill it if it does not go away.
#if defined(_WIN32)
    if (proc_ok(g_pid)) {
        bool exited = false;
        for (int i = 0; i < 300; ++i) {
            if (::WaitForSingleObject(g_pid, 10) == WAIT_OBJECT_0) {
                exited = true;
                break;
            }
        }
        if (!exited) {
            ::TerminateProcess(g_pid, 0);
            ::WaitForSingleObject(g_pid, INFINITE);
        }
        ::CloseHandle(g_pid);
        g_pid = kInvalidProc;
    }
#else
    if (proc_ok(g_pid)) {
        for (int i = 0; i < 300; ++i) {
            int status = 0;
            if (::waitpid(g_pid, &status, WNOHANG) == g_pid) {
                g_pid = kInvalidProc;
                break;
            }
            ::usleep(10000);
        }
        if (proc_ok(g_pid)) {
            ::kill(g_pid, SIGTERM);
            int status = 0;
            ::waitpid(g_pid, &status, 0);
            g_pid = kInvalidProc;
        }
    }
#endif
    if (g_pump.joinable()) g_pump.join();
    close_pipe(g_frame_fd);
    close_pipe(g_ctrl_fd);
    g_frame_fd = kInvalidPipe;
    g_ctrl_fd = kInvalidPipe;
    if (g_shm) {
        unmap_mem(g_shm, g_shm_capacity);
        g_shm = nullptr;
        g_shm_size = 0;
        g_slot_size = 0;
    }
    close_map(g_shm_fd);
    g_shm_fd = kInvalidMap;
    if (g_gif_map) {
        unmap_mem(g_gif_map, kGifRingPage + kGifRingBytes);
        g_gif_map = nullptr;
        g_gif = nullptr;
        g_gif_data = nullptr;
    }
    close_map(g_gif_fd);
    g_gif_fd = kInvalidMap;
    g_ring_size = 0;
}

void request_frame(std::uint32_t width, std::uint32_t height) {
    (void)send_frame_request(width, height, false);
}

FramePressure frame_pressure() {
    std::lock_guard lock(g_pub_mtx);
    return FramePressure{g_pressure_requests, g_pressure_skipped};
}

bool latest_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height, bool &upload) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return false;
    std::lock_guard lock(g_pub_mtx);
    if (g_pub_seq > g_taken_seq) {
        g_taken_seq = g_pub_seq;
        g_taken_w = g_pub_w;
        g_taken_h = g_pub_h;
    }
    upload = g_pub_pixels_seq > g_taken_pixels_seq && !g_pub.empty();
    if (upload) {
        rgba.swap(g_pub);
        g_taken_pixels_seq = g_pub_pixels_seq;
    }
    if (!g_taken_seq) return false;
    width = g_taken_w;
    height = g_taken_h;
    return true;
}

bool frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return false;
    // Wait for any in-flight capture so the synchronous request is accepted
    // (send_frame_request refuses while one is pending). Used by the extra
    // interpolated field, which runs right after the normal present.
    {
        std::unique_lock lock(g_pub_mtx);
        g_pub_cv.wait(lock, [] {
            return g_req_seq - g_recv_seq < 1 || !g_active.load(std::memory_order_acquire);
        });
    }
    const std::uint64_t seq = send_frame_request(width, height, true);
    if (!seq) return false;
    return wait_frame(seq, rgba, width, height);
}

void set_upscale(int multiplier) {
    if (multiplier <= 0 || multiplier == g_upscale) return;
    std::fprintf(stderr, "[gsdx] upscale %d -> %d (frame %llu)\n", g_upscale, multiplier,
                 static_cast<unsigned long long>(ps2::frame_count()));
    g_upscale = multiplier;
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdUpscale, static_cast<std::uint32_t>(multiplier), 0, 0)) disable("write upscale");
}

int active_upscale() {
    return g_active.load(std::memory_order_acquire) ? g_upscale : 0;
}

void set_filter(int filter, int aniso) {
    if (filter < 0 || filter > 3) filter = 2;
    if (aniso < 0) aniso = 0;
    if (filter == g_filter && aniso == g_aniso) return;
    g_filter = filter;
    g_aniso = aniso;
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdFilter, static_cast<std::uint32_t>(filter), static_cast<std::uint32_t>(aniso), 0))
        disable("write filter");
}

void set_aspect(int code, float custom_ratio) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &custom_ratio, sizeof bits);
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdAspect, static_cast<std::uint32_t>(code), bits, 0) || !flush_cmds_locked())
        disable("write aspect");
}

bool ring_wait(std::uint64_t need) {
    for (int i = 0; i < 200000; ++i) {
        if (!g_active.load(std::memory_order_acquire)) return false;
        const std::uint64_t cap = g_gif->capacity;
        const std::uint64_t w = g_gif->write.load(std::memory_order_relaxed);
        const std::uint64_t r = g_gif->read.load(std::memory_order_acquire);
        if (w >= r && (w - r) <= cap && (cap - (w - r)) >= need) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    disable("gif ring full");
    return false;
}

bool ring_start_locked(int path, std::uint32_t bytes) {
    const std::uint64_t cap = g_gif->capacity;
    if (bytes > cap) {
        std::fprintf(stderr, "[gsdx] gif packet too large (%u > %llu)\n", bytes,
                     static_cast<unsigned long long>(cap));
        disable("gif packet too large");
        return false;
    }
    for (;;) {
        const std::uint64_t w = g_gif->write.load(std::memory_order_relaxed);
        const std::uint64_t r = g_gif->read.load(std::memory_order_acquire);
        if (w < r || (w - r) > cap) {
            std::fprintf(stderr, "[gsdx] gif ring desync (write=%llu read=%llu cap=%llu)\n",
                         static_cast<unsigned long long>(w), static_cast<unsigned long long>(r),
                         static_cast<unsigned long long>(cap));
            disable("gif ring desync");
            return false;
        }
        const std::uint64_t rel = w % cap;
        const std::uint64_t pad = (rel + bytes > cap) ? (cap - rel) : 0;
        if (cap - (w - r) < pad + bytes) {
            // Publish the headers for every ring packet written so far before
            // blocking for space. flush_ring_locked() only queues them in the
            // userspace command buffer, and normally the next send_vsync()
            // writes that buffer to the backend. When one frame streams more
            // GIF data than the ring holds (scene loads/texture bursts), the
            // backend never sees those headers and stays idle while this thread
            // waits in ring_wait() until the timeout permanently disables GSdx.
            flush_ring_locked();
            if (!flush_cmds_locked()) {
                disable("write gif ring header");
                return false;
            }
            if (!ring_wait(pad + bytes)) return false;
            continue;
        }
        if (pad) g_gif->write.store(w + pad, std::memory_order_release);
        g_ring_path = path;
        g_ring_pad = pad;
        g_ring_start = w + pad;
        g_ring_size = 0;
        return true;
    }
}

void send_gif(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd) || !data || !qwc) return;
    // qwc comes from the guest; compute in 64-bit so a garbage value cannot
    // wrap to a small size and desync the ring.
    const std::uint64_t bytes64 = static_cast<std::uint64_t>(qwc) * 16u;
    if (bytes64 > kGifRingBytes) {
        std::fprintf(stderr, "[gsdx] gif packet too large (%llu bytes, cap %zu)\n",
                     static_cast<unsigned long long>(bytes64), kGifRingBytes);
        disable("gif packet too large");
        return;
    }
    const std::uint32_t bytes = static_cast<std::uint32_t>(bytes64);
    g_ipc_bytes.fetch_add(bytes, std::memory_order_relaxed);
    std::lock_guard lock(g_cmd_mtx);
    if (g_gif) {
        const std::uint64_t cap = g_gif->capacity;
        const std::uint64_t w = g_gif->write.load(std::memory_order_relaxed);
        const std::uint64_t r = g_gif->read.load(std::memory_order_acquire);
        // ring_start_locked() reserves space for the packet that starts the
        // segment only. Appending more packets must also fit the *free* space,
        // otherwise a slow consumer lets the producer wrap past it and
        // overwrite unread GIF data. That desyncs the backend (it then parses
        // random registers/transfers) and used to corrupt the texture cache.
        // w < r or w - r > cap means a previous overrun already broke the
        // invariant; stop instead of feeding garbage.
        const bool broken = (w < r) || (w - r > cap);
        const bool no_space = broken || (cap - (w - r) < bytes);
        if (g_ring_size == 0 || g_ring_path != path || g_ring_size + bytes > kBatchLimit ||
            (g_ring_start % cap) + g_ring_size + bytes > cap || no_space) {
            flush_ring_locked();
            if (broken) {
                std::fprintf(stderr, "[gsdx] gif ring desync (write=%llu read=%llu cap=%llu)\n",
                             static_cast<unsigned long long>(w), static_cast<unsigned long long>(r),
                             static_cast<unsigned long long>(cap));
                disable("gif ring desync");
                return;
            }
            if (!ring_start_locked(path, bytes)) return;
        }
        std::memcpy(g_gif_data + (g_ring_start % cap) + g_ring_size, data, bytes);
        g_ring_size += bytes;
        g_gif->write.store(g_ring_start + g_ring_size, std::memory_order_release);
        if (bytes >= kBatchLimit) flush_ring_locked();
        return;
    }
    if (bytes >= kBatchLimit) {
        // Large transfer: flush what is buffered and send it on its own.
        flush_batch_locked();
        bool ok = command_locked(kCmdGif, static_cast<std::uint32_t>(path), bytes, 0);
        if (ok) ok = flush_cmds_locked();
        if (ok) ok = write_all(g_cmd_fd, data, bytes);
        if (!ok) disable("write gif packet");
        return;
    }
    if (g_batch_path != path || g_batch.size() + bytes > kBatchLimit) {
        flush_batch_locked();
        g_batch_path = path;
    }
    g_batch.insert(g_batch.end(), data, data + bytes);
}

void send_image(std::uint32_t dbp, std::uint32_t dbw, std::uint32_t w, std::uint32_t h,
                const std::uint8_t *data, std::uint32_t bytes) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd) || !data || !bytes) return;
    g_ipc_bytes.fetch_add(bytes, std::memory_order_relaxed);
    std::lock_guard lock(g_cmd_mtx);
    // Flush the pending GIF stream first so the texture command keeps its place
    // in the packet order (game strips -> texture -> synthetic draw).
    flush_batch_locked();
    const std::uint32_t a = (dbp & 0x3FFFu) | ((dbw & 0x3Fu) << 16);
    const std::uint32_t b = (w & 0xFFFFu) | ((h & 0xFFFFu) << 16);
    if (g_gif) {
        // Shared-memory payload: the 917 KB raster is copied once into the ring
        // and the pipe only carries the tiny header. The backend reads it
        // directly on the GS thread, so the emulation thread never blocks on
        // the pipe.
        const std::uint64_t cap = g_gif->capacity;
        if (!ring_start_locked(4, bytes)) return;
        std::memcpy(g_gif_data + (g_ring_start % cap), data, bytes);
        g_ring_size = bytes;
        g_gif->write.store(g_ring_start + g_ring_size, std::memory_order_release);
        const std::uint32_t pad = static_cast<std::uint32_t>(g_ring_pad);
        g_ring_size = 0;
        g_ring_path = -1;
        g_ring_pad = 0;
        if (!command_locked(kCmdImage, a, b, pad))
            disable("write image header");
        return;
    }
    bool ok = command_locked(kCmdImage, a, b, bytes);
    if (ok) ok = flush_cmds_locked();
    if (ok) ok = write_all(g_cmd_fd, data, bytes);
    if (!ok) disable("write image");
}

void send_gif_atomic(int path, const std::uint8_t *data, std::uint32_t qwc) {
    // Bit 8 tells the backend to use GSgifTransferAtomic().
    send_gif(path | 0x100, data, qwc);
}

void set_fmv_suppression(bool on, std::uint32_t dbp) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    // Keep the toggle ordered after the GIF packets already staged for the
    // current frame.
    flush_batch_locked();
    if (!command_locked(kCmdSuppress, on ? 1u : 0u, dbp & 0x3FFFu, 0))
        disable("write suppress");
}

void fmv_end() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdFmvEnd, 0, 0, 0))
        disable("write fmv end");
}

void flush() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
}

void send_priv(std::uint32_t address, std::uint64_t value) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdPriv, address, static_cast<std::uint32_t>(value),
                        static_cast<std::uint32_t>(value >> 32)))
        disable("write privileged register");
}

void send_vsync(bool odd_field) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdVsync, odd_field ? 1u : 0u, 0, 0) || !flush_cmds_locked())
        disable("write vsync");
    if (std::getenv("PS2_GS_DEBUG")) {
        static std::uint64_t last_cmds = 0, last_bytes = 0, last_flushes = 0, n = 0;
        if (++n % 60 == 0) {
            const std::uint64_t c = g_ipc_cmds.load(std::memory_order_relaxed);
            const std::uint64_t b = g_ipc_bytes.load(std::memory_order_relaxed);
            const std::uint64_t f = g_ipc_flushes.load(std::memory_order_relaxed);
            std::fprintf(stderr, "[gsdx-ipc] %llu cmds, %llu writes, %.2f MB payload per 60 presents\n",
                         static_cast<unsigned long long>(c - last_cmds),
                         static_cast<unsigned long long>(f - last_flushes),
                         static_cast<double>(b - last_bytes) / 1e6);
            last_cmds = c;
            last_bytes = b;
            last_flushes = f;
        }
    }
}

void send_reset() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdReset, 0, 0, 0)) disable("write reset");
}

// Diagnostic: asks the backend to dump its texture cache to stderr.
void dump_cache() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdCacheDump, 0, 0, 0)) disable("write cache dump");
}

// Diagnostic: clears only the backend's current display texture.
void clear_current() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdClearCurrent, 0, 0, 0)) disable("write clear current");
}

// Diagnostic: resets only the backend's GS state machine.
void state_reset() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdStateReset, 0, 0, 0)) disable("write state reset");
}

void env_reset() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdEnvReset, 0, 0, 0)) disable("write env reset");
}

void vert_reset() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdVertReset, 0, 0, 0)) disable("write vert reset");
}

// Diagnostic: dump the backend drawing environment to stderr.
void env_dump(std::uint64_t frame) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdEnvDump, static_cast<std::uint32_t>(frame), 0, 0)) disable("write env dump");
}

// Diagnostic: zero selected drawing-environment registers in the backend.
void env_mask(std::uint32_t mask) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdEnvMask, mask, 0, 0)) disable("write env mask");
}

void send_soft_reset() {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd)) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    if (!command_locked(kCmdSoftReset, 0, 0, 0)) disable("write soft reset");
}

void send_vram(const std::uint8_t *data, std::uint32_t bytes) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd) || !data || !bytes) return;
    std::lock_guard lock(g_cmd_mtx);
    flush_batch_locked();
    bool ok = command_locked(kCmdVramUpload, bytes, 0, 0);
    if (ok) ok = flush_cmds_locked();
    if (ok) ok = write_all(g_cmd_fd, data, bytes);
    if (!ok) disable("write vram");
}

bool fetch_vram(std::vector<std::uint8_t> &out) {
    if (!g_active.load(std::memory_order_acquire) || !pipe_ok(g_cmd_fd) || !pipe_ok(g_ctrl_fd)) return false;
    {
        std::lock_guard lock(g_cmd_mtx);
        flush_batch_locked();
        if (!command_locked(kCmdVramDownload, 0, 0, 0) || !flush_cmds_locked()) {
            disable("write vram request");
            return false;
        }
    }
    out.resize(4u << 20);
    if (!read_all(g_ctrl_fd, out.data(), out.size())) {
        disable("read vram");
        return false;
    }
    return true;
}

#else // !PS2_GS_HAVE_GSXD_IPC

bool start(const Config &) {
    if (!g_tried.exchange(true)) {
        std::fprintf(stderr, "[gsdx] backend IPC is not implemented on this platform; using software GS\n");
    }
    return false;
}
void stop() {}
void request_frame(std::uint32_t, std::uint32_t) {}
bool latest_frame(std::vector<std::uint32_t> &, std::uint32_t &, std::uint32_t &, bool &) { return false; }
FramePressure frame_pressure() { return {}; }
bool frame(std::vector<std::uint32_t> &, std::uint32_t &, std::uint32_t &) { return false; }
void send_gif(int, const std::uint8_t *, std::uint32_t) {}
void send_gif_atomic(int, const std::uint8_t *, std::uint32_t) {}
void send_image(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t *, std::uint32_t) {}
void set_fmv_suppression(bool, std::uint32_t) {}
void fmv_end() {}
void flush() {}
void set_upscale(int) {}
int active_upscale() { return 0; }
void set_filter(int, int) {}
void set_aspect(int, float) {}
void send_priv(std::uint32_t, std::uint64_t) {}
void send_vsync(bool) {}
void send_reset() {}
void dump_cache() {}
void clear_current() {}
void state_reset() {}
void env_reset() {}
void vert_reset() {}
void env_dump(std::uint64_t) {}
void env_mask(std::uint32_t) {}
void send_soft_reset() {}
void send_vram(const std::uint8_t *, std::uint32_t) {}
bool fetch_vram(std::vector<std::uint8_t> &) { return false; }

#endif

GpuStats gpu_stats() {
    GpuStats out;
    static const std::string path = [] {
        const char *internal = std::getenv("PS2_INTERNAL_FILES_DIR");
        const char *external = std::getenv("PS2_APP_FILES_DIR");
        const char *base = (internal && *internal) ? internal : ((external && *external) ? external : nullptr);
        return base ? std::string(base) + "/gs_stats.txt" : std::string();
    }();
    if (path.empty()) return out;
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    char line[128];
    int valid = 0, timer = 0;
    double usage = 0.0, ms = 0.0;
    while (std::fgets(line, sizeof line, f)) {
        std::sscanf(line, "valid=%d", &valid);
        std::sscanf(line, "gpu_timer=%d", &timer);
        std::sscanf(line, "gpu_usage=%lf", &usage);
        std::sscanf(line, "gpu_ms=%lf", &ms);
    }
    std::fclose(f);
    if (valid && timer) {
        out.valid = true;
        out.gpu_usage = static_cast<float>(std::clamp(usage, 0.0, 100.0));
        out.gpu_ms = static_cast<float>(std::max(0.0, ms));
    }
    return out;
}

#ifndef _WIN32
// Diagnostic: PID of the running GSdx helper (0 when inactive), used by the
// Android overlay to report the helper's own resident memory.
extern "C" long ps2_gsdx_child_pid() {
    return proc_ok(g_pid) ? static_cast<long>(g_pid) : 0L;
}
#endif

} // namespace ps2::gs::gsdx_ipc
