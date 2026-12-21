// PS2 single-save containers (.psu, .cbs, .max) -> PS2 Memory Card importer.
//
// The container decoders are written from the public format documentation
// (PSU directory entries, CodeBreaker CFU/RC4+zlib, Action Replay MAX
// Ps2PowerSave/LZARI) and the memory-card filesystem follows the public PS2
// Memory Card specification (512-byte pages, 1 KiB clusters, FAT, ECC).
// The resulting card is written in the ECC form used by the runtime
// (8,650,752 bytes); an existing raw 8 MiB card is accepted and converted.

#include "ps2/ps2save.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2::save {

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kPageData = 512;
constexpr std::uint32_t kSpareData = 16;
constexpr std::uint32_t kPageRaw = kPageData + kSpareData;
constexpr std::uint32_t kPagesPerCluster = 2;
constexpr std::uint32_t kPagesPerBlock = 16;
constexpr std::uint32_t kPages = 0x4000;
constexpr std::uint32_t kClusters = kPages / kPagesPerCluster;
constexpr std::uint32_t kClusterBytes = kPageData * kPagesPerCluster;
constexpr std::uint32_t kEntriesPerCluster = kClusterBytes / 4;
constexpr std::uint32_t kAllocOffset = 41;
constexpr std::uint32_t kAllocEnd = 8135;
constexpr std::uint32_t kGoodBlock2 = 1022;
constexpr std::size_t kRawCardBytes = static_cast<std::size_t>(kPageData) * kPages;
constexpr std::size_t kEccCardBytes = static_cast<std::size_t>(kPageRaw) * kPages;

constexpr std::uint16_t kModeRead = 0x0001;
constexpr std::uint16_t kModeWrite = 0x0002;
constexpr std::uint16_t kModeExecute = 0x0004;
constexpr std::uint16_t kModeFile = 0x0010;
constexpr std::uint16_t kModeDir = 0x0020;
constexpr std::uint16_t kMode0400 = 0x0400;
constexpr std::uint16_t kModeHidden = 0x2000;
constexpr std::uint16_t kModeExists = 0x8000;
constexpr std::uint16_t kModeDirDefault =
    static_cast<std::uint16_t>(kModeRead | kModeWrite | kModeExecute | kModeDir | kMode0400 | kModeExists);
constexpr std::uint16_t kModeFileDefault =
    static_cast<std::uint16_t>(kModeRead | kModeWrite | kModeExecute | kModeFile | kMode0400 | kModeExists);
constexpr std::uint16_t kModeDotDot = static_cast<std::uint16_t>(
    kModeWrite | kModeExecute | kModeDir | kMode0400 | kModeHidden | kModeExists);

constexpr std::uint32_t kFatAllocated = 0x80000000u;
constexpr std::uint32_t kFatEnd = 0xFFFFFFFFu;
constexpr std::uint32_t kFatEndFree = 0x7FFFFFFFu;
constexpr std::size_t kMaxInput = 64u << 20;
constexpr std::size_t kMaxSaveSize = 64u << 20;

std::uint16_t rd16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}
std::uint32_t rd32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
void wr16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}
void wr32(std::uint8_t *p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

std::string zstr(const std::uint8_t *p, std::size_t n) {
    std::size_t len = 0;
    while (len < n && p[len]) ++len;
    return std::string(reinterpret_cast<const char *>(p), len);
}

std::size_t round_up(std::size_t v, std::size_t align) { return (v + align - 1) & ~(align - 1); }

bool read_file(const std::string &path, Bytes &out) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long long size = std::ftell(f);
    if (size < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<std::size_t>(size));
    const bool ok = out.empty() || std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

bool write_file(const std::string &path, const void *data, std::size_t size) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = size == 0 || std::fwrite(data, 1, size, f) == size;
    if (std::fclose(f) != 0) return false;
    return ok;
}

// ---------------------------------------------------------------------------
// PS2 memory card date (sceMcStDateTime, 8 bytes)

struct McTime {
    std::uint8_t sec = 0, min = 0, hour = 0, day = 1, month = 1;
    std::uint16_t year = 2000;
};

McTime now_time() {
    const std::time_t t = std::time(nullptr) + 9 * 3600; // PS2 clock is JST
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    McTime r;
    r.sec = static_cast<std::uint8_t>(std::clamp(tm.tm_sec, 0, 59));
    r.min = static_cast<std::uint8_t>(std::clamp(tm.tm_min, 0, 59));
    r.hour = static_cast<std::uint8_t>(std::clamp(tm.tm_hour, 0, 23));
    r.day = static_cast<std::uint8_t>(std::clamp(tm.tm_mday, 1, 31));
    r.month = static_cast<std::uint8_t>(std::clamp(tm.tm_mon + 1, 1, 12));
    r.year = static_cast<std::uint16_t>(std::clamp(tm.tm_year + 1900, 1990, 9999));
    return r;
}

bool valid_time(const McTime &t) {
    return t.year >= 1994 && t.year <= 2200 && t.month >= 1 && t.month <= 12 && t.day >= 1 && t.day <= 31 &&
           t.hour < 24 && t.min < 60 && t.sec < 60;
}

void pack_time(std::uint8_t *p, const McTime &t) {
    p[0] = 0;
    p[1] = t.sec;
    p[2] = t.min;
    p[3] = t.hour;
    p[4] = t.day;
    p[5] = t.month;
    wr16(p + 6, t.year);
}

McTime unpack_time(const std::uint8_t *p) {
    McTime t;
    t.sec = p[1];
    t.min = p[2];
    t.hour = p[3];
    t.day = p[4];
    t.month = p[5];
    t.year = rd16(p + 6);
    return t;
}

bool is_dir_mode(std::uint16_t m) { return (m & (kModeFile | kModeDir | kModeExists)) == (kModeDir | kModeExists); }
bool is_file_mode(std::uint16_t m) { return (m & (kModeFile | kModeDir | kModeExists)) == (kModeFile | kModeExists); }
std::uint16_t norm_dir_mode(std::uint16_t m) { return is_dir_mode(m) ? m : kModeDirDefault; }
std::uint16_t norm_file_mode(std::uint16_t m) { return is_file_mode(m) ? m : kModeFileDefault; }

bool clean_name(const std::string &raw, std::string &out) {
    std::size_t n = raw.size();
    if (n > 31) n = 31;
    out = raw.substr(0, n);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\0')) out.pop_back();
    if (out.empty() || out == "." || out == "..") return false;
    for (unsigned char c : out) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Save containers

struct SaveFile {
    std::string name;
    Bytes data;
    std::uint16_t mode = kModeFileDefault;
    McTime created, modified;
};

struct SaveFolder {
    std::string name;
    std::uint16_t mode = kModeDirDefault;
    McTime created, modified;
    std::vector<SaveFile> files;
};

void fix_times(McTime &created, McTime &modified) {
    const McTime now = now_time();
    if (!valid_time(created)) created = now;
    if (!valid_time(modified)) modified = created;
}

bool validate_folder(SaveFolder &f, std::string &error) {
    if (!clean_name(f.name, f.name)) {
        error = "nome do save inválido";
        return false;
    }
    if (f.files.empty()) {
        error = "save sem arquivos";
        return false;
    }
    if (f.files.size() > 2000) {
        error = "save com arquivos demais";
        return false;
    }
    std::size_t total = 0;
    for (SaveFile &file : f.files) {
        if (!clean_name(file.name, file.name)) {
            error = "nome de arquivo inválido no save";
            return false;
        }
        if (file.data.size() > kMaxSaveSize || total + file.data.size() > kMaxSaveSize) {
            error = "save grande demais";
            return false;
        }
        total += file.data.size();
        fix_times(file.created, file.modified);
    }
    f.mode = norm_dir_mode(f.mode);
    fix_times(f.created, f.modified);
    return true;
}

// ---- PSU (EMS / mymc / uLaunchELF) ---------------------------------------

bool parse_psu(const Bytes &in, SaveFolder &folder, std::string &error) {
    if (in.size() < kPageData * 3) return false;
    const std::uint8_t *dir = in.data();
    const std::uint16_t dir_mode = rd16(dir);
    if (!is_dir_mode(dir_mode)) return false;
    const std::string dot = zstr(in.data() + kPageData + 64, 32);
    const std::string dotdot = zstr(in.data() + kPageData * 2 + 64, 32);
    if (dot != "." || dotdot != "..") return false;
    if (!is_dir_mode(rd16(in.data() + kPageData)) || !is_dir_mode(rd16(in.data() + kPageData * 2))) return false;
    const std::uint32_t entries = rd32(dir + 4);
    if (entries < 3 || entries > 2000) {
        error = "PSU inválido (contagem de arquivos)";
        return false;
    }
    std::string name = zstr(dir + 64, 32);
    if (!clean_name(name, folder.name)) {
        error = "PSU com nome de save inválido";
        return false;
    }
    folder.mode = norm_dir_mode(dir_mode);
    folder.created = unpack_time(dir + 8);
    folder.modified = unpack_time(dir + 24);
    const std::uint32_t files = entries - 2;
    std::size_t pos = kPageData * 3;
    for (std::uint32_t i = 0; i < files; ++i) {
        if (pos + kPageData > in.size()) {
            error = "PSU truncado";
            return false;
        }
        const std::uint8_t *ent = in.data() + pos;
        const std::uint16_t mode = rd16(ent);
        const std::uint32_t len = rd32(ent + 4);
        if (!is_file_mode(mode)) {
            error = "PSU contém subpasta ou entrada inválida";
            return false;
        }
        SaveFile file;
        const std::string raw_name = zstr(ent + 64, 32);
        if (!clean_name(raw_name, file.name)) {
            error = "PSU com nome de arquivo inválido";
            return false;
        }
        pos += kPageData;
        if (len > in.size() - pos) {
            error = "PSU truncado no arquivo";
            return false;
        }
        file.data.assign(in.begin() + static_cast<std::ptrdiff_t>(pos),
                         in.begin() + static_cast<std::ptrdiff_t>(pos + len));
        pos += len;
        const std::size_t pad = round_up(len, 1024) - len;
        if (pad > in.size() - pos) {
            error = "PSU truncado no preenchimento";
            return false;
        }
        pos += pad;
        file.mode = norm_file_mode(mode);
        file.created = unpack_time(ent + 8);
        file.modified = unpack_time(ent + 24);
        folder.files.push_back(std::move(file));
    }
    return validate_folder(folder, error);
}

// ---- LZARI (Action Replay MAX) -------------------------------------------

class LzariDecoder {
public:
    static bool decode(const std::uint8_t *data, std::size_t size, Bytes &out, std::string &error) {
        if (size < 4) {
            error = "MAX truncado";
            return false;
        }
        LzariDecoder d(data + 4, size - 4);
        const std::uint32_t text_size = rd32(data);
        if (text_size == 0 || text_size > kMaxSaveSize) {
            error = "MAX com tamanho inválido";
            return false;
        }
        d.text_size_ = text_size;
        d.init_model();
        d.start_decode();
        d.reset_history();
        out.clear();
        out.reserve(text_size);
        std::uint32_t count = 0;
        while (count < text_size) {
            if (d.past_end_ > 8) break;
            const int c = d.decode_char();
            if (c < 0) {
                error = "MAX corrompido";
                return false;
            }
            if (c < 256) {
                out.push_back(static_cast<std::uint8_t>(c));
                d.history_[d.r_++ & (kN - 1)] = static_cast<std::uint8_t>(c);
                ++count;
            } else {
                const int pos = d.decode_position();
                const int len = c - 255 + kThreshold;
                int src = (d.r_ - pos - 1) & (kN - 1);
                for (int k = 0; k < len && count < text_size; ++k) {
                    const std::uint8_t ch = d.history_[(src + k) & (kN - 1)];
                    out.push_back(ch);
                    d.history_[d.r_++ & (kN - 1)] = ch;
                    ++count;
                }
            }
        }
        if (out.size() != text_size) {
            error = "MAX corrompido ou truncado";
            return false;
        }
        return true;
    }

private:
    static constexpr int kN = 4096;
    static constexpr int kF = 60;
    static constexpr int kThreshold = 2;
    static constexpr int kM = 15;
    static constexpr std::uint32_t kQ1 = 1u << kM;
    static constexpr std::uint32_t kQ2 = 2 * kQ1;
    static constexpr std::uint32_t kQ3 = 3 * kQ1;
    static constexpr std::uint32_t kQ4 = 4 * kQ1;
    static constexpr std::uint32_t kMaxCum = kQ1 - 1;
    static constexpr int kNumChar = 256 - kThreshold + kF;

    const std::uint8_t *in_;
    std::size_t in_size_;
    std::size_t in_pos_ = 0;
    std::uint32_t text_size_ = 0;
    std::uint32_t bit_buffer_ = 0;
    std::uint32_t bit_mask_ = 0;
    int past_end_ = 0;

    std::uint64_t low_ = 0, high_ = kQ4, value_ = 0;
    std::array<std::uint32_t, kNumChar + 1> sym_freq_{};
    std::array<std::uint32_t, kNumChar + 1> sym_cum_{};
    std::array<std::uint32_t, kN + 1> position_cum_{};
    std::array<int, kNumChar> char_to_sym_{};
    std::array<int, kNumChar + 1> sym_to_char_{};
    std::array<std::uint8_t, kN + kF - 1> history_{};
    int r_ = kN - kF;

    LzariDecoder(const std::uint8_t *data, std::size_t size) : in_(data), in_size_(size) {}

    int get_bit() {
        if ((bit_mask_ >>= 1) == 0) {
            int c = 0;
            if (in_pos_ < in_size_) c = in_[in_pos_++];
            else ++past_end_;
            bit_buffer_ = static_cast<std::uint32_t>(c);
            bit_mask_ = 128;
        }
        return (bit_buffer_ & bit_mask_) != 0 ? 1 : 0;
    }

    void init_model() {
        sym_cum_[kNumChar] = 0;
        for (int sym = kNumChar; sym >= 1; --sym) {
            const int ch = sym - 1;
            char_to_sym_[static_cast<std::size_t>(ch)] = sym;
            sym_to_char_[static_cast<std::size_t>(sym)] = ch;
            sym_freq_[static_cast<std::size_t>(sym)] = 1;
            sym_cum_[static_cast<std::size_t>(sym - 1)] =
                sym_cum_[static_cast<std::size_t>(sym)] + sym_freq_[static_cast<std::size_t>(sym)];
        }
        sym_freq_[0] = 0;
        position_cum_[kN] = 0;
        for (int i = kN; i >= 1; --i)
            position_cum_[static_cast<std::size_t>(i - 1)] =
                position_cum_[static_cast<std::size_t>(i)] + static_cast<std::uint32_t>(10000 / (i + 200));
    }

    void update_model(int sym) {
        auto &freq = sym_freq_;
        auto &cum = sym_cum_;
        if (cum[0] >= kMaxCum) {
            std::uint32_t c = 0;
            for (int i = kNumChar; i > 0; --i) {
                cum[static_cast<std::size_t>(i)] = c;
                freq[static_cast<std::size_t>(i)] = (freq[static_cast<std::size_t>(i)] + 1) >> 1;
                c += freq[static_cast<std::size_t>(i)];
            }
            cum[0] = c;
        }
        int i = sym;
        while (i > 0 && freq[static_cast<std::size_t>(i)] == freq[static_cast<std::size_t>(i - 1)]) --i;
        if (i < sym) {
            const int ch_i = sym_to_char_[static_cast<std::size_t>(i)];
            const int ch_sym = sym_to_char_[static_cast<std::size_t>(sym)];
            sym_to_char_[static_cast<std::size_t>(i)] = ch_sym;
            sym_to_char_[static_cast<std::size_t>(sym)] = ch_i;
            char_to_sym_[static_cast<std::size_t>(ch_i)] = sym;
            char_to_sym_[static_cast<std::size_t>(ch_sym)] = i;
        }
        ++freq[static_cast<std::size_t>(i)];
        while (--i >= 0) ++cum[static_cast<std::size_t>(i)];
    }

    void start_decode() {
        for (int i = 0; i < kM + 2; ++i) value_ = 2 * value_ + static_cast<std::uint64_t>(get_bit());
    }

    void reset_history() {
        std::fill(history_.begin(), history_.end(), 0);
        for (int i = 0; i < kN - kF; ++i) history_[static_cast<std::size_t>(i)] = ' ';
        r_ = kN - kF;
    }

    int binary_search_sym(std::uint32_t x) const {
        int i = 1, j = kNumChar;
        while (i < j) {
            const int k = (i + j) / 2;
            if (sym_cum_[static_cast<std::size_t>(k)] > x) i = k + 1;
            else j = k;
        }
        return i;
    }

    int binary_search_pos(std::uint32_t x) const {
        int i = 1, j = kN;
        while (i < j) {
            const int k = (i + j) / 2;
            if (position_cum_[static_cast<std::size_t>(k)] > x) i = k + 1;
            else j = k;
        }
        return i - 1;
    }

    int decode_char() {
        const std::uint64_t range = high_ - low_;
        if (!range) return -1;
        const std::uint32_t total = sym_cum_[0];
        const std::uint64_t num = (value_ - low_ + 1) * total - 1;
        const int sym = binary_search_sym(static_cast<std::uint32_t>(num / range));
        high_ = low_ + (range * sym_cum_[static_cast<std::size_t>(sym - 1)]) / total;
        low_ += (range * sym_cum_[static_cast<std::size_t>(sym)]) / total;
        for (;;) {
            if (low_ >= kQ2) {
                value_ -= kQ2;
                low_ -= kQ2;
                high_ -= kQ2;
            } else if (low_ >= kQ1 && high_ <= kQ3) {
                value_ -= kQ1;
                low_ -= kQ1;
                high_ -= kQ1;
            } else if (high_ > kQ2) {
                break;
            }
            low_ += low_;
            high_ += high_;
            value_ = 2 * value_ + static_cast<std::uint64_t>(get_bit());
        }
        const int ch = sym_to_char_[static_cast<std::size_t>(sym)];
        update_model(sym);
        return ch;
    }

    int decode_position() {
        const std::uint64_t range = high_ - low_;
        const std::uint32_t total = position_cum_[0];
        const std::uint64_t num = (value_ - low_ + 1) * total - 1;
        const int pos = binary_search_pos(static_cast<std::uint32_t>(num / range));
        high_ = low_ + (range * position_cum_[static_cast<std::size_t>(pos)]) / total;
        low_ += (range * position_cum_[static_cast<std::size_t>(pos + 1)]) / total;
        for (;;) {
            if (low_ >= kQ2) {
                value_ -= kQ2;
                low_ -= kQ2;
                high_ -= kQ2;
            } else if (low_ >= kQ1 && high_ <= kQ3) {
                value_ -= kQ1;
                low_ -= kQ1;
                high_ -= kQ1;
            } else if (high_ > kQ2) {
                break;
            }
            low_ += low_;
            high_ += high_;
            value_ = 2 * value_ + static_cast<std::uint64_t>(get_bit());
        }
        return pos;
    }
};

bool parse_max(const Bytes &in, SaveFolder &folder, std::string &error) {
    if (in.size() < 92) return false;
    if (std::memcmp(in.data(), "Ps2PowerSave", 12) != 0) return false;
    const std::uint32_t crc_stored = rd32(in.data() + 12);
    if (crc_stored != 0) {
        std::uint32_t crc = static_cast<std::uint32_t>(crc32(0L, Z_NULL, 0));
        const std::size_t first = std::min<std::size_t>(12, in.size());
        crc = static_cast<std::uint32_t>(crc32(crc, in.data(), static_cast<uInt>(first)));
        const std::uint8_t zeros[4] = {};
        if (12 < in.size()) crc = static_cast<std::uint32_t>(crc32(crc, zeros, 4));
        if (16 < in.size())
            crc = static_cast<std::uint32_t>(
                crc32(crc, in.data() + 16, static_cast<uInt>(in.size() - 16)));
        if (crc != crc_stored) {
            error = "MAX corrompido (CRC não confere)";
            return false;
        }
    }
    const std::string raw_name = zstr(in.data() + 16, 32);
    if (!clean_name(raw_name, folder.name)) {
        error = "MAX com nome de save inválido";
        return false;
    }
    const std::uint32_t num_files = rd32(in.data() + 84);
    if (num_files == 0 || num_files > 2000) {
        error = "MAX com contagem de arquivos inválida";
        return false;
    }
    Bytes decompressed;
    if (!LzariDecoder::decode(in.data() + 88, in.size() - 88, decompressed, error)) return false;
    std::size_t off = 0;
    for (std::uint32_t i = 0; i < num_files; ++i) {
        if (off + 36 > decompressed.size()) {
            error = "MAX truncado";
            return false;
        }
        const std::uint32_t len = rd32(decompressed.data() + off);
        SaveFile file;
        const std::string raw_file = zstr(decompressed.data() + off + 4, 32);
        if (!clean_name(raw_file, file.name)) {
            error = "MAX com nome de arquivo inválido";
            return false;
        }
        off += 36;
        if (len > decompressed.size() - off) {
            error = "MAX truncado no arquivo";
            return false;
        }
        file.data.assign(decompressed.begin() + static_cast<std::ptrdiff_t>(off),
                         decompressed.begin() + static_cast<std::ptrdiff_t>(off + len));
        file.mode = kModeFileDefault;
        file.created = file.modified = now_time();
        off = std::min(decompressed.size(), round_up(off + len + 8, 16) - 8);
        folder.files.push_back(std::move(file));
    }
    folder.mode = kModeDirDefault;
    folder.created = folder.modified = now_time();
    return validate_folder(folder, error);
}

// ---- CBS (CodeBreaker) ---------------------------------------------------

const std::uint8_t kCbsPermutation[256] = {
    0x5f, 0x1f, 0x85, 0x6f, 0x31, 0xaa, 0x3b, 0x18, 0x21, 0xb9, 0xce, 0x1c, 0x07, 0x4c, 0x9c, 0xb4,
    0x81, 0xb8, 0xef, 0x98, 0x59, 0xae, 0xf9, 0x26, 0xe3, 0x80, 0xa3, 0x29, 0x2d, 0x73, 0x51, 0x62,
    0x7c, 0x64, 0x46, 0xf4, 0x34, 0x1a, 0xf6, 0xe1, 0xba, 0x3a, 0x0d, 0x82, 0x79, 0x0a, 0x5c, 0x16,
    0x71, 0x49, 0x8e, 0xac, 0x8c, 0x9f, 0x35, 0x19, 0x45, 0x94, 0x3f, 0x56, 0x0c, 0x91, 0x00, 0x0b,
    0xd7, 0xb0, 0xdd, 0x39, 0x66, 0xa1, 0x76, 0x52, 0x13, 0x57, 0xf3, 0xbb, 0x4e, 0xe5, 0xdc, 0xf0,
    0x65, 0x84, 0xb2, 0xd6, 0xdf, 0x15, 0x3c, 0x63, 0x1d, 0x89, 0x14, 0xbd, 0xd2, 0x36, 0xfe, 0xb1,
    0xca, 0x8b, 0xa4, 0xc6, 0x9e, 0x67, 0x47, 0x37, 0x42, 0x6d, 0x6a, 0x03, 0x92, 0x70, 0x05, 0x7d,
    0x96, 0x2f, 0x40, 0x90, 0xc4, 0xf1, 0x3e, 0x3d, 0x01, 0xf7, 0x68, 0x1e, 0xc3, 0xfc, 0x72, 0xb5,
    0x54, 0xcf, 0xe7, 0x41, 0xe4, 0x4d, 0x83, 0x55, 0x12, 0x22, 0x09, 0x78, 0xfa, 0xde, 0xa7, 0x06,
    0x08, 0x23, 0xbf, 0x0f, 0xcc, 0xc1, 0x97, 0x61, 0xc5, 0x4a, 0xe6, 0xa0, 0x11, 0xc2, 0xea, 0x74,
    0x02, 0x87, 0xd5, 0xd1, 0x9d, 0xb7, 0x7e, 0x38, 0x60, 0x53, 0x95, 0x8d, 0x25, 0x77, 0x10, 0x5e,
    0x9b, 0x7f, 0xd8, 0x6e, 0xda, 0xa2, 0x2e, 0x20, 0x4f, 0xcd, 0x8f, 0xcb, 0xbe, 0x5a, 0xe0, 0xed,
    0x2c, 0x9a, 0xd4, 0xe2, 0xaf, 0xd0, 0xa9, 0xe8, 0xad, 0x7a, 0xbc, 0xa8, 0xf2, 0xee, 0xeb, 0xf5,
    0xa6, 0x99, 0x28, 0x24, 0x6c, 0x2b, 0x75, 0x5d, 0xf8, 0xd3, 0x86, 0x17, 0xfb, 0xc0, 0x7b, 0xb3,
    0x58, 0xdb, 0xc7, 0x4b, 0xff, 0x04, 0x50, 0xe9, 0x88, 0x69, 0xc9, 0x2a, 0xab, 0xfd, 0x5b, 0x1b,
    0x8a, 0xd9, 0xec, 0x27, 0x44, 0x0e, 0x33, 0xc8, 0x6b, 0x93, 0x32, 0x48, 0xb6, 0x30, 0x43, 0xa5};

void cbs_crypt(Bytes &data, std::size_t offset) {
    std::uint8_t s[256];
    std::memcpy(s, kCbsPermutation, sizeof s);
    std::uint8_t i = 0, j = 0;
    for (std::size_t k = offset; k < data.size(); ++k) {
        i = static_cast<std::uint8_t>(i + 1);
        j = static_cast<std::uint8_t>(j + s[i]);
        std::swap(s[i], s[j]);
        data[k] ^= s[static_cast<std::uint8_t>(s[i] + s[j])];
    }
}

bool zlib_inflate(const std::uint8_t *data, std::size_t size, Bytes &out, std::size_t max_out, std::string &error) {
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        error = "zlib indisponível";
        return false;
    }
    zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(data));
    zs.avail_in = static_cast<uInt>(std::min<std::size_t>(size, 0x7FFFFFFFu));
    std::size_t fed = static_cast<std::size_t>(zs.avail_in);
    out.clear();
    std::array<std::uint8_t, 65536> chunk{};
    int ret = Z_OK;
    while (ret == Z_OK) {
        if (zs.avail_in == 0 && fed < size) {
            const std::size_t n = std::min<std::size_t>(size - fed, 0x7FFFFFFFu);
            zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(data + fed));
            zs.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        zs.next_out = chunk.data();
        zs.avail_out = static_cast<uInt>(chunk.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        const std::size_t got = chunk.size() - zs.avail_out;
        if (got) {
            if (out.size() + got > max_out) {
                inflateEnd(&zs);
                error = "save descompactado grande demais";
                return false;
            }
            out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
        }
        if (ret == Z_BUF_ERROR && zs.avail_in == 0 && fed >= size) break;
    }
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) {
        error = "CBS corrompido (zlib)";
        return false;
    }
    return true;
}

bool parse_cbs(const Bytes &in, SaveFolder &folder, std::string &error) {
    if (in.size() < 92) return false;
    if (std::memcmp(in.data(), "CFU\0", 4) != 0) return false;
    std::uint32_t header_len = rd32(in.data() + 8);
    if (header_len < 92 || header_len > in.size()) header_len = 0x128u;
    if (header_len < 92 || header_len > in.size()) {
        error = "CBS com cabeçalho inválido";
        return false;
    }
    const std::string raw_name = zstr(in.data() + 20, 32);
    if (!clean_name(raw_name, folder.name)) {
        error = "CBS com nome de save inválido";
        return false;
    }
    folder.created = unpack_time(in.data() + 52);
    folder.modified = unpack_time(in.data() + 60);
    std::uint32_t mode = rd32(in.data() + 72);
    if (!is_dir_mode(static_cast<std::uint16_t>(mode))) {
        const std::uint32_t alt = rd32(in.data() + 76);
        if (is_dir_mode(static_cast<std::uint16_t>(alt))) mode = alt;
    }
    folder.mode = norm_dir_mode(static_cast<std::uint16_t>(mode));
    fix_times(folder.created, folder.modified);

    Bytes encrypted(in.begin() + static_cast<std::ptrdiff_t>(header_len), in.end());
    cbs_crypt(encrypted, 0);
    Bytes decompressed;
    if (!zlib_inflate(encrypted.data(), encrypted.size(), decompressed, kMaxSaveSize, error)) return false;

    std::size_t off = 0;
    while (off < decompressed.size()) {
        if (decompressed.size() - off < 64) {
            bool trailing_zero = true;
            for (std::size_t k = off; k < decompressed.size(); ++k)
                if (decompressed[k] != 0 && decompressed[k] != 0xFF) trailing_zero = false;
            if (trailing_zero) break;
            error = "CBS truncado";
            return false;
        }
        const std::uint8_t *ent = decompressed.data() + off;
        SaveFile file;
        const std::uint16_t mode_f = static_cast<std::uint16_t>(rd32(ent + 20) & 0xFFFFu);
        const std::uint32_t len = rd32(ent + 16);
        const std::string raw_file = zstr(ent + 32, 32);
        if (!clean_name(raw_file, file.name)) {
            error = "CBS com nome de arquivo inválido";
            return false;
        }
        off += 64;
        if (len > decompressed.size() - off) {
            error = "CBS truncado no arquivo";
            return false;
        }
        file.data.assign(decompressed.begin() + static_cast<std::ptrdiff_t>(off),
                         decompressed.begin() + static_cast<std::ptrdiff_t>(off + len));
        off += len;
        file.mode = norm_file_mode(mode_f);
        file.created = unpack_time(ent);
        file.modified = unpack_time(ent + 8);
        folder.files.push_back(std::move(file));
    }
    return validate_folder(folder, error);
}

bool parse_save(const Bytes &in, SaveFolder &folder, std::string &error) {
    if (in.size() < 4) {
        error = "arquivo muito pequeno";
        return false;
    }
    if (std::memcmp(in.data(), "CFU\0", 4) == 0) {
        if (!parse_cbs(in, folder, error)) return false;
    } else if (in.size() >= 12 && std::memcmp(in.data(), "Ps2PowerSave", 12) == 0) {
        if (!parse_max(in, folder, error)) return false;
    } else if (!parse_psu(in, folder, error)) {
        if (error.empty()) error = "formato não reconhecido (use .psu, .cbs ou .max)";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// PS2 Memory Card filesystem and ECC

std::uint8_t parity8(std::uint8_t a) {
    a ^= static_cast<std::uint8_t>(a >> 1);
    a ^= static_cast<std::uint8_t>(a >> 2);
    a ^= static_cast<std::uint8_t>(a >> 4);
    return a & 1u;
}

void ecc128(const std::uint8_t *s, std::uint8_t *out) {
    static const auto tables = [] {
        std::array<std::array<std::uint8_t, 256>, 2> t{};
        const std::uint8_t masks[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
        for (int b = 0; b < 256; ++b) {
            t[0][b] = parity8(static_cast<std::uint8_t>(b));
            std::uint8_t mask = 0;
            for (int i = 0; i < 7; ++i)
                mask |= static_cast<std::uint8_t>(t[0][b & masks[i]] << i);
            t[1][b] = mask;
        }
        return t;
    }();
    std::uint8_t column = 0x77, line0 = 0x7F, line1 = 0x7F;
    for (int i = 0; i < 128; ++i) {
        const std::uint8_t b = s[i];
        column ^= tables[1][b];
        if (tables[0][b]) {
            line0 ^= static_cast<std::uint8_t>((~i) & 0x7F);
            line1 ^= static_cast<std::uint8_t>(i);
        }
    }
    out[0] = column;
    out[1] = static_cast<std::uint8_t>(line0 & 0x7F);
    out[2] = line1;
}

struct Dirent {
    std::uint16_t mode = 0;
    std::uint32_t length = 0;
    std::uint32_t cluster = 0;
    std::uint32_t parent = 0;
    std::uint32_t attr = 0;
    McTime created, modified;
    std::string name;
};

class MemoryCard {
public:
    Bytes raw;

    bool format_blank() {
        raw.assign(kRawCardBytes, 0);
        std::uint8_t sb[kPageData] = {};
        static const char magic[] = "Sony PS2 Memory Card Format ";
        std::memcpy(sb, magic, 28);
        std::memcpy(sb + 28, "1.2.0.0", 7);
        wr16(sb + 0x28, kPageData);
        wr16(sb + 0x2A, kPagesPerCluster);
        wr16(sb + 0x2C, kPagesPerBlock);
        wr16(sb + 0x2E, 0xFF00);
        wr32(sb + 0x30, kClusters);
        wr32(sb + 0x34, kAllocOffset);
        wr32(sb + 0x38, kAllocEnd);
        wr32(sb + 0x3C, 0);
        wr32(sb + 0x40, kPages / kPagesPerBlock - 1);
        wr32(sb + 0x44, kGoodBlock2);
        for (int i = 0; i < 32; ++i) wr32(sb + 0x50 + i * 4, i == 0 ? 8u : 0u);
        for (int i = 0; i < 32; ++i) wr32(sb + 0xD0 + i * 4, 0xFFFFFFFFu);
        sb[0x150] = 2;
        sb[0x151] = 0x2B;
        std::memcpy(raw.data(), sb, kPageData);

        std::uint8_t cluster[kClusterBytes];
        std::memset(cluster, 0xFF, sizeof cluster);
        for (int i = 0; i < 32; ++i) wr32(cluster + i * 4, static_cast<std::uint32_t>(9 + i));
        cluster_write_phys(8, cluster);

        for (std::uint32_t c = 9; c < 41; ++c) {
            for (int j = 0; j < static_cast<int>(kEntriesPerCluster); ++j) {
                const std::uint32_t n = (c - 9) * kEntriesPerCluster + static_cast<std::uint32_t>(j);
                wr32(cluster + j * 4, (n == 0 || n >= kAllocEnd) ? 0xFFFFFFFFu : 0x7FFFFFFFu);
            }
            cluster_write_phys(c, cluster);
        }

        std::memset(cluster, 0, sizeof cluster);
        Dirent dot;
        dot.mode = kModeDirDefault;
        dot.length = 2;
        dot.name = ".";
        dot.created = dot.modified = now_time();
        dirent_pack(cluster, dot);
        Dirent dotdot;
        dotdot.mode = kModeDotDot;
        dotdot.name = "..";
        dotdot.created = dotdot.modified = dot.created;
        dirent_pack(cluster + kPageData, dotdot);
        cluster_write_phys(kAllocOffset, cluster);

        std::memset(raw.data() + static_cast<std::size_t>(kGoodBlock2) * kPagesPerBlock * kPageData, 0xFF,
                    static_cast<std::size_t>(kPagesPerBlock) * kPageData);
        parse_superblock();
        return true;
    }

    bool load(const std::string &path, std::string &error, bool &existed) {
        existed = false;
        Bytes file;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            if (!format_blank()) {
                error = "não foi possível formatar o memory card";
                return false;
            }
            return true;
        }
        existed = true;
        if (!read_file(path, file)) {
            error = "não foi possível ler o memory card";
            return false;
        }
        if (file.empty()) {
            existed = false;
            if (!format_blank()) {
                error = "não foi possível formatar o memory card";
                return false;
            }
            return true;
        }
        if (file.size() == kRawCardBytes) {
            raw = std::move(file);
        } else if (file.size() == kEccCardBytes) {
            raw.assign(kRawCardBytes, 0);
            for (std::uint32_t p = 0; p < kPages; ++p) {
                std::memcpy(raw.data() + static_cast<std::size_t>(p) * kPageData,
                            file.data() + static_cast<std::size_t>(p) * kPageRaw, kPageData);
            }
        } else {
            error = "memory card inválido (esperado imagem de 8 MiB)";
            return false;
        }
        if (!parse_superblock()) {
            error = "memory card inválido (superbloco)";
            return false;
        }
        Dirent root;
        if (!dir_read(root_cluster_, 0, root) || !is_dir_mode(root.mode) || root.name != ".") {
            error = "memory card inválido (diretório raiz)";
            return false;
        }
        return true;
    }

    bool write(const std::string &path, bool existed, std::string &error) const {
        if (existed) {
            Bytes old;
            const std::string backup = path + ".bak";
            std::error_code ec;
            if (read_file(path, old) && !std::filesystem::exists(backup, ec)) {
                if (!write_file(backup, old.data(), old.size())) {
                    // Backup failure is not fatal; the new card is still written.
                }
            }
        }
        Bytes ecc(kEccCardBytes, 0);
        for (std::uint32_t p = 0; p < kPages; ++p) {
            std::uint8_t *dst = ecc.data() + static_cast<std::size_t>(p) * kPageRaw;
            const std::uint8_t *src = raw.data() + static_cast<std::size_t>(p) * kPageData;
            std::memcpy(dst, src, kPageData);
            for (int i = 0; i < 4; ++i) ecc128(dst + i * 128, dst + kPageData + i * 3);
            std::memset(dst + kPageData + 12, 0, 4);
        }
        const std::string tmp = path + ".tmp";
        if (!write_file(tmp, ecc.data(), ecc.size())) {
            error = "não foi possível gravar o memory card";
            std::remove(tmp.c_str());
            return false;
        }
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::remove(path, ec);
#endif
        if (std::rename(tmp.c_str(), path.c_str()) != 0) {
            std::remove(tmp.c_str());
            error = "não foi possível substituir o memory card";
            return false;
        }
        return true;
    }

    bool import_save(const SaveFolder &folder, bool &replaced, std::string &error, std::string &name_out) {
        replaced = false;
        name_out = folder.name;
        Dirent root;
        if (!dir_read(root_cluster_, 0, root) || !is_dir_mode(root.mode)) {
            error = "memory card inválido (raiz)";
            return false;
        }
        const std::uint32_t root_count = root.length;
        if (root_count < 2 || root_count > 2048) {
            error = "memory card inválido (tamanho da raiz)";
            return false;
        }

        // Remove any existing save with the same directory name.
        for (std::uint32_t i = 2; i < root_count; ++i) {
            Dirent ent;
            if (!dir_read(root_cluster_, i, ent)) {
                error = "memory card corrompido (diretório raiz)";
                return false;
            }
            if (!(ent.mode & kModeExists) || ent.name != folder.name) continue;
            if (is_dir_mode(ent.mode)) {
                if (ent.length >= 2 && ent.length <= 2048) {
                    for (std::uint32_t j = 2; j < ent.length; ++j) {
                        Dirent child;
                        if (!dir_read(ent.cluster, j, child)) {
                            error = "memory card corrompido (save existente)";
                            return false;
                        }
                        if ((child.mode & kModeExists) && is_file_mode(child.mode)) {
                            if (!free_chain(child.cluster)) {
                                error = "memory card corrompido (cadeia de arquivo)";
                                return false;
                            }
                        }
                    }
                }
                if (!free_chain(ent.cluster)) {
                    error = "memory card corrompido (cadeia do save)";
                    return false;
                }
            } else if (is_file_mode(ent.mode)) {
                if (!free_chain(ent.cluster)) {
                    error = "memory card corrompido (arquivo)";
                    return false;
                }
            }
            ent.mode = static_cast<std::uint16_t>(ent.mode & ~kModeExists);
            if (!dir_write(root_cluster_, i, ent)) {
                error = "memory card corrompido (gravação da raiz)";
                return false;
            }
            replaced = true;
        }

        // Pick a free root slot (or append).
        std::uint32_t slot = root_count;
        for (std::uint32_t i = 2; i < root_count; ++i) {
            Dirent ent;
            if (!dir_read(root_cluster_, i, ent)) {
                error = "memory card corrompido (raiz)";
                return false;
            }
            if (!(ent.mode & kModeExists)) {
                slot = i;
                break;
            }
        }
        const bool append = slot == root_count;
        if (append) {
            if (root_count >= 2000) {
                error = "memory card sem espaço para novos saves";
                return false;
            }
            if (!ensure_dir_slot(root_cluster_, slot)) {
                error = "sem espaço no memory card";
                return false;
            }
        }

        // Allocate and write the save directory entries (".", "..", files).
        const std::uint32_t entry_count = 2 + static_cast<std::uint32_t>(folder.files.size());
        const std::uint32_t dir_clusters = (entry_count + 1) / 2;
        std::vector<std::uint32_t> dir_chain;
        if (!allocate_chain(dir_clusters, dir_chain)) {
            error = "sem espaço no memory card";
            return false;
        }
        const std::uint32_t dir_first = dir_chain.front();
        std::vector<Bytes> clusters(dir_chain.size(), Bytes(kClusterBytes, 0));
        auto set_entry = [&](std::uint32_t idx, const Dirent &ent) {
            const std::size_t c = idx / 2;
            if (c >= clusters.size()) return;
            dirent_pack(clusters[c].data() + (idx % 2) * kPageData, ent);
        };
        Dirent ent;
        ent.mode = norm_dir_mode(folder.mode);
        ent.length = 0;
        ent.cluster = root_cluster_;
        ent.parent = slot;
        ent.created = folder.created;
        ent.modified = folder.modified;
        ent.name = ".";
        set_entry(0, ent);
        ent = Dirent{};
        ent.mode = kModeDotDot;
        ent.length = 0;
        ent.cluster = 0;
        ent.parent = 0;
        ent.created = folder.created;
        ent.modified = folder.modified;
        ent.name = "..";
        set_entry(1, ent);

        // Write files and their directory entries.
        for (std::size_t i = 0; i < folder.files.size(); ++i) {
            const SaveFile &file = folder.files[i];
            std::uint32_t first = kFatEnd;
            if (!file.data.empty()) {
                const std::uint32_t need = static_cast<std::uint32_t>((file.data.size() + kClusterBytes - 1) / kClusterBytes);
                std::vector<std::uint32_t> chain;
                if (!allocate_chain(need, chain)) {
                    error = "sem espaço no memory card";
                    return false;
                }
                first = chain.front();
                std::size_t pos = 0;
                for (std::size_t ci = 0; ci < chain.size(); ++ci) {
                    Bytes block(kClusterBytes, 0);
                    const std::size_t take = std::min<std::size_t>(kClusterBytes, file.data.size() - pos);
                    std::memcpy(block.data(), file.data.data() + pos, take);
                    pos += take;
                    cluster_write_alloc(chain[ci], block.data());
                }
            }
            Dirent fe;
            fe.mode = norm_file_mode(file.mode);
            fe.length = static_cast<std::uint32_t>(file.data.size());
            fe.cluster = first;
            fe.parent = 0;
            fe.created = file.created;
            fe.modified = file.modified;
            fe.name = file.name;
            set_entry(2 + static_cast<std::uint32_t>(i), fe);
        }
        for (std::size_t ci = 0; ci < dir_chain.size(); ++ci) cluster_write_alloc(dir_chain[ci], clusters[ci].data());

        Dirent root_ent;
        root_ent.mode = norm_dir_mode(folder.mode);
        root_ent.length = entry_count;
        root_ent.cluster = dir_first;
        root_ent.parent = 0;
        root_ent.created = folder.created;
        root_ent.modified = folder.modified;
        root_ent.name = folder.name;
        if (!dir_write(root_cluster_, slot, root_ent)) {
            error = "memory card corrompido (entrada do save)";
            return false;
        }
        if (append) {
            root.length = root_count + 1;
            root.modified = now_time();
            if (!dir_write(root_cluster_, 0, root)) {
                error = "memory card corrompido (atualização da raiz)";
                return false;
            }
        } else {
            root.modified = now_time();
            dir_write(root_cluster_, 0, root);
        }
        return true;
    }

private:
    std::uint32_t page_size_ = kPageData;
    std::uint32_t pages_per_cluster_ = kPagesPerCluster;
    std::uint32_t pages_per_block_ = kPagesPerBlock;
    std::uint32_t clusters_ = kClusters;
    std::uint32_t alloc_offset_ = kAllocOffset;
    std::uint32_t alloc_limit_ = kAllocEnd;
    std::uint32_t root_cluster_ = 0;
    std::array<std::uint32_t, 32> ifc_{};

    bool parse_superblock() {
        if (raw.size() != kRawCardBytes) return false;
        if (std::memcmp(raw.data(), "Sony PS2 Memory Card Format ", 28) != 0) return false;
        page_size_ = rd16(raw.data() + 0x28);
        pages_per_cluster_ = rd16(raw.data() + 0x2A);
        pages_per_block_ = rd16(raw.data() + 0x2C);
        clusters_ = rd32(raw.data() + 0x30);
        alloc_offset_ = rd32(raw.data() + 0x34);
        alloc_limit_ = rd32(raw.data() + 0x38);
        root_cluster_ = rd32(raw.data() + 0x3C);
        if (page_size_ != kPageData || pages_per_cluster_ != kPagesPerCluster || pages_per_block_ != kPagesPerBlock ||
            clusters_ != kClusters || alloc_offset_ >= clusters_ || alloc_limit_ == 0 || alloc_limit_ > clusters_ ||
            root_cluster_ >= alloc_limit_)
            return false;
        if (alloc_offset_ + 2 > clusters_) return false;
        for (int i = 0; i < 32; ++i) ifc_[static_cast<std::size_t>(i)] = rd32(raw.data() + 0x50 + i * 4);
        return true;
    }

    void cluster_write_phys(std::uint32_t phys, const std::uint8_t *data) {
        if (static_cast<std::size_t>(phys + 1) * kClusterBytes > raw.size()) return;
        std::memcpy(raw.data() + static_cast<std::size_t>(phys) * kClusterBytes, data, kClusterBytes);
    }
    void cluster_read_phys(std::uint32_t phys, std::uint8_t *data) const {
        if (static_cast<std::size_t>(phys + 1) * kClusterBytes > raw.size()) {
            std::memset(data, 0, kClusterBytes);
            return;
        }
        std::memcpy(data, raw.data() + static_cast<std::size_t>(phys) * kClusterBytes, kClusterBytes);
    }
    void cluster_write_alloc(std::uint32_t idx, const std::uint8_t *data) {
        cluster_write_phys(alloc_offset_ + idx, data);
    }
    void cluster_read_alloc(std::uint32_t idx, std::uint8_t *data) const {
        cluster_read_phys(alloc_offset_ + idx, data);
    }

    std::uint32_t raw32(std::uint32_t cluster_phys, std::uint32_t off) const {
        std::uint8_t c[kClusterBytes];
        cluster_read_phys(cluster_phys, c);
        return rd32(c + off * 4);
    }
    void set_raw32(std::uint32_t cluster_phys, std::uint32_t off, std::uint32_t v) {
        if (static_cast<std::size_t>(cluster_phys + 1) * kClusterBytes > raw.size()) return;
        wr32(raw.data() + static_cast<std::size_t>(cluster_phys) * kClusterBytes + off * 4, v);
    }

    bool fat_location(std::uint32_t idx, std::uint32_t &phys, std::uint32_t &off) const {
        const std::uint32_t fat_cluster_idx = idx / kEntriesPerCluster;
        off = idx % kEntriesPerCluster;
        const std::uint32_t dbl = fat_cluster_idx / kEntriesPerCluster;
        const std::uint32_t ind = fat_cluster_idx % kEntriesPerCluster;
        if (dbl >= ifc_.size()) return false;
        const std::uint32_t ifc_cluster = ifc_[dbl];
        if (ifc_cluster == 0 || ifc_cluster >= clusters_) return false;
        const std::uint32_t fat_phys = raw32(ifc_cluster, ind);
        if (fat_phys == 0 || fat_phys >= clusters_) return false;
        phys = fat_phys;
        return true;
    }

    std::uint32_t fat_get(std::uint32_t idx) const {
        std::uint32_t phys = 0, off = 0;
        if (!fat_location(idx, phys, off)) return kFatEnd;
        return raw32(phys, off);
    }
    void fat_set(std::uint32_t idx, std::uint32_t v) {
        std::uint32_t phys = 0, off = 0;
        if (!fat_location(idx, phys, off)) return;
        set_raw32(phys, off, v);
    }

    bool alloc_cluster(std::uint32_t &out) {
        for (std::uint32_t i = 1; i < alloc_limit_; ++i) {
            const std::uint32_t v = fat_get(i);
            if ((v & kFatAllocated) == 0) {
                fat_set(i, kFatEnd);
                out = i;
                return true;
            }
        }
        return false;
    }

    bool allocate_chain(std::uint32_t count, std::vector<std::uint32_t> &out) {
        out.clear();
        if (count == 0) return true;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t c = 0;
            if (!alloc_cluster(c)) return false;
            if (!out.empty()) fat_set(out.back(), c | kFatAllocated);
            out.push_back(c);
        }
        fat_set(out.back(), kFatEnd);
        return true;
    }

    bool free_chain(std::uint32_t first) {
        if (first == kFatEnd) return true;
        std::uint32_t c = first;
        for (std::uint32_t guard = 0; guard <= clusters_; ++guard) {
            if (c == 0 || c >= alloc_limit_) return false;
            const std::uint32_t v = fat_get(c);
            if (!(v & kFatAllocated)) return false;
            const std::uint32_t next = v & 0x7FFFFFFFu;
            fat_set(c, next);
            if (next == kFatEndFree) return true;
            if (next >= alloc_limit_) return false;
            c = next;
        }
        return false;
    }

    bool chain_nth(std::uint32_t first, std::uint32_t pos, std::uint32_t &out) const {
        std::uint32_t c = first;
        for (std::uint32_t i = 0; i < pos; ++i) {
            const std::uint32_t v = fat_get(c);
            if (!(v & kFatAllocated)) return false;
            const std::uint32_t next = v & 0x7FFFFFFFu;
            if (next == kFatEndFree || next >= alloc_limit_) return false;
            c = next;
        }
        out = c;
        return true;
    }

    bool ensure_dir_slot(std::uint32_t first, std::uint32_t idx) {
        const std::uint32_t need = idx / 2;
        std::uint32_t c = first;
        for (std::uint32_t pos = 0; pos < need; ++pos) {
            const std::uint32_t v = fat_get(c);
            if (!(v & kFatAllocated)) return false;
            std::uint32_t next = v & 0x7FFFFFFFu;
            if (next == kFatEndFree || next >= alloc_limit_) {
                std::uint32_t nc = 0;
                if (!alloc_cluster(nc)) return false;
                fat_set(c, nc | kFatAllocated);
                fat_set(nc, kFatEnd);
                std::uint8_t zero[kClusterBytes] = {};
                cluster_write_alloc(nc, zero);
                next = nc;
            }
            c = next;
        }
        return true;
    }

    static void dirent_pack(std::uint8_t *p, const Dirent &e) {
        std::memset(p, 0, kPageData);
        wr16(p, e.mode);
        wr32(p + 4, e.length);
        pack_time(p + 8, e.created);
        wr32(p + 16, e.cluster);
        wr32(p + 20, e.parent);
        pack_time(p + 24, e.modified);
        wr32(p + 32, e.attr);
        const std::size_t n = std::min<std::size_t>(e.name.size(), 31);
        std::memcpy(p + 64, e.name.data(), n);
    }

    static Dirent dirent_unpack(const std::uint8_t *p) {
        Dirent e;
        e.mode = rd16(p);
        e.length = rd32(p + 4);
        e.created = unpack_time(p + 8);
        e.cluster = rd32(p + 16);
        e.parent = rd32(p + 20);
        e.modified = unpack_time(p + 24);
        e.attr = rd32(p + 32);
        e.name = zstr(p + 64, 32);
        return e;
    }

    bool dir_read(std::uint32_t first, std::uint32_t idx, Dirent &e) const {
        std::uint32_t c = 0;
        if (!chain_nth(first, idx / 2, c)) return false;
        std::uint8_t cluster[kClusterBytes];
        cluster_read_alloc(c, cluster);
        e = dirent_unpack(cluster + (idx % 2) * kPageData);
        return true;
    }

    bool dir_write(std::uint32_t first, std::uint32_t idx, const Dirent &e) {
        std::uint32_t c = 0;
        if (!ensure_dir_slot(first, idx)) return false;
        if (!chain_nth(first, idx / 2, c)) return false;
        std::uint8_t cluster[kClusterBytes];
        cluster_read_alloc(c, cluster);
        dirent_pack(cluster + (idx % 2) * kPageData, e);
        cluster_write_alloc(c, cluster);
        return true;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Public API

ImportResult import_memory(const std::uint8_t *data, std::size_t size, const std::string &memcard_path) {
    ImportResult result;
    if (!data || size == 0) {
        result.error = "arquivo vazio";
        return result;
    }
    if (size > kMaxInput) {
        result.error = "arquivo grande demais para save PS2";
        return result;
    }
    SaveFolder folder;
    const Bytes input(data, data + size);
    if (!parse_save(input, folder, result.error)) {
        if (result.error.empty()) result.error = "formato de save não reconhecido";
        return result;
    }
    MemoryCard card;
    bool existed = false;
    if (!card.load(memcard_path, result.error, existed)) return result;
    bool replaced = false;
    if (!card.import_save(folder, replaced, result.error, result.save_name)) return result;
    if (!card.write(memcard_path, existed, result.error)) return result;
    result.ok = true;
    result.replaced = replaced;
    result.files = static_cast<std::uint32_t>(folder.files.size());
    return result;
}

ImportResult import_file(const std::string &input_path, const std::string &memcard_path) {
    ImportResult result;
    Bytes data;
    if (!read_file(input_path, data)) {
        result.error = "não foi possível ler o arquivo de save";
        return result;
    }
    if (data.empty()) {
        result.error = "arquivo vazio";
        return result;
    }
    if (data.size() > kMaxInput) {
        result.error = "arquivo grande demais para save PS2";
        return result;
    }
    return import_memory(data.data(), data.size(), memcard_path);
}

} // namespace ps2::save
