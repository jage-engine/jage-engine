#include <cstring>

#include "jage/core/file_format.hpp"
#include "jage/assets/image.hpp"
#include "jage/vegetation/vegetation.hpp"

static_assert(jage::core::format_version("JAGEVEGC") == jage::vegetation::kCellsVersion, "core/file_format.hpp names the version this file reads and writes");

namespace jage::vegetation {

namespace {
std::string where(std::size_t i, std::uint32_t quads) {
    return "cell " + std::to_string(i) + " (x " + std::to_string(i % quads) + ", z " + std::to_string(i / quads) + ")";
}
}  // namespace

std::vector<std::uint8_t> deflate_cells(std::span<const std::uint32_t> cells) {
    const std::span<const std::uint8_t> raw(reinterpret_cast<const std::uint8_t*>(cells.data()), cells.size_bytes());
    // zlib_deflate wraps the raw stream in a 2-byte header and an Adler-32 trailer
    const std::vector<std::uint8_t> z = assets::zlib_deflate(raw);
    return std::vector<std::uint8_t>(z.begin() + 2, z.end() - 4);
}

bool check_cell_words(std::span<const std::uint32_t> cells, std::uint32_t quads, std::uint32_t covers, std::string& error) {
    if (cells.size() != static_cast<std::size_t>(quads) * quads) { error = std::to_string(cells.size()) + " cells, expected " + std::to_string(static_cast<std::uint64_t>(quads) * quads) + " for " + std::to_string(quads) + " quads per axis"; return false; }
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const Cell c = cell_of(cells[i]);
        if ((c.bits & ~kStillBit) != 0) {
            std::uint32_t bit = 1;
            while (((c.bits >> bit) & 1u) == 0) ++bit;
            error = where(i, quads) + " sets bit " + std::to_string(bit) + " of its bits byte; only bit 0 (still) is defined";
            return false;
        }
        if (covers != 0 && c.type > covers) { error = where(i, quads) + " names cover " + std::to_string(c.type) + ", the table has " + std::to_string(covers); return false; }
    }
    return true;
}

bool inflate_cells(std::span<const std::uint8_t> stream, std::uint32_t quads, std::uint32_t covers, std::vector<std::uint32_t>& cells, std::string& error) {
    const std::size_t want = static_cast<std::size_t>(quads) * quads * 4;
    std::vector<std::uint8_t> raw;
    const std::string expected = std::to_string(want) + " bytes expected for " + std::to_string(quads) + " quads per axis";
    if (!assets::inflate(stream, raw, error, want + 1)) { error = "the cells do not inflate to the " + expected + ": " + error; return false; }
    if (raw.size() != want) { error = "the cells inflate to " + std::to_string(raw.size()) + " bytes, " + expected; return false; }
    cells.resize(raw.size() / 4);
    if (!raw.empty()) std::memcpy(cells.data(), raw.data(), raw.size());
    return check_cell_words(cells, quads, covers, error);
}

std::vector<std::uint8_t> cells_bytes(std::uint32_t quads, std::span<const std::uint32_t> cells) {
    const std::vector<std::uint8_t> stream = deflate_cells(cells);
    std::vector<std::uint8_t> out(kCellsHead + stream.size(), 0);
    std::memcpy(out.data(), kCellsMagic, 8);
    const std::uint32_t head[3] = {kCellsVersion, quads, 0};
    std::memcpy(out.data() + 8, head, sizeof head);
    if (!stream.empty()) std::memcpy(out.data() + kCellsHead, stream.data(), stream.size());
    return out;
}

bool check_cells_head(std::span<const std::uint8_t> bytes, std::uint32_t& quads, std::span<const std::uint8_t>& stream, std::string& error) {
    if (bytes.size() < kCellsHead) { error = "shorter than the 20-byte head"; return false; }
    if (std::memcmp(bytes.data(), kCellsMagic, 8) != 0) { error = "not a cells file (magic JAGEVEGC)"; return false; }
    std::uint32_t head[3];
    std::memcpy(head, bytes.data() + 8, sizeof head);
    if (head[0] > kCellsVersion) { error = core::newer_format_text("vegetation.cells", head[0], kCellsVersion); return false; }
    if (head[0] != kCellsVersion) { error = "cells version " + std::to_string(head[0]) + ", this engine reads " + std::to_string(kCellsVersion); return false; }
    if (head[2] != 0) { error = "the head's reserved word is not zero"; return false; }
    if (head[1] == 0 || head[1] > kMaxQuads) { error = std::to_string(head[1]) + " quads per axis, expected 1 to " + std::to_string(kMaxQuads) + " (a place's 16-bit position at 1/128 quad)"; return false; }
    if (quads != 0 && head[1] != quads) { error = std::to_string(head[1]) + " quads per axis, the tile has " + std::to_string(quads); return false; }
    quads = head[1];
    stream = bytes.subspan(kCellsHead);
    return true;
}

bool check_cells(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t covers, std::vector<std::uint32_t>& cells, std::string& error) {
    std::span<const std::uint8_t> stream;
    return check_cells_head(bytes, quads, stream, error) && inflate_cells(stream, quads, covers, cells, error);
}

}  // namespace jage::vegetation
