#include "vu_extract.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

namespace recomp::vu_extract {

std::vector<Image> from_elf(const std::vector<std::uint8_t> &elf) {
    struct Cmd { std::size_t at; std::uint32_t cnt; std::uint32_t va; };
    std::vector<Cmd> cands;
    for (std::size_t o = 0; o + 4 <= elf.size(); o += 4) {
        std::uint32_t w = 0;
        std::memcpy(&w, elf.data() + o, 4);
        if (((w >> 24) & 0x7Fu) != 0x4Au) continue;
        const std::uint32_t num = (w >> 16) & 0xFFu, imm = w & 0xFFFFu;
        const std::uint32_t cnt = num ? num : 256u;
        if (imm >= 0x800u) continue;
        if (o + 4 + static_cast<std::size_t>(cnt) * 8u > elf.size()) continue;
        cands.push_back(Cmd{o, cnt, (imm * 8u) & 0x3FFFu});
    }
    std::vector<Block> blocks;
    for (std::size_t i = 0; i < cands.size();) {
        std::vector<Cmd> cluster{cands[i++]};
        while (i < cands.size()) {
            const Cmd &prev = cluster.back();
            const std::size_t end = prev.at + 4 + static_cast<std::size_t>(prev.cnt) * 8u;
            if (cands[i].at >= end && cands[i].at - end <= 64u) cluster.push_back(cands[i++]);
            else break;
        }
        if (cluster.size() < 2) continue;
        for (const Cmd &c : cluster) {
            Block b;
            b.addr = c.va;
            b.bytes.assign(elf.begin() + static_cast<std::ptrdiff_t>(c.at + 4),
                           elf.begin() + static_cast<std::ptrdiff_t>(c.at + 4 + static_cast<std::size_t>(c.cnt) * 8u));
            blocks.push_back(std::move(b));
        }
    }
    std::vector<Image> images;
    for (const Block &b : blocks) {
        bool merge = false;
        if (!images.empty()) {
            const auto &r = images.back().ranges;
            const std::uint32_t last_end = r.back().second;
            if (b.addr != 0 && b.addr == last_end) merge = true;
        }
        if (!merge) images.emplace_back();
        Image &img = images.back();
        const std::uint32_t start = b.addr & ~7u;
        const std::uint32_t end = std::min<std::uint32_t>(b.addr + static_cast<std::uint32_t>(b.bytes.size()), 16384u);
        img.ranges.emplace_back(start, end);
        img.blocks.push_back(b);
    }
    return images;
}

std::vector<Image> from_elf_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::vector<std::uint8_t> elf{std::istreambuf_iterator<char>(in), {}};
    return from_elf(elf);
}

} // namespace recomp::vu_extract
