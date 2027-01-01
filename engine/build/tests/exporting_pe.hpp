// A small Windows program of one section with a table of exported names, made in memory, and the reader of that table.
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace exporting_pe {

using Bytes = std::vector<std::uint8_t>;
inline constexpr std::uint32_t kAddress = 0x1000, kRaw = 0x200, kDirectory = 0x98 + 112;  // the section in memory and in the file, the table's entry in the header

template <typename T>
void put(Bytes& out, std::size_t at, T value) {
    if (out.size() < at + sizeof(T)) out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}
template <typename T>
[[nodiscard]] T get(const Bytes& in, std::size_t at) {
    T value{};
    if (at + sizeof(T) <= in.size()) std::memcpy(&value, in.data() + at, sizeof(T));
    return value;
}

// `names` in their order, each with the number of its entry in the table of addresses, which has one entry per number
[[nodiscard]] inline Bytes program(const std::vector<std::pair<std::string, std::uint16_t>>& names) {
    Bytes f(kRaw);
    f[0] = 'M'; f[1] = 'Z';
    put<std::uint32_t>(f, 0x3C, 0x80);
    put<std::uint32_t>(f, 0x80, 0x00004550);
    put<std::uint16_t>(f, 0x86, 1);      // sections
    put<std::uint16_t>(f, 0x94, 240);    // optional header
    put<std::uint16_t>(f, 0x98, 0x20B);  // PE32+
    put<std::uint32_t>(f, kDirectory - 4, 16);
    const std::size_t section = 0x98 + 240;
    put<std::uint32_t>(f, section + 12, kAddress); put<std::uint32_t>(f, section + 16, 0x600); put<std::uint32_t>(f, section + 20, kRaw);
    f.resize(kRaw + 0x600);
    if (names.empty()) return f;
    put<std::uint32_t>(f, kDirectory, kAddress); put<std::uint32_t>(f, kDirectory + 4, 0x300);
    std::uint32_t functions = 0;
    for (const auto& [name, number] : names) functions = functions < number + 1u ? number + 1u : functions;
    const std::uint32_t addresses = 0x40, texts = 0x80, numbers = 0xC0, data = 0x400;
    put<std::uint32_t>(f, kRaw + 16, 1);
    put<std::uint32_t>(f, kRaw + 20, functions); put<std::uint32_t>(f, kRaw + 24, static_cast<std::uint32_t>(names.size()));
    put<std::uint32_t>(f, kRaw + 28, kAddress + addresses); put<std::uint32_t>(f, kRaw + 32, kAddress + texts); put<std::uint32_t>(f, kRaw + 36, kAddress + numbers);
    for (std::uint32_t i = 0; i < functions; ++i) put<std::uint32_t>(f, kRaw + addresses + i * 4, kAddress + data + i * 8);
    std::uint32_t text = 0x100;
    for (std::uint32_t i = 0; i < names.size(); ++i) {
        put<std::uint32_t>(f, kRaw + texts + i * 4, kAddress + text);
        put<std::uint16_t>(f, kRaw + numbers + i * 2, names[i].second);
        std::memcpy(f.data() + kRaw + text, names[i].first.c_str(), names[i].first.size() + 1);
        text += static_cast<std::uint32_t>(names[i].first.size() + 1);
    }
    return f;
}

// every exported name with the address behind it; empty without a table
[[nodiscard]] inline std::map<std::string, std::uint32_t> exported(const Bytes& f) {
    std::map<std::string, std::uint32_t> out;
    if (get<std::uint32_t>(f, kDirectory) == 0) return out;
    const auto at = [](std::uint32_t address) { return std::size_t{address} - kAddress + kRaw; };
    const std::size_t addresses = at(get<std::uint32_t>(f, kRaw + 28)), texts = at(get<std::uint32_t>(f, kRaw + 32)), numbers = at(get<std::uint32_t>(f, kRaw + 36));
    for (std::uint32_t i = 0; i < get<std::uint32_t>(f, kRaw + 24); ++i)
        out.emplace(reinterpret_cast<const char*>(f.data() + at(get<std::uint32_t>(f, texts + i * 4))), get<std::uint32_t>(f, addresses + get<std::uint16_t>(f, numbers + i * 2) * std::size_t{4}));
    return out;
}

}  // namespace exporting_pe
