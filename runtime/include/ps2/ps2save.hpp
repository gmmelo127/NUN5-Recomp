#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ps2::save {

// Result of importing one standalone PS2 save (.psu, .cbs or .max) into a
// PlayStation 2 memory card image (raw 8 MiB or PCSX2 8,650,752-byte ECC).
struct ImportResult {
    bool ok = false;
    bool replaced = false;
    std::uint32_t files = 0;
    std::string save_name;
    std::string error;
};

// Reads the save container from input_path, creates the memory card if it
// does not exist, inserts/replaces the save and writes it back atomically
// (with a backup of the previous card).
ImportResult import_file(const std::string &input_path, const std::string &memcard_path);

// Same as import_file(), with the container bytes already in memory.
ImportResult import_memory(const std::uint8_t *data, std::size_t size, const std::string &memcard_path);

} // namespace ps2::save
