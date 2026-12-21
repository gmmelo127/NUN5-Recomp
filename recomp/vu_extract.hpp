#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace recomp::vu_extract {

struct Block {
    std::uint32_t addr{};
    std::vector<std::uint8_t> bytes;
};

struct Image {
    std::vector<Block> blocks;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
};

// Recover VU microprogram images from the VIF MPG (0x4A) command clusters in
// the game ELF. Blocks whose VU addresses are contiguous form one image (a
// VU1 base program plus its 0x800 subroutines, the high-address image, or a
// standalone 4 KB VU0 program). No game bytes or hashes are hard-coded.
std::vector<Image> from_elf(const std::vector<std::uint8_t> &elf);
std::vector<Image> from_elf_file(const std::string &path);

} // namespace recomp::vu_extract
