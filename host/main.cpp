#include "ps2/system.hpp"

#ifdef PS2_WINDOW
#include "window.hpp"
#endif
#ifdef PS2_PROFILE
#include "profile.hpp"
#endif
#include "menu/game_settings.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <SDL_system.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#endif


void register_generated_code();
void register_generated_vu();

namespace {

std::string self_executable(const char *argv0) {
#ifdef _WIN32
    char buf[4096];
    const DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof buf));
    if (n > 0 && n < sizeof buf) return std::string(buf, n);
#else
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) { buf[n] = '\0'; return std::string(buf); }
#endif
    return argv0 ? std::string(argv0) : std::string();
}

// Replaces the process with a fresh run of the same command line, loading the
// state saved before the renderer/API switch and inheriting the new PS2_GS_*
// environment. Removes --frames/--save-state so the resumed game keeps going.
int exec_restart(int argc, char **argv, const std::string &state) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc) + 2);
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i] ? argv[i] : "");
    for (std::size_t i = 1; i < args.size();) {
        if (args[i] == "--load-state" || args[i] == "--frames" || args[i] == "--save-state") {
            if (i + 1 < args.size()) args.erase(args.begin() + i, args.begin() + i + 2);
            else args.erase(args.begin() + i);
        } else {
            ++i;
        }
    }
    args.push_back("--load-state");
    args.push_back(state);
    const std::string exe = self_executable(argc > 0 ? argv[0] : nullptr);
    if (!exe.empty()) args[0] = exe;
    std::vector<char *> av;
    av.reserve(args.size() + 1);
    for (std::string &s : args) av.push_back(s.data());
    av.push_back(nullptr);
    std::fprintf(stderr, "[restart] re-exec %s --load-state %s\n", args[0].c_str(), state.c_str());
    std::fflush(stderr);
#ifdef _WIN32
    // _execv() on the MinGW/Zig Windows runtime is fragile (it can fail for a
    // path with spaces or a redirected console). Start the new process with
    // CreateProcessW and let the old one exit; the new process inherits the
    // console/log handles and the environment.
    _putenv_s("PS2_RESTARTED", "1");
    for (const char *name : {"PS2_RESTARTED", "PS2_GS_BACKEND", "PS2_GS_RENDERER", "PS2_GPU_BACKEND"}) {
        const char *value = std::getenv(name);
        if (value) SetEnvironmentVariableA(name, value);
    }
    auto widen = [](const std::string &text) {
        if (text.empty()) return std::wstring();
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        if (n <= 1) {
            const int a = MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, nullptr, 0);
            std::wstring out(static_cast<std::size_t>(a > 0 ? a : 0), L'\0');
            if (a > 0) MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, out.data(), a);
            if (!out.empty() && out.back() == L'\0') out.pop_back();
            return out;
        }
        std::wstring out(static_cast<std::size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
        if (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    };
    auto quote = [](const std::wstring &text) {
        std::wstring out = L"\"";
        for (wchar_t c : text) {
            if (c == L'"') out += L"\\\"";
            else out += c;
        }
        out += L"\"";
        return out;
    };
    std::wstring cmdline;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i) cmdline += L' ';
        cmdline += quote(widen(args[i]));
    }
    std::wstring exe_w = widen(args[0]);
    std::wstring cwd_w = widen(std::filesystem::current_path().string());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_w.c_str(), cmdline.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi)) {
        std::fprintf(stderr, "[restart] CreateProcessW failed: %lu\n", static_cast<unsigned long>(GetLastError()));
        std::fflush(stderr);
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::fflush(nullptr);
    ExitProcess(0);
#else
    setenv("PS2_RESTARTED", "1", 1);
    execv(av[0], av.data());
    std::perror("[restart] exec failed");
    return 1;
#endif
}

int usage() {
    std::fprintf(stderr,
                 "usage: ps2run <elf> [--arg text]... [--frames n] [--ntsc] [--misses file]\n"
                 "              [--window-size WxH] [--disc image.iso|extracted-dir] [--memcard card.ps2] [--pal | --ntsc] [--trace-syscalls] [--trace-io] [--trace-threads]\n"
                 "              [--trace-iop] [--trace-iop-hle] [--frames-dir dir] [--frame-every n]\n"
                 "              [--press frame:button[+button][:frames]]... [--window] [--fullscreen]\n"
                 "              [--save-state frame:file] [--load-state file] [--widescreen] [--progressive] [--fps n|unlocked] [--hz n] [--filter nearest|bilinear] [--interpolate] [--patches file]\n");
    return 2;
}

}

bool parse_resolution(const std::string &v) {
    std::string t;
    for (char c : v) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "480p") { ps2::g_options.out_width = 854; ps2::g_options.out_height = 480; return true; }
    if (t == "720p" || t == "hd") { ps2::g_options.out_width = 1280; ps2::g_options.out_height = 720; return true; }
    if (t == "900p") { ps2::g_options.out_width = 1600; ps2::g_options.out_height = 900; return true; }
    if (t == "1080p" || t == "fhd") { ps2::g_options.out_width = 1920; ps2::g_options.out_height = 1080; return true; }
    if (t == "1440p" || t == "2k" || t == "qhd") { ps2::g_options.out_width = 2560; ps2::g_options.out_height = 1440; return true; }
    if (t == "4k" || t == "2160p" || t == "uhd") { ps2::g_options.out_width = 3840; ps2::g_options.out_height = 2160; return true; }
    unsigned w = 0, h = 0;
    if (std::sscanf(v.c_str(), "%ux%u", &w, &h) == 2 && w && h) {
        ps2::g_options.out_width = static_cast<int>(w);
        ps2::g_options.out_height = static_cast<int>(h);
        return true;
    }
    std::fprintf(stderr, "bad --resolution %s (use 720p, 1080p, 4k or WxH)\n", v.c_str());
    return false;
}

int app_main(int argc, char **argv) {
    if (argc < 2) return usage();
    // The recomp menu persists every value in game_settings.ini. Load it first
    // so explicit command line options still win (they are parsed below).
    ps2::menu::settings_load();
    std::vector<std::string> args{argv[1]};
    [[maybe_unused]] bool window = false, fullscreen = false, borderless = false;
    [[maybe_unused]] bool fullscreen_explicit = false;
    [[maybe_unused]] bool resolution_cli = false;
    // `--gs-dump <file>` replays a PCSX2 GS dump into the GS (no game boot).
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--gs-dump" && i + 1 < argc) ps2::g_options.gs_dump_path = argv[++i];
        else if (a == "--frames-dir" && i + 1 < argc) ps2::g_options.frames_dir = argv[++i];
        else if (a == "--resolution" && i + 1 < argc) {
            if (!parse_resolution(argv[++i])) return usage();
            resolution_cli = true;
        }
    }
    if (!ps2::g_options.gs_dump_path.empty()) {
        if (ps2::g_options.frames_dir.empty()) std::fprintf(stderr, "[gsdump] no --frames-dir given; replaying without dumping frames\n");
        return ps2::replay_gs_dump(ps2::g_options.gs_dump_path) ? 0 : 1;
    }
    std::string load_path;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--arg" && i + 1 < argc) args.push_back(argv[++i]);
        else if (a == "--frames" && i + 1 < argc) ps2::g_options.max_frames = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--ntsc" || a == "--pal") {
            ps2::g_options.pal = a == "--pal";
            ps2::g_options.rate_forced = true;
        }
        else if (a == "--misses" && i + 1 < argc) ps2::g_options.misses_path = argv[++i];
        else if (a == "--trace-syscalls") ps2::g_options.trace_syscalls = true;
        else if (a == "--widescreen") ps2::g_options.widescreen = true;
        else if (a == "--progressive") ps2::g_options.progressive = true;
        else if (a == "--fps" && i + 1 < argc) {
            const std::string v = argv[++i];
            ps2::g_options.fps = v == "unlocked" ? -1 : std::atoi(v.c_str());
        }
        else if (a == "--hz" && i + 1 < argc) ps2::g_options.hz = std::atoi(argv[++i]);
        else if (a == "--interpolate") ps2::g_options.interpolate = true;
        else if (a == "--filter" && i + 1 < argc) {
            const std::string v = argv[++i];
            ps2::g_options.filter = v == "bilinear" ? 1 : v == "nearest" ? 0 : -1;
        }
        else if (a == "--patches" && i + 1 < argc) {
            if (!ps2::load_patches(argv[++i])) return usage();
        }
        else if (a == "--trace-io") ps2::g_options.trace_io = true;
        else if (a == "--trace-threads") ps2::g_options.trace_threads = true;
        else if (a == "--disc" && i + 1 < argc) ps2::g_options.disc_path = argv[++i];
        else if (a == "--disc-overlay" && i + 1 < argc) ps2::g_options.disc_overlay_path = argv[++i];
        else if (a == "--memcard" && i + 1 < argc) ps2::g_options.memcard_path = argv[++i];
        else if (a == "--trace-iop") ps2::g_options.trace_iop_modules = true;
        else if (a == "--trace-iop-hle") ps2::g_options.trace_iop_hle = true;
        else if (a == "--frames-dir" && i + 1 < argc) ps2::g_options.frames_dir = argv[++i];
        else if (a == "--resolution" && i + 1 < argc) {
            if (!parse_resolution(argv[++i])) return usage();
            resolution_cli = true;
        }
        else if (a == "--window-size" && i + 1 < argc) {
            unsigned w = 0, h = 0;
            if (std::sscanf(argv[++i], "%ux%u", &w, &h) != 2 || !w || !h) return usage();
            ps2::g_options.window_width = static_cast<int>(w);
            ps2::g_options.window_height = static_cast<int>(h);
        }
        else if (a == "--press" && i + 1 < argc) {
            ps2::Press press;
            if (!ps2::parse_press(argv[++i], press)) return usage();
            ps2::g_options.presses.push_back(press);
        }
        else if (a == "--axis" && i + 1 < argc) {
            ps2::AxisPress press;
            if (!ps2::parse_axis(argv[++i], press)) return usage();
            ps2::g_options.axis_presses.push_back(press);
        }
#ifdef PS2_WINDOW
        else if (a == "--window") window = true;
        else if (a == "--fullscreen") { window = fullscreen = true; fullscreen_explicit = true; }
#endif
        else if (a == "--frame-every" && i + 1 < argc) ps2::g_options.frame_every = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--save-state" && i + 1 < argc) {
            const std::string spec = argv[++i];
            const auto colon = spec.find(':');
            if (colon == std::string::npos) return usage();
            ps2::g_options.save_state_frame = std::strtoull(spec.substr(0, colon).c_str(), nullptr, 10);
            ps2::g_options.save_state_path = spec.substr(colon + 1);
        }
        else if (a == "--load-state" && i + 1 < argc) load_path = argv[++i];
        else return usage();
    }

    // Show the values that actually took effect (CLI/env win over the ini),
    // then make sure the editable file exists in the game folder.
    ps2::menu::settings_sync_effective();
#ifdef __ANDROID__
    // The Android activity always owns the whole screen; there is no desktop
    // window to size. Keep the normal path so wgpu still gets an SDL window
    // and an ANativeWindow surface. Borderless fullscreen also switches the
    // activity to immersive mode (no status/navigation bars), which the game
    // needs to use the entire display.
    window = fullscreen = borderless = fullscreen_explicit = true;
#endif
#ifdef PS2_WINDOW
    // --resolution on the command line implies fullscreen (a window cannot be
    // larger than the desktop work area, so it could not honour 1440p/4k).
    // Pass --window to keep it windowed anyway. Note: the resolution loaded
    // from the ini must NOT trigger this, or Screen Mode=Windowed would be
    // ignored and every launch would start fullscreen.
    // Auto-detect the optional NTSC CCS overlay next to the disc: a folder or
    // ISO image at <disc parent>/ntsc_data with DATA/NTSC_CCS.FLAG. Explicit
    // --disc-overlay (used by Android) still wins.
    if (ps2::g_options.disc_overlay_path.empty() && !ps2::g_options.disc_path.empty()) {
        std::error_code ec;
        const std::filesystem::path disc(ps2::g_options.disc_path);
        const std::filesystem::path candidate = disc.parent_path() / "ntsc_data";
        if (std::filesystem::is_regular_file(candidate / "DATA" / "NTSC_CCS.FLAG", ec))
            ps2::g_options.disc_overlay_path = candidate.string();
    }
    if (!window && resolution_cli && ps2::g_options.out_width > 0 && ps2::g_options.frames_dir.empty()) {
        window = fullscreen = true;
        std::fprintf(stderr, "[window] --resolution implies --fullscreen (pass --window to override)\n");
    }
    // A normal desktop launch (no finite --frames limit, not a frame-dump run)
    // opens a window even when --window is omitted. --frames/--frames-dir are
    // the benchmark/headless paths.
    const bool headless = !ps2::g_options.frames_dir.empty();
    if (!window && !headless && ps2::g_options.max_frames == 0) {
        window = true;
        std::fprintf(stderr, "[window] desktop launch: opening the saved screen mode\n");
    }
#endif
    // The saved Screen Mode decides windowed/fullscreen/borderless; an
    // explicit --fullscreen always wins.
    if (window && !fullscreen_explicit) {
        const std::string &mode = ps2::menu::settings_screen_mode();
        if (mode == "Fullscreen") fullscreen = true;
        else if (mode == "Borderless") { fullscreen = true; borderless = true; }
    }
#ifdef PS2_WINDOW
    if (window && !open_window(fullscreen, borderless)) return 1;
#endif
    // Create the editable file once the real drawable size / screen mode are
    // known (or immediately in headless runs).
    ps2::menu::settings_ensure_file();
    register_generated_code();
    register_generated_vu();
    const auto emulate = [&]() -> int {
        std::uint32_t entry = 0;
        if (!ps2::load_elf(argv[1], entry)) {
            std::fprintf(stderr, "cannot load %s\n", argv[1]);
            return 1;
        }
        ps2::boot(entry, args);
        if (std::getenv("PS2_MENU_DUMP")) { ps2::dump_recomp_menu(); return 0; }
    if (!load_path.empty() && !ps2::load_state(load_path)) {
        // A failed restart state must not close the new process; boot the game
        // normally instead, so the player still gets the new API/renderer.
        std::fprintf(stderr, "[restart] could not load %s; booting normally\n", load_path.c_str());
    }
#ifdef PS2_PROFILE
        const char *profile = std::getenv("PS2_PROFILE");
        const char *profile_from = std::getenv("PS2_PROFILE_FROM");
        if (profile) start_profile(profile_from ? std::strtoull(profile_from, nullptr, 10) : 0);
        const int result = ps2::run();
        if (profile) write_profile(profile);
        return result;
#else
        return ps2::run();
#endif
    };
#ifdef PS2_WINDOW
    if (window) {
        const int rc = run_window(emulate);
        ps2::shutdown_graphics();
#ifndef __ANDROID__
        if (ps2::restart_ready()) return exec_restart(argc, argv, ps2::restart_state_path());
#endif
        return rc;
    }
#endif
    const int rc = emulate();
    ps2::shutdown_graphics();
    return rc;
}

#ifdef __ANDROID__
namespace {
char g_native_fail_path[512] = {0};
char g_native_diag_path[512] = {0};

void android_sig_write(int fd, const char *text) {
    if (fd >= 0 && text) {
        const ssize_t r = ::write(fd, text, std::strlen(text));
        (void)r;
    }
}

const char *android_sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV (violação de memória)";
        case SIGABRT: return "SIGABRT (abortado)";
        case SIGBUS: return "SIGBUS (erro de barramento)";
        case SIGFPE: return "SIGFPE (erro aritmético)";
        case SIGILL: return "SIGILL (instrução inválida)";
        case SIGTRAP: return "SIGTRAP";
        default: return "sinal desconhecido";
    }
}

void android_fatal_signal(int sig) {
    const char *name = android_sig_name(sig);
    if (g_native_fail_path[0]) {
        int fd = ::open(g_native_fail_path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
        if (fd >= 0) {
            android_sig_write(fd, "Crash nativo no jogo: ");
            android_sig_write(fd, name);
            android_sig_write(fd, "\n");
            ::close(fd);
        }
    }
    if (g_native_diag_path[0]) {
        int fd = ::open(g_native_diag_path, O_WRONLY | O_CREAT | O_APPEND, 0664);
        if (fd >= 0) {
            android_sig_write(fd, "[CRASH_NATIVO] Processo do jogo encerrado pelo sinal ");
            android_sig_write(fd, name);
            android_sig_write(fd, "\n");
            ::close(fd);
        }
    }
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void install_android_crash_handlers(const std::string &dir) {
    const std::string recomp = dir + "/recomp";
    ::mkdir(recomp.c_str(), 0775);
    std::snprintf(g_native_fail_path, sizeof g_native_fail_path, "%s/falha_motivo.txt", recomp.c_str());
    std::snprintf(g_native_diag_path, sizeof g_native_diag_path, "%s/diagnostico.log", recomp.c_str());
    struct sigaction sa {};
    sa.sa_handler = android_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGTRAP, &sa, nullptr);
}
} // namespace
#endif

#ifndef __ANDROID__
int main(int argc, char **argv) { return app_main(argc, argv); }
#endif

#ifdef __ANDROID__
extern "C" int SDL_main(int, char **) {
    // User-provided game data lives in the public, visible folder
    //   /sdcard/Documents/NUN Recomp/
    //   SLES_556.05  -> patched game ELF (extracted on device from the user's ISO)
    //   jogo.iso     -> the disc image
    //   patches.txt  -> runtime patch list
    //   memcard.ps2  -> memory card (created on first save)
    // The legacy app-specific external directory is kept only as a fallback.
    const char *external = SDL_AndroidGetExternalStoragePath();
    const char *internal = SDL_AndroidGetInternalStoragePath();
    // Android gives app threads a 50 ms timer slack by default: a 33 ms frame
    // sleep wakes up at ~50 ms, so a 30 fps game paced at ~20 fps. New threads
    // inherit this; the render/VU threads are created later in SDL_main.
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
    std::vector<std::string> dirs;
    if (const char *public_dir = std::getenv("PS2_PUBLIC_DATA_DIR"); public_dir && *public_dir)
        dirs.emplace_back(public_dir);
    if (external && *external) dirs.emplace_back(external);
    if (internal && *internal) dirs.emplace_back(internal);
    dirs.emplace_back("/sdcard/Android/data/com.nun5.recomp/files");
    std::error_code ec;
    const auto exists = [&](const std::string &path) {
        return std::filesystem::is_regular_file(path, ec);
    };
    std::string dir;
    for (const std::string &candidate : dirs) {
        if (exists(candidate + "/SLES_556.05")) {
            dir = candidate;
            break;
        }
    }
    if (dir.empty()) dir = dirs.front();
    std::filesystem::create_directories(dir, ec);
    // There is no terminal on Android: keep the native log in app storage.
    const std::string log_path = dir + "/recomp.log";
    if (std::freopen(log_path.c_str(), "w", stderr)) {
        std::freopen(log_path.c_str(), "a", stdout);
        std::setvbuf(stderr, nullptr, _IONBF, 0);
        std::setvbuf(stdout, nullptr, _IONBF, 0);
    }
    install_android_crash_handlers(dir);
    const std::string elf = dir + "/SLES_556.05";
    const std::string disc = dir + "/jogo.iso";
    const std::string patches = dir + "/patches.txt";
    // Apply the PAL->NTSC video-mode instruction patches automatically (the
    // extracted ELF itself is kept untouched): without them the game keeps its
    // PAL 25 Hz video mode even with runtime --ntsc. Appended only when absent,
    // keeping any other user patches.
    {
        bool has_ntsc_mode = false;
        if (std::FILE *pf = std::fopen(patches.c_str(), "rb")) {
            char buf[4096];
            std::string content;
            std::size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, pf)) > 0) content.append(buf, n);
            std::fclose(pf);
            has_ntsc_mode = content.find("0010674C") != std::string::npos;
        }
        if (!has_ntsc_mode) {
            if (std::FILE *pf = std::fopen(patches.c_str(), "ab")) {
                static const char kVideoModePatches[] =
                        "\npatch=1,EE,2010674C,extended,00000000\n"
                        "patch=1,EE,20106750,extended,24040002\n"
                        "patch=1,EE,2010B54C,extended,3C048000\n"
                        "patch=1,EE,205B938C,extended,46534D00\n";
                std::fwrite(kVideoModePatches, 1, sizeof kVideoModePatches - 1, pf);
                std::fclose(pf);
            }
        }
    }
    const std::string memcard = dir + "/memcard.ps2";
    // Settings and save states stay next to the game data, which is the only
    // writable place the app owns on modern Android.
    setenv("PS2_SETTINGS", (dir + "/game_settings.ini").c_str(), 1);
    // The Android build has no GSdx/PCSX2 process; force the internal wgpu
    // (Vulkan) renderer and skip the desktop backend probe.
    // Android uses the GPL GSdx backend (ARMSX2's arm64 Vulkan renderer) when
    // libgsrunner.so is installed; the internal WebGPU compute GS stays as the
    // fallback (set PS2_GS_BACKEND=webgpu in env.txt to force it).
    setenv("PS2_GS_BACKEND", "gsdx", 1);
    setenv("PS2_GS_RENDERER", "vulkan", 1);
    setenv("PS2_GPU_BACKEND", "vulkan", 1);
    // Default Android backend: GPL GSdx in its own :gs Service process.
    // env.txt can override with PS2_GS_MODE=inprocess or legacy.
    setenv("PS2_GS_MODE", "service", 0);
    setenv("PS2_APP_FILES_DIR", dir.c_str(), 1);
    if (internal && *internal) setenv("PS2_INTERNAL_FILES_DIR", internal, 1);
    // Optional tuning without rebuilding: KEY=VALUE per line (same variables
    // the desktop launcher can set, e.g. PS2_INTERNAL_SCALE=2).
    if (std::FILE *env = std::fopen((dir + "/env.txt").c_str(), "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, env)) {
            char *text = line;
            while (*text == ' ' || *text == '\t') ++text;
            if (*text == '#' || *text == ';' || *text == '\n' || *text == '\0') continue;
            char *eq = std::strchr(text, '=');
            if (!eq) continue;
            *eq = '\0';
            char *key = text;
            char *value = eq + 1;
            char *end = value + std::strlen(value);
            while (end > value && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
            char *key_end = key + std::strlen(key);
            while (key_end > key && (key_end[-1] == ' ' || key_end[-1] == '\t')) *--key_end = '\0';
            if (*key) setenv(key, value, 1);
        }
        std::fclose(env);
    }
    if (!exists(elf)) {
        std::fprintf(stderr,
                     "[android] game data missing\n"
                     "          push SLES_556.05 and jogo.iso to %s\n",
                     dir.c_str());
        return 1;
    }
    std::vector<std::string> storage;
    storage.push_back("naruto5");
    storage.push_back(elf);
    // The Android build always runs the NTSC timing (30 Hz logic / 60 Hz
    // fields), matching the Japanese version; the PAL ISO assets are retimed
    // by the 5/6 fallback or replaced by the optional NTSC CCS overlay.
    storage.push_back("--ntsc");
    storage.push_back("--window");
    if (exists(disc)) {
        storage.push_back("--disc");
        storage.push_back(disc);
        const std::string overlay = dir + "/ntsc_data";
        if (exists(overlay + "/DATA/NTSC_CCS.FLAG")) {
            storage.push_back("--disc-overlay");
            storage.push_back(overlay);
        }
    } else {
        std::fprintf(stderr, "[android] %s not found; booting without a disc\n", disc.c_str());
    }
    if (exists(patches)) {
        storage.push_back("--patches");
        storage.push_back(patches);
    }
    storage.push_back("--memcard");
    storage.push_back(memcard);
    if (const char *load_state = std::getenv("PS2_LOAD_STATE"); load_state && *load_state) {
        storage.push_back("--load-state");
        storage.push_back(load_state);
        std::fprintf(stderr, "[android] loading state %s\n", load_state);
    }
    std::vector<char *> av;
    av.reserve(storage.size() + 1);
    for (std::string &s : storage) av.push_back(s.data());
    av.push_back(nullptr);
    std::fprintf(stderr, "[android] booting %s (disc %s)\n", elf.c_str(),
                 exists(disc) ? disc.c_str() : "none");
    return app_main(static_cast<int>(av.size()) - 1, av.data());
}
#endif
