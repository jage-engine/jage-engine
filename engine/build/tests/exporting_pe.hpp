// Small Windows programs made in memory, with a table of exported names or with resources, and the readers of both.
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace exporting_pe {

using Bytes = std::vector<std::uint8_t>;
inline constexpr std::uint32_t kAddress = 0x1000, kRaw = 0x200, kDirectory = 0x98 + 112;  // the section in memory and in the file, the table's entry in the header
inline constexpr std::size_t kSections = 0x98 + 240;  // the headers of the sections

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

inline constexpr std::size_t kInitialized = 0x98 + 8;  // SizeOfInitializedData: the sum of the sections of data
inline constexpr std::uint32_t kCode = 0x60000020, kData = 0x40000040, kIsData = 0x40;  // what a section holds

// appends a section to the header and the file; its size in the file is that of `contents` on the next multiple of 512
inline void add_section(Bytes& f, std::string_view name, Bytes contents) {
    const std::uint16_t number = get<std::uint16_t>(f, 0x86);
    const std::size_t header = kSections + number * std::size_t{40};
    const std::uint32_t address = get<std::uint32_t>(f, 0x98 + 56), size = static_cast<std::uint32_t>(contents.size());
    contents.resize((contents.size() + 511) / 512 * 512);
    std::memcpy(f.data() + header, name.data(), name.size());
    put(f, header + 8, size); put(f, header + 12, address); put(f, header + 16, static_cast<std::uint32_t>(contents.size())); put(f, header + 20, static_cast<std::uint32_t>(f.size()));
    put(f, header + 36, name == ".text" ? kCode : kData);
    if (name != ".text") put(f, kInitialized, get<std::uint32_t>(f, kInitialized) + static_cast<std::uint32_t>(contents.size()));
    put(f, 0x86, static_cast<std::uint16_t>(number + 1));
    put(f, 0x98 + 56, (address + size + 0xFFF) / 0x1000 * 0x1000);
    f.insert(f.end(), contents.begin(), contents.end());
}

// the headers of a program without a section
[[nodiscard]] inline Bytes headers(std::uint32_t bytes = kRaw) {
    Bytes f(bytes);
    f[0] = 'M'; f[1] = 'Z';
    put<std::uint32_t>(f, 0x3C, 0x80);
    put<std::uint32_t>(f, 0x80, 0x00004550);
    put<std::uint16_t>(f, 0x94, 240);    // optional header
    put<std::uint16_t>(f, 0x98, 0x20B);  // PE32+
    put<std::uint32_t>(f, 0x98 + 32, 0x1000); put<std::uint32_t>(f, 0x98 + 36, 0x200);  // the steps of addresses and of places in the file
    put<std::uint32_t>(f, 0x98 + 56, kAddress); put<std::uint32_t>(f, 0x98 + 60, bytes);  // the end in memory, the headers' size
    put<std::uint32_t>(f, kDirectory - 4, 16);
    return f;
}

// `names` in their order, each with the number of its entry in the table of addresses, which has one entry per number
[[nodiscard]] inline Bytes program(const std::vector<std::pair<std::string, std::uint16_t>>& names) {
    Bytes f = headers();
    add_section(f, ".rdata", Bytes(0x600));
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

inline void align(Bytes& out) { out.resize((out.size() + 3) / 4 * 4); }
inline void wide(Bytes& out, std::string_view text) {
    for (const char c : text) { out.push_back(static_cast<std::uint8_t>(c)); out.push_back(0); }
    out.insert(out.end(), 2, 0);
}
// a block of a version resource: three numbers, its key, its value and what stands in it
template <typename Inner>
void version_block(Bytes& out, std::string_view key, std::size_t value, bool text, const Inner& inner) {
    align(out);
    const std::size_t at = out.size();
    out.resize(at + 6);
    wide(out, key);
    align(out);
    inner();
    put(out, at, static_cast<std::uint16_t>(out.size() - at)); put(out, at + 2, static_cast<std::uint16_t>(value)); put(out, at + 4, static_cast<std::uint16_t>(text));
}

inline constexpr std::string_view kManifest = "<assembly/>";
enum class Behind { Relocations, DataAndRelocations, Nothing };  // what stands behind the resources
// a program as the engine ships it: code, its resources (an icon, its version block, a manifest) and the base relocations behind them
[[nodiscard]] inline Bytes engine_program(std::string_view version, Behind behind = Behind::Relocations) {
    const std::pair<std::string_view, std::string_view> strings[] = {{"FileDescription", "JAGE Engine"}, {"ProductName", "JAGE Engine"}, {"ProductVersion", version}};
    Bytes texts;
    version_block(texts, "VS_VERSION_INFO", 52, false, [&] {
        texts.resize(texts.size() + 52);
        version_block(texts, "StringFileInfo", 0, true, [&] {
            version_block(texts, "040904B0", 0, true, [&] {
                for (const auto& text : strings) version_block(texts, text.first, text.second.size() + 1, true, [&] { wide(texts, text.second); });
            });
        });
    });
    Bytes f = headers(behind == Behind::DataAndRelocations ? kRaw * 2 : kRaw);  // with room for a fifth section
    add_section(f, ".text", Bytes(0x321, 0xCC));
    const std::uint32_t address = get<std::uint32_t>(f, 0x98 + 56);
    const std::pair<std::uint32_t, Bytes> resources[] = {{3, Bytes(77, 1)}, {16, texts}, {24, Bytes(kManifest.begin(), kManifest.end())}};
    Bytes r(0xF0);  // the root with three types, two tables and one entry for each
    put<std::uint16_t>(r, 14, 3);
    std::uint32_t table = 40, entry = 184, row = 16;
    for (const auto& [type, bytes] : resources) {
        put(r, row, type); put(r, row + 4, 0x80000000U | table);
        put<std::uint16_t>(r, table + 14, 1); put<std::uint32_t>(r, table + 16, 1); put(r, table + 20, 0x80000000U | (table + 24));
        put<std::uint16_t>(r, table + 38, 1); put<std::uint32_t>(r, table + 40, 0x409); put(r, table + 44, entry);
        put(r, entry, address + static_cast<std::uint32_t>(r.size())); put(r, entry + 4, static_cast<std::uint32_t>(bytes.size()));
        r.insert(r.end(), bytes.begin(), bytes.end());
        r.resize((r.size() + 7) / 8 * 8);
        table += 48; entry += 16; row += 8;
    }
    put(f, kDirectory + 16, address); put(f, kDirectory + 20, static_cast<std::uint32_t>(r.size()));
    add_section(f, ".rsrc", std::move(r));
    if (behind == Behind::Nothing) return f;
    if (behind == Behind::DataAndRelocations) add_section(f, ".data", Bytes(0x456, 0xDA));
    put(f, kDirectory + 40, get<std::uint32_t>(f, 0x98 + 56)); put(f, kDirectory + 44, std::uint32_t{12});
    add_section(f, ".reloc", Bytes(12, 7));
    return f;
}

// What Windows shows of a program: its icon's images by their width, the texts and the four numbers of its version block, and its other resources by type.
struct Shown {
    std::map<std::uint32_t, Bytes> icons, others;
    std::map<std::string, std::string> texts;
    std::uint16_t numbers[4]{};
    std::string table;  // language and code page of the texts
};
[[nodiscard]] inline Shown shown(const Bytes& f) {
    Shown out;
    const auto in_file = [&](std::uint32_t address) {
        for (std::size_t s = 0; s < get<std::uint16_t>(f, 0x86); ++s)
            if (const std::uint32_t start = get<std::uint32_t>(f, kSections + s * 40 + 12); address >= start && address - start < get<std::uint32_t>(f, kSections + s * 40 + 16))
                return std::size_t{get<std::uint32_t>(f, kSections + s * 40 + 20)} + (address - start);
        return f.size();
    };
    const std::size_t root = in_file(get<std::uint32_t>(f, kDirectory + 16));
    std::map<std::uint32_t, std::map<std::uint32_t, Bytes>> found;  // type, name
    const auto rows = [&](std::size_t at) { return std::size_t{get<std::uint16_t>(f, at + 12)} + get<std::uint16_t>(f, at + 14); };
    const auto below = [&](std::size_t at, std::size_t row) { return root + (get<std::uint32_t>(f, at + 20 + row * 8) & 0x7FFFFFFFU); };
    for (std::size_t t = 0; get<std::uint32_t>(f, kDirectory + 16) != 0 && t < rows(root); ++t)
        for (std::size_t n = 0, names = below(root, t); n < rows(names); ++n) {
            const std::size_t entry = below(below(names, n), 0), at = in_file(get<std::uint32_t>(f, entry));
            const auto begin = f.begin() + static_cast<std::ptrdiff_t>(at);
            found[get<std::uint32_t>(f, root + 16 + t * 8)][get<std::uint32_t>(f, names + 16 + n * 8)] = Bytes(begin, begin + get<std::int32_t>(f, entry + 4));
        }
    const Bytes group = found[14][1], version = found[16][1];
    for (std::size_t i = 0; i < get<std::uint16_t>(group, 4); ++i) {
        const Bytes& image = found[3][get<std::uint16_t>(group, 6 + i * 14 + 12)];
        const std::uint32_t side = group[6 + i * 14];
        if (group[7 + i * 14] == side && get<std::uint32_t>(group, 6 + i * 14 + 8) == image.size()) out.icons[side == 0 ? 256 : side] = image;
    }
    for (const auto& [type, names] : found) if (type != 3 && type != 14 && type != 16) out.others[type] = names.begin()->second;
    // the blocks: the whole, StringFileInfo, its table, then one text after the other
    const auto text = [&](std::size_t at) { std::string s; for (; get<std::uint16_t>(version, at) != 0; at += 2) { const std::uint32_t c = get<std::uint16_t>(version, at); if (c < 0x80) s += static_cast<char>(c); else { s += static_cast<char>(0xC0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); } } return s; };
    if (version.size() < 140 || get<std::uint32_t>(version, 40) != 0xFEEF04BD) return out;
    for (std::size_t i = 0; i < 4; ++i) out.numbers[i] = get<std::uint16_t>(version, 48 + (i ^ 1) * 2);
    const std::size_t info = 92, table = info + 36;
    if (text(info + 6) != "StringFileInfo") return out;
    out.table = text(table + 6);
    for (std::size_t at = table + 24; at < table + get<std::uint16_t>(version, table); at = (at + get<std::uint16_t>(version, at) + 3) / 4 * 4) {
        const std::string key = text(at + 6);
        out.texts[key] = text((at + 6 + key.size() * 2 + 2 + 3) / 4 * 4);
    }
    return out;
}

// what is wrong with the headers of a program: its sections, its sizes or its sum; empty when nothing is
[[nodiscard]] inline std::string fault(const Bytes& f) {
    std::uint32_t memory = 0x1000, file = get<std::uint32_t>(f, 0x98 + 60), data = 0;
    for (std::size_t s = 0; s < get<std::uint16_t>(f, 0x86); ++s) {
        const std::size_t at = kSections + s * 40;
        const std::uint32_t size = get<std::uint32_t>(f, at + 8), raw = get<std::uint32_t>(f, at + 16);
        if (get<std::uint32_t>(f, at + 12) != memory || get<std::uint32_t>(f, at + 20) != file || raw != (size + 511) / 512 * 512) return "section " + std::to_string(s);
        memory += (size + 0xFFF) / 0x1000 * 0x1000;
        file += raw;
        if ((get<std::uint32_t>(f, at + 36) & kIsData) != 0) data += raw;
    }
    if (get<std::uint32_t>(f, kInitialized) != data) return "size of the data";
    if (get<std::uint32_t>(f, 0x98 + 56) != memory || file > f.size()) return "size";
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < f.size(); i += 2) if (i != 0x98 + 64 && i != 0x98 + 66) sum += get<std::uint16_t>(f, i);
    while (sum > 0xFFFF) sum = (sum & 0xFFFF) + (sum >> 16);
    return get<std::uint32_t>(f, 0x98 + 64) == sum + f.size() ? std::string() : "sum";
}

}  // namespace exporting_pe
