#include "scarborough/game_assets.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>

namespace scarborough {
namespace {

using Bytes = std::vector<uint8_t>;

constexpr size_t kMaxFile = 64u << 20; // far above any file the menus read, so a damaged size cannot ask for gigabytes

// Reads outside the data throw std::out_of_range; read_cpk_file turns that into "no such file"
uint64_t be(const Bytes& b, size_t at, size_t n) {
    uint64_t v = 0;
    while (n--) v = v << 8 | b.at(at++);
    return v;
}

uint32_t le32(const Bytes& b, size_t at) {
    return b.at(at) | b.at(at + 1) << 8 | b.at(at + 2) << 16 | static_cast<uint32_t>(b.at(at + 3)) << 24;
}

// CRI's @UTF table: big-endian rows of typed columns
struct UtfTable {
    struct Column { uint8_t type; bool per_row; size_t at; }; // at: offset in the row, or of the constant in the table
    Bytes    b;
    size_t   rows = 0, strings = 0, row_size = 0;
    uint32_t row_count = 0;
    std::map<std::string, Column> columns;

    explicit UtfTable(Bytes data) : b(std::move(data)) {
        if (be(b, 0, 4) != 0x40555446u) { // "@UTF"; otherwise it is masked
            for (uint32_t i = 0, m = 0x655f; i < b.size(); ++i, m *= 0x4115) b[i] ^= static_cast<uint8_t>(m);
            if (be(b, 0, 4) != 0x40555446u) throw std::out_of_range("not a @UTF table");
        }
        rows      = be(b, 8, 4) + 8;
        strings   = be(b, 12, 4) + 8;
        row_size  = be(b, 26, 2);
        row_count = static_cast<uint32_t>(be(b, 28, 4));
        size_t at = 32, in_row = 0;
        for (uint64_t n = be(b, 24, 2); n--;) {
            static constexpr uint8_t kSizes[16] = { 1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 4, 8 };
            const uint8_t flags = b.at(at), size = kSizes[flags & 15];
            const std::string name = text(be(b, at + 1, 4));
            at += 5;
            if ((flags & 0xf0) == 0x30) { columns[name] = { static_cast<uint8_t>(flags & 15), false, at }; at += size; }
            if ((flags & 0xf0) == 0x50) { columns[name] = { static_cast<uint8_t>(flags & 15), true, in_row }; in_row += size; }
        }
    }

    std::string text(size_t offset) const {
        std::string s;
        for (size_t at = strings + offset; b.at(at); ++at) s += static_cast<char>(b[at]);
        return s;
    }
    uint64_t number(uint32_t row, const char* column) const {
        const auto it = columns.find(column);
        if (it == columns.end()) return 0;
        const Column& c = it->second;
        return be(b, c.per_row ? rows + row * row_size + c.at : c.at, c.type < 2 ? 1 : c.type < 4 ? 2 : c.type == 6 || c.type == 7 ? 8 : 4);
    }
    std::string string(uint32_t row, const char* column) const {
        return columns.count(column) ? text(number(row, column)) : std::string();
    }
};

Bytes read_range(std::ifstream& f, uint64_t at, size_t size) {
    if (size > kMaxFile) throw std::out_of_range("file too large");
    Bytes b(size);
    f.seekg(static_cast<std::streamoff>(at));
    if (!f.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(size))) throw std::out_of_range("short read");
    return b;
}

UtfTable read_table(std::ifstream& f, uint64_t at) { // 16-byte chunk header, then the table
    return UtfTable(read_range(f, at + 16, le32(read_range(f, at, 16), 8)));
}

// CRILAYLA: LZ data read and written from the end to the start; the file's first 256 bytes follow it uncompressed
Bytes decompress(Bytes in) {
    if (in.size() < 16 || std::memcmp(in.data(), "CRILAYLA", 8) != 0) return in;
    const size_t size = le32(in, 8), packed = le32(in, 12);
    if (size > kMaxFile || packed > in.size() - 16 || in.size() - 16 - packed < 256) throw std::out_of_range("bad CRILAYLA header");
    Bytes out(256 + size);
    std::memcpy(out.data(), in.data() + 16 + packed, 256);
    size_t   src = 16 + packed;
    uint32_t pool = 0, have = 0;
    auto bits = [&](uint32_t n) {
        while (have < n) {
            if (src <= 16) throw std::out_of_range("CRILAYLA data ends early");
            pool = pool << 8 | in[--src];
            have += 8;
        }
        have -= n;
        return pool >> have & ((1u << n) - 1);
    };
    for (size_t w = out.size(); w > 256;) {
        if (!bits(1)) { out[--w] = static_cast<uint8_t>(bits(8)); continue; }
        const size_t from = bits(13) + 3;
        size_t length = 3;
        static constexpr uint32_t kSteps[] = { 2, 3, 5, 8 };
        for (uint32_t step = 0;; step = std::min(step + 1, 3u)) {
            const uint32_t v = bits(kSteps[step]);
            length += v;
            if (v != (1u << kSteps[step]) - 1) break;
        }
        if (w + from > out.size()) throw std::out_of_range("bad CRILAYLA reference");
        for (; length && w > 256; --length) { --w; out[w] = out[w + from]; }
    }
    return out;
}

} // namespace

std::vector<uint8_t> read_cpk_file(const std::filesystem::path& cpk, const std::string& dir, const std::string& name) {
    try {
        std::ifstream f(cpk, std::ios::binary);
        const UtfTable header = read_table(f, 0);
        const uint64_t toc_at = header.number(0, "TocOffset"), content_at = header.number(0, "ContentOffset");
        const UtfTable toc = read_table(f, toc_at);
        for (uint32_t i = 0; i < toc.row_count; ++i) {
            if (toc.string(i, "FileName") != name || toc.string(i, "DirName") != dir) continue;
            const uint64_t base = content_at ? std::min(toc_at, content_at) : toc_at;
            return decompress(read_range(f, base + toc.number(i, "FileOffset"), toc.number(i, "FileSize")));
        }
    } catch (const std::out_of_range&) {
    }
    return {};
}

std::optional<DxtImage> find_dxt_image(std::vector<uint8_t> file) {
    static constexpr char kMagic[] = "DDS |"; // magic and the header size, 124
    const auto it = std::search(file.begin(), file.end(), kMagic, kMagic + 5);
    const size_t at = static_cast<size_t>(it - file.begin());
    if (file.size() - at < 128) return std::nullopt;
    DxtImage img;
    img.height = le32(file, at + 12);
    img.width  = le32(file, at + 16);
    img.dxt5   = std::memcmp(&file[at + 84], "DXT5", 4) == 0;
    img.blocks = at + 128;
    if ((!img.dxt5 && std::memcmp(&file[at + 84], "DXT1", 4) != 0) || img.width > 8192 || img.height > 8192 ||
        file.size() - img.blocks < size_t((img.width + 3) / 4) * ((img.height + 3) / 4) * (img.dxt5 ? 16 : 8)) return std::nullopt;
    img.file = std::move(file);
    return img;
}

uint32_t DxtImage::texel(uint32_t x, uint32_t y) const {
    if (x >= width || y >= height) return 0;
    const uint8_t* b = &file[blocks + (size_t(y / 4) * ((width + 3) / 4) + x / 4) * (dxt5 ? 16 : 8)];
    const uint32_t i = y % 4 * 4 + x % 4;
    uint32_t alpha = 255;
    if (dxt5) {
        const uint32_t a0 = b[0], a1 = b[1];
        const uint32_t sel = (b[2 + i * 3 / 8] | (i * 3 / 8 < 5 ? b[3 + i * 3 / 8] : 0) << 8) >> i * 3 % 8 & 7;
        if (sel < 2) alpha = sel ? a1 : a0;
        else if (a0 > a1) alpha = (a0 * (8 - sel) + a1 * (sel - 1)) / 7;
        else alpha = sel == 6 ? 0 : sel == 7 ? 255 : (a0 * (6 - sel) + a1 * (sel - 1)) / 5;
        b += 8;
    }
    const uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, sel = b[4 + i / 4] >> i % 4 * 2 & 3;
    const bool four = dxt5 || c0 > c1;
    if (!four && sel == 3) return 0; // DXT1's transparent black
    auto channel = [&](uint32_t shift, uint32_t n) {
        const uint32_t top = (1u << n) - 1, p = (c0 >> shift & top) * 255 / top, q = (c1 >> shift & top) * 255 / top;
        return sel == 0 ? p : sel == 1 ? q : !four ? (p + q) / 2 : sel == 2 ? (2 * p + q) / 3 : (p + 2 * q) / 3;
    };
    return channel(11, 5) | channel(5, 6) << 8 | channel(0, 5) << 16 | alpha << 24;
}

} // namespace scarborough
