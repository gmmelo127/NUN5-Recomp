#include "ps2/disc.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <vector>

namespace ps2::disc {

namespace {

std::FILE *g_file = nullptr;
Reader g_reader;
Probe g_probe;
std::uint64_t g_size = 0;
std::uint32_t g_layer1 = 0;
std::map<std::string, Entry> g_index;

// Folder mode: the user can point --disc at an extracted ISO tree. Each file
// gets a synthetic LSN range so the game's sceCdSearchFile/sceCdRead keep
// working; read() serves the bytes from the real file. This lets the game's
// scripts/assets be edited on disk without rebuilding the ISO.
struct FolderFile {
    std::uint32_t start;
    std::uint32_t sectors;
    std::uint32_t size;
    std::string path;
};
std::vector<FolderFile> g_folder_files;
bool g_folder = false;

struct OverlayFile {
    std::uint32_t start;
    std::uint32_t sectors;
    std::uint32_t size;
    std::string path;
};
std::vector<OverlayFile> g_overlay_files;
std::string g_overlay_root;
std::string upper(std::string s);

void index_overlay() {
    g_overlay_files.clear();
    if (g_overlay_root.empty()) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(g_overlay_root, ec)) return;
    std::vector<std::pair<std::string, std::string>> files;
    for (fs::recursive_directory_iterator it(g_overlay_root, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (!it->is_regular_file(ec)) { ec.clear(); continue; }
        const fs::path &p = it->path();
        std::string rel = fs::relative(p, g_overlay_root, ec).generic_string();
        if (rel.empty() || ec) { ec.clear(); continue; }
        files.emplace_back(rel, p.string());
    }
    std::sort(files.begin(), files.end());
    std::uint32_t next = 0x10000000u;
    for (const auto &[rel, path] : files) {
        const std::uint64_t size = fs::file_size(path, ec);
        if (ec) { ec.clear(); continue; }
        const std::uint32_t sectors = static_cast<std::uint32_t>((size + kSector - 1) / kSector);
        g_overlay_files.push_back(OverlayFile{next, sectors, static_cast<std::uint32_t>(size), path});
        g_index[upper(rel)] = Entry{next, static_cast<std::uint32_t>(size), false};
        next += sectors + 0x1000u;
    }
    if (!g_overlay_files.empty())
        std::fprintf(stderr, "[disc] overlay %s: %zu file(s)\n", g_overlay_root.c_str(), g_overlay_files.size());
}

std::uint32_t u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

void walk(std::uint32_t base, std::uint32_t lba, std::uint32_t size, const std::string &prefix, int depth) {
    if (depth > 16) return;
    std::vector<std::uint8_t> data((size + kSector - 1) / kSector * kSector);
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return;
    std::size_t off = 0;
    while (off < size) {
        const std::uint8_t length = data[off];
        if (!length) {
            off = (off / kSector + 1) * kSector;
            continue;
        }
        const std::uint8_t *rec = &data[off];
        off += length;
        const std::uint8_t name_len = rec[32];
        std::string name(reinterpret_cast<const char *>(rec + 33), name_len);
        if (name_len == 1 && (name[0] == 0 || name[0] == 1)) continue;
        const auto semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        const std::string path = prefix + upper(name);
        const bool dir = rec[25] & 2;
        const Entry entry{base + u32(rec + 2), u32(rec + 10), dir};
        g_index[path] = entry;
        if (dir) walk(base, u32(rec + 2), u32(rec + 10), path + "/", depth + 1);
    }
}

void index_layer(std::uint32_t pvd_sector, std::uint32_t base) {
    std::uint8_t pvd[kSector];
    if (!read(pvd_sector, 1, pvd) || std::memcmp(pvd, "\x01" "CD001", 6) != 0) return;
    walk(base, u32(pvd + 158), u32(pvd + 166), "", 0);
}

}

bool open_folder(const std::string &root);

void set_overlay_root(const std::string &root) {
    g_overlay_root = root;
    g_overlay_files.clear();
}

bool open(const std::string &path) {
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) return open_folder(path);
    g_file = std::fopen(path.c_str(), "rb");
    if (!g_file) return false;
#if defined(_WIN32)
    _fseeki64(g_file, 0, SEEK_END);
    const std::uint64_t size = static_cast<std::uint64_t>(_ftelli64(g_file));
#else
    fseeko(g_file, 0, SEEK_END);
    const std::uint64_t size = static_cast<std::uint64_t>(ftello(g_file));
#endif
    std::FILE *file = g_file;
    return open(path, size, [file](std::uint64_t offset, void *out, std::size_t bytes) {
#if defined(_WIN32)
        _fseeki64(file, static_cast<long long>(offset), SEEK_SET);
#else
        fseeko(file, static_cast<off_t>(offset), SEEK_SET);
#endif
        return std::fread(out, 1, bytes, file);
    });
}

bool open(const std::string &name, std::uint64_t size, Reader reader, Probe probe) {
    g_folder = false;
    g_folder_files.clear();
    g_reader = std::move(reader);
    g_probe = std::move(probe);
    g_size = size;
    g_index.clear();
    index_layer(16, 0);
    std::uint8_t pvd[kSector];
    read(16, 1, pvd);
    const std::uint32_t layer0 = u32(pvd + 80);
    for (std::uint32_t s = layer0; s < layer0 + 64 && static_cast<std::uint64_t>(s) * kSector < g_size; ++s) {
        std::uint8_t probe[kSector];
        if (read(s, 1, probe) && std::memcmp(probe, "\x01" "CD001", 6) == 0) {
            g_layer1 = s - 16;
            index_layer(s, g_layer1);
            break;
        }
    }
    index_overlay();
    std::fprintf(stderr, "[disc] %s: %zu files, %llu sectors, layer 1 at %u\n", name.c_str(), g_index.size(),
                 static_cast<unsigned long long>(g_size / kSector), g_layer1);
    return true;
}

bool open_folder(const std::string &root) {
    namespace fs = std::filesystem;
    g_folder = true;
    g_folder_files.clear();
    g_index.clear();
    g_reader = nullptr;
    g_probe = nullptr;
    g_file = nullptr;
    g_layer1 = 0;
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> files;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) break;
        const fs::path &p = it->path();
        std::string rel = fs::relative(p, root, ec).generic_string();
        if (rel.empty() || ec) { ec.clear(); continue; }
        const std::string key = upper(rel);
        if (it->is_directory(ec)) {
            g_index[key] = Entry{0, 0, true};
        } else if (it->is_regular_file(ec)) {
            files.emplace_back(key, p.string());
        }
        ec.clear();
    }
    std::sort(files.begin(), files.end());
    std::uint64_t next = 0;
    for (const auto &[key, path] : files) {
        const std::uint64_t size = fs::file_size(path, ec);
        if (ec) { ec.clear(); continue; }
        const std::uint32_t sectors = static_cast<std::uint32_t>((size + kSector - 1) / kSector);
        g_index[key] = Entry{static_cast<std::uint32_t>(next), static_cast<std::uint32_t>(size), false};
        g_folder_files.push_back(FolderFile{static_cast<std::uint32_t>(next), sectors,
                                            static_cast<std::uint32_t>(size), path});
        next += sectors;
    }
    g_size = next * kSector;
    index_overlay();
    std::fprintf(stderr, "[disc] folder %s: %zu files, %llu sectors\n", root.c_str(), g_index.size(),
                 static_cast<unsigned long long>(next));
    return true;
}

bool is_open() { return g_folder || static_cast<bool>(g_reader); }

namespace {
std::uint64_t g_read_ns = 0, g_read_bytes = 0;
}

std::uint64_t read_ns() { return g_read_ns; }
std::uint64_t read_bytes() { return g_read_bytes; }

bool read(std::uint32_t sector, std::uint32_t count, void *out) {
    const std::size_t want = static_cast<std::size_t>(count) * kSector;
    if (!g_overlay_files.empty() && count) {
        bool hit = false;
        auto *dst = static_cast<std::uint8_t *>(out);
        for (const OverlayFile &o : g_overlay_files) {
            const std::uint64_t a = sector, b = static_cast<std::uint64_t>(sector) + count;
            const std::uint64_t lo = o.start, hi = static_cast<std::uint64_t>(o.start) + o.sectors;
            if (a >= hi || b <= lo) continue;
            hit = true;
            const std::uint64_t s0 = std::max(a, lo), s1 = std::min(b, hi);
            const std::size_t off = static_cast<std::size_t>(s0 - a) * kSector;
            const std::size_t bytes = static_cast<std::size_t>(s1 - s0) * kSector;
            std::memset(dst + off, 0, bytes);
            if (std::FILE *f = std::fopen(o.path.c_str(), "rb")) {
                const std::uint64_t foff = (s0 - lo) * kSector;
                const std::uint64_t fleft = o.size > foff ? o.size - foff : 0;
                const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, fleft));
#if defined(_WIN32)
                _fseeki64(f, static_cast<long long>(foff), SEEK_SET);
#else
                fseeko(f, static_cast<off_t>(foff), SEEK_SET);
#endif
                const std::size_t got = std::fread(dst + off, 1, take, f);
                g_read_bytes += got;
                std::fclose(f);
            }
        }
        if (hit) return true;
    }
    if (g_folder) {
        auto *dst = static_cast<std::uint8_t *>(out);
        std::memset(dst, 0, want);
        if (!count) return true;
        const std::uint64_t first = sector, last = first + count;
        auto it = std::upper_bound(g_folder_files.begin(), g_folder_files.end(), first,
                                   [](std::uint64_t v, const FolderFile &f) { return v < f.start; });
        if (it != g_folder_files.begin()) --it;
        const auto t0 = std::chrono::steady_clock::now();
        for (; it != g_folder_files.end() && it->start < last; ++it) {
            const std::uint64_t s0 = std::max<std::uint64_t>(first, it->start);
            const std::uint64_t s1 = std::min<std::uint64_t>(last, static_cast<std::uint64_t>(it->start) + it->sectors);
            if (s0 >= s1) continue;
            const std::size_t off = static_cast<std::size_t>(s0 - first) * kSector;
            const std::size_t bytes = static_cast<std::size_t>(s1 - s0) * kSector;
            if (std::FILE *f = std::fopen(it->path.c_str(), "rb")) {
#if defined(_WIN32)
                _fseeki64(f, static_cast<long long>((s0 - it->start) * kSector), SEEK_SET);
#else
                fseeko(f, static_cast<off_t>((s0 - it->start) * kSector), SEEK_SET);
#endif
                const std::size_t got = std::fread(dst + off, 1, bytes, f);
                g_read_bytes += got;
                std::fclose(f);
            }
        }
        g_read_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }
    if (!g_reader) return false;
    const auto t0 = std::chrono::steady_clock::now();
    const std::size_t got = g_reader(static_cast<std::uint64_t>(sector) * kSector, out, want);
    g_read_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    g_read_bytes += got;
    if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
    return got > 0 || !count;
}

bool ready(std::uint32_t sector, std::uint32_t count) {
    for (const OverlayFile &o : g_overlay_files) {
        const std::uint64_t a = sector, b = static_cast<std::uint64_t>(sector) + count;
        const std::uint64_t lo = o.start, hi = static_cast<std::uint64_t>(o.start) + o.sectors;
        if (a < hi && b > lo) return true;
    }
    if (g_folder) return true;
    return !g_probe || g_probe(static_cast<std::uint64_t>(sector) * kSector, static_cast<std::size_t>(count) * kSector);
}

std::optional<Entry> find(const std::string &raw) {
    std::string path = raw;
    const auto colon = path.find(':');
    if (colon != std::string::npos) path = path.substr(colon + 1);
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto semi = path.find(';');
    if (semi != std::string::npos) path = path.substr(0, semi);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    auto it = g_index.find(upper(path));
    if (it == g_index.end()) return std::nullopt;
    return it->second;
}

std::uint32_t layer1_start() { return g_layer1; }
std::uint64_t sector_count() { return g_size / kSector; }

}
