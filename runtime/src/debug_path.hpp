#pragma once

// Diagnostic output paths (PS2_*_DUMP / TRACE switches) default to a
// per-user temporary directory instead of a hard-coded developer path.
// Override with PS2_DEBUG_DIR=<directory>.

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace ps2::debug {

inline const std::string &directory() {
    static const std::string dir = [] {
        std::filesystem::path path;
        if (const char *env = std::getenv("PS2_DEBUG_DIR"); env && *env)
            path = env;
        else {
            std::error_code ec;
            path = std::filesystem::temp_directory_path(ec);
            if (ec || path.empty()) path = std::filesystem::current_path(ec);
            if (ec || path.empty()) path = ".";
            path /= "ps2-web-recomp";
        }
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        return path.string();
    }();
    return dir;
}

inline std::string path(const char *name) {
    return (std::filesystem::path(directory()) / name).string();
}

inline std::string pathf(const char *format, ...) {
    char name[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(name, sizeof name, format, args);
    va_end(args);
    return path(name);
}

} // namespace ps2::debug
