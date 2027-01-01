#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

// The tables of a program file read as untrusted bytes: ELF notes, Mach-O sections and PE sections. A walk ends at the first `take` that returns true.
namespace jage::build::detail {

using FileBytes = std::span<const std::uint8_t>;

template <typename T>
[[nodiscard]] T le(FileBytes b, std::uint64_t at) noexcept {
    T v{};
    if (at <= b.size() && b.size() - at >= sizeof(T)) std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

[[nodiscard]] inline std::uint32_t be32(FileBytes b, std::uint64_t at) noexcept {
    std::uint32_t v = 0;
    for (std::uint64_t i = 0; i < 4; ++i) v = v << 8 | le<std::uint8_t>(b, at + i);
    return v;
}

[[nodiscard]] inline FileBytes slice(FileBytes b, std::uint64_t at, std::uint64_t size) noexcept {
    return at > b.size() || size > b.size() - at ? FileBytes() : b.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(size));
}

// take(type, contents) for every note of owner JAGE in the program headers, which a stripped file keeps; overlapping segments give a note twice
template <typename Take>
[[nodiscard]] bool elf_notes(FileBytes b, const Take& take) {
    if (be32(b, 0) != 0x7F454C46 || le<std::uint8_t>(b, 5) != 1) return false;  // little endian
    const bool wide = le<std::uint8_t>(b, 4) == 2;
    const std::uint64_t headers = wide ? le<std::uint64_t>(b, 32) : le<std::uint32_t>(b, 28);
    const std::uint16_t size = le<std::uint16_t>(b, wide ? 54 : 42), count = le<std::uint16_t>(b, wide ? 56 : 44);
    for (std::uint32_t i = 0; i < count; ++i) {
        const FileBytes h = slice(b, headers + std::uint64_t{i} * size, size);
        if (h.empty() || le<std::uint32_t>(h, 0) != 4) continue;  // PT_NOTE
        const FileBytes notes = wide ? slice(b, le<std::uint64_t>(h, 8), le<std::uint64_t>(h, 32)) : slice(b, le<std::uint32_t>(h, 4), le<std::uint32_t>(h, 16));
        const std::uint64_t align = (wide ? le<std::uint64_t>(h, 48) : le<std::uint32_t>(h, 28)) == 8 ? 8 : 4;
        for (std::uint64_t at = 0; at + 12 <= notes.size();) {
            const std::uint64_t name = le<std::uint32_t>(notes, at), text = le<std::uint32_t>(notes, at + 4);
            const std::uint64_t text_at = at + (12 + name + align - 1) / align * align;
            const FileBytes owner = slice(notes, at + 12, name);
            if (owner.size() == 5 && std::memcmp(owner.data(), "JAGE", 5) == 0 && take(le<std::uint32_t>(notes, at + 8), slice(notes, text_at, text))) return true;
            at = text_at + (text + align - 1) / align * align;
        }
    }
    return false;
}

// take(command, bytes of the load command) for every load command of a thin 64-bit Mach-O file
template <typename Take>
[[nodiscard]] bool macho_commands(FileBytes b, const Take& take) {
    if (le<std::uint32_t>(b, 0) != 0xFEEDFACF) return false;
    std::uint64_t at = 32;
    for (std::uint32_t i = le<std::uint32_t>(b, 16); i != 0 && at + 8 <= b.size(); --i) {
        const std::uint32_t command = le<std::uint32_t>(b, at), size = le<std::uint32_t>(b, at + 4);
        if (size < 8) return false;
        if (take(command, slice(b, at, size))) return true;
        at += size;
    }
    return false;
}

// take(section name, contents); a name of 16 letters has no NUL behind it
template <typename Take>
[[nodiscard]] bool macho_sections(FileBytes b, const Take& take) {
    return macho_commands(b, [&](std::uint32_t command, FileBytes segment) {
        if (command != 0x19) return false;  // LC_SEGMENT_64
        for (std::uint32_t s = 0; s < le<std::uint32_t>(segment, 64) && 72 + (std::uint64_t{s} + 1) * 80 <= segment.size(); ++s) {
            const FileBytes section = segment.subspan(72 + std::size_t{s} * 80, 80);
            const std::string_view name(reinterpret_cast<const char*>(section.data()), 16);
            if (take(name.substr(0, name.find('\0')), slice(b, le<std::uint32_t>(section, 48), le<std::uint64_t>(section, 40)))) return true;
        }
        return false;
    });
}

// Where a PE file's header holds its own sum; 0 for a file that is none.
[[nodiscard]] inline std::uint64_t pe_checksum_at(FileBytes b) noexcept {
    const std::uint64_t pe = le<std::uint32_t>(b, 0x3C);
    return le<std::uint16_t>(b, 0) == 0x5A4D && le<std::uint32_t>(b, pe) == 0x00004550 && !slice(b, pe + 24 + 64, 4).empty() ? pe + 24 + 64 : 0;
}

// The sum Windows checks (CheckSumMappedFile): the file's 16-bit words added with their carry, the sum itself as zero, and the file's size on top.
inline void renew_pe_checksum(std::span<std::uint8_t> program) noexcept {
    const std::uint64_t at = pe_checksum_at(program);
    if (at == 0) return;
    std::uint32_t sum = 0;
    std::memcpy(program.data() + at, &sum, sizeof sum);
    for (std::size_t i = 0; i < program.size(); i += 2) {
        sum += program[i] + (i + 1 < program.size() ? std::uint32_t{program[i + 1]} << 8 : 0U);
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    sum += static_cast<std::uint32_t>(program.size());
    std::memcpy(program.data() + at, &sum, sizeof sum);
}

// take(section name, its address in memory, its bytes in the file)
template <typename Take>
[[nodiscard]] bool pe_sections(FileBytes b, const Take& take) {
    const std::uint64_t pe = le<std::uint32_t>(b, 0x3C);
    if (le<std::uint32_t>(b, pe) != 0x00004550) return false;  // "PE\0\0"
    const std::uint64_t sections = pe + 24 + le<std::uint16_t>(b, pe + 20);
    const std::uint16_t count = le<std::uint16_t>(b, pe + 6);
    for (std::uint32_t i = 0; i < count; ++i) {
        const FileBytes s = slice(b, sections + std::uint64_t{i} * 40, 40);
        if (s.empty()) return false;
        const std::string_view name(reinterpret_cast<const char*>(s.data()), 8);
        if (take(name.substr(0, name.find('\0')), le<std::uint32_t>(s, 12), slice(b, le<std::uint32_t>(s, 20), le<std::uint32_t>(s, 16)))) return true;
    }
    return false;
}

}  // namespace jage::build::detail
