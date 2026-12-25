#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace scarborough {

// Reads the player's own game packages, so the Scarborough menus can use the game's lettering and artwork.

// One file out of a CRI .cpk archive, decompressed. Empty when the archive or the file is missing or damaged.
std::vector<uint8_t> read_cpk_file(const std::filesystem::path& cpk, const std::string& dir, const std::string& name);

// The first DXT1 / DXT5 texture inside a game file
struct DxtImage {
    std::vector<uint8_t> file;
    size_t   blocks = 0; // offset of the top mip's blocks in `file`
    uint32_t width = 0;
    uint32_t height = 0;
    bool     dxt5 = false;

    uint32_t texel(uint32_t x, uint32_t y) const; // R in the low byte, 0 outside the image
};
std::optional<DxtImage> find_dxt_image(std::vector<uint8_t> file);

} // namespace scarborough
