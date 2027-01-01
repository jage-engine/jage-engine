// The resource section of a Windows program after Microsoft's "PE Format" and the resource pages NEWHEADER, ICONRESDIR, VS_VERSIONINFO and String.
#include "program_identity.hpp"

#include <algorithm>
#include <cstring>
#include <map>

#include "program_file.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/core/version.hpp"
#include "jage/text/unicode.hpp"

namespace jage::build::detail {
namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kIcon = 3, kIconGroup = 14, kVersion = 16;  // RT_ICON, RT_GROUP_ICON, RT_VERSION
constexpr std::uint32_t kResources = 2, kCertificates = 4, kRelocations = 5;  // entries of the data directories
constexpr std::uint32_t kEnglish = 0x0009, kUnicode = 1200;  // English without a country, UTF-16
constexpr std::size_t kSectionHeader = 40, kFixedInfo = 52;
constexpr std::size_t kLongestText = 2048;  // in UTF-16 units: the whole block counts its length in 16 bits

struct Section {
    std::size_t header = 0;  // where its header lies in the file
    std::uint32_t size = 0, address = 0, raw_size = 0, raw = 0;
    [[nodiscard]] std::uint64_t end() const { return std::uint64_t{address} + (size != 0 ? size : raw_size); }
};
struct Image {
    FileBytes bytes;
    std::size_t optional = 0, directories = 0;
    std::uint32_t entries = 0;
    std::vector<Section> sections;

    [[nodiscard]] std::uint32_t directory(std::uint32_t entry, std::uint32_t field = 0) const { return entry < entries ? le<std::uint32_t>(bytes, directories + entry * 8 + field) : 0; }
    // the bytes of its section from an address in memory on
    [[nodiscard]] FileBytes from(std::uint32_t address) const {
        for (const Section& s : sections)
            if (address >= s.address && address - s.address < s.raw_size) return slice(bytes, std::uint64_t{s.raw} + (address - s.address), s.raw_size - (address - s.address));
        return {};
    }
};

bool open_image(FileBytes b, Image& out) {
    const std::uint64_t pe = le<std::uint32_t>(b, 0x3C), optional = pe + 24;
    const std::uint16_t magic = le<std::uint16_t>(b, optional), size = le<std::uint16_t>(b, pe + 20), count = le<std::uint16_t>(b, pe + 6);
    if (le<std::uint16_t>(b, 0) != 0x5A4D || le<std::uint32_t>(b, pe) != 0x00004550 || (magic != 0x20B && magic != 0x10B)) return false;
    const std::size_t fields = magic == 0x20B ? 112 : 96;
    if (size < fields || count == 0 || slice(b, optional, std::uint64_t{size} + count * kSectionHeader).empty()) return false;
    out = {b, static_cast<std::size_t>(optional), static_cast<std::size_t>(optional + fields), le<std::uint32_t>(b, optional + fields - 4), {}};
    if (out.entries > (size - fields) / 8) return false;
    for (std::size_t at = static_cast<std::size_t>(optional + size); out.sections.size() < count; at += kSectionHeader)
        out.sections.push_back({at, le<std::uint32_t>(b, at + 8), le<std::uint32_t>(b, at + 12), le<std::uint32_t>(b, at + 16), le<std::uint32_t>(b, at + 20)});
    return true;
}

// A type or a name of the resource tree: a text or a number, the texts first.
struct Id {
    std::u16string text;
    std::uint32_t number = 0;
    friend bool operator<(const Id& a, const Id& b) {
        if (a.text.empty() != b.text.empty()) return b.text.empty();
        return a.text != b.text ? a.text < b.text : a.number < b.number;
    }
};
struct Data {
    FileBytes bytes;
    std::uint32_t codepage = 0;
};
using Resources = std::map<Id, std::map<Id, std::map<std::uint32_t, Data>>>;  // type, name, language

// take(id, offset) for every entry of the table at `at`; `left` bounds the entries of the whole tree
template <typename Take>
bool table(FileBytes tree, std::uint64_t at, bool deeper, std::size_t& left, const Take& take) {
    if (slice(tree, at, 16).empty()) return false;
    const std::uint32_t count = std::uint32_t{le<std::uint16_t>(tree, at + 12)} + le<std::uint16_t>(tree, at + 14);
    if (count > left || (count != 0 && slice(tree, at + 16, std::uint64_t{count} * 8).empty())) return false;
    left -= count;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t name = le<std::uint32_t>(tree, at + 16 + std::uint64_t{i} * 8), to = le<std::uint32_t>(tree, at + 20 + std::uint64_t{i} * 8);
        Id id{{}, name};
        if ((name & 0x80000000U) != 0) {
            const std::uint64_t text = name & 0x7FFFFFFFU;
            const std::uint16_t units = le<std::uint16_t>(tree, text);
            if (units == 0 || slice(tree, text + 2, std::uint64_t{units} * 2).empty()) return false;
            id.number = 0;
            for (std::uint32_t c = 0; c < units; ++c) id.text.push_back(static_cast<char16_t>(le<std::uint16_t>(tree, text + 2 + std::uint64_t{c} * 2)));
        }
        if (((to & 0x80000000U) != 0) != deeper || !take(id, to & 0x7FFFFFFFU)) return false;
    }
    return true;
}

bool read_resources(const Image& image, Resources& out) {
    const std::uint32_t root = image.directory(kResources);
    if (root == 0) return true;
    const FileBytes tree = image.from(root);
    std::size_t left = tree.size() / 8;
    return table(tree, 0, true, left, [&](const Id& type, std::uint32_t names) {
        return table(tree, names, true, left, [&](const Id& name, std::uint32_t languages) {
            return table(tree, languages, false, left, [&](const Id& language, std::uint32_t entry) {
                const std::uint32_t size = le<std::uint32_t>(tree, std::uint64_t{entry} + 4);
                const FileBytes bytes = image.from(le<std::uint32_t>(tree, entry));
                if (slice(tree, entry, 16).empty() || size > bytes.size()) return false;
                out[type][name].try_emplace(language.number, Data{bytes.first(size), le<std::uint32_t>(tree, std::uint64_t{entry} + 8)});
                return true;
            });
        });
    });
}

const Data* first_of(const Resources& resources, std::uint32_t type) {
    const auto found = resources.find(Id{{}, type});
    return found == resources.end() ? nullptr : &found->second.begin()->second.begin()->second;
}

template <typename T>
void put(Bytes& out, T value) {
    const std::size_t at = out.size();
    out.resize(at + sizeof value);
    std::memcpy(out.data() + at, &value, sizeof value);
}
void put16(Bytes& out, std::size_t value) { put(out, static_cast<std::uint16_t>(value)); }
void put32(Bytes& out, std::uint64_t value) { put(out, static_cast<std::uint32_t>(value)); }
template <typename T>
void set(Bytes& out, std::size_t at, T value) { std::memcpy(out.data() + at, &value, sizeof value); }
void set32(Bytes& out, std::size_t at, std::uint64_t value) { set(out, at, static_cast<std::uint32_t>(value)); }
void pad(Bytes& out, std::size_t to) { out.resize((out.size() + to - 1) / to * to); }
std::uint64_t up(std::uint64_t value, std::uint64_t to) { return (value + to - 1) / to * to; }

// The resource tree for `address` in memory: every table, the texts, the entries of the data, then the data.
Bytes write_resources(const Resources& resources, std::uint32_t address) {
    std::size_t tables = 16 + resources.size() * 8, texts = 0, entries = 0;
    for (const auto& [type, names] : resources) {
        tables += 16 + names.size() * 8;
        texts += type.text.empty() ? 0 : 2 + type.text.size() * 2;
        for (const auto& [name, languages] : names) {
            tables += 16 + languages.size() * 8;
            texts += name.text.empty() ? 0 : 2 + name.text.size() * 2;
            entries += languages.size();
        }
    }
    const std::size_t first_entry = (tables + texts + 7) / 8 * 8;
    Bytes out(first_entry + entries * 16);
    std::size_t next_table = 0, next_text = tables, next_entry = first_entry;
    // writes one table and gives each of its rows the place `to` answers
    const auto write_table = [&](std::size_t at, const auto& rows, const auto& id_of, const auto& to) {
        std::size_t named = 0, row = at + 16;
        for (const auto& entry : rows) {
            const Id id = id_of(entry.first);
            std::uint32_t name = id.number;
            if (!id.text.empty()) {
                ++named;
                name = 0x80000000U | static_cast<std::uint32_t>(next_text);
                set(out, next_text, static_cast<std::uint16_t>(id.text.size()));
                std::memcpy(out.data() + next_text + 2, id.text.data(), id.text.size() * 2);
                next_text += 2 + id.text.size() * 2;
            }
            set(out, row, name);
            set(out, row + 4, static_cast<std::uint32_t>(to(entry.second)));
            row += 8;
        }
        set(out, at + 12, static_cast<std::uint16_t>(named));
        set(out, at + 14, static_cast<std::uint16_t>(rows.size() - named));
    };
    const auto take_table = [&](std::size_t rows) { const std::size_t at = next_table; next_table += 16 + rows * 8; return at; };
    const auto as_is = [](const Id& id) { return id; };
    write_table(take_table(resources.size()), resources, as_is, [&](const auto& names) {
        const std::size_t of_names = take_table(names.size());
        write_table(of_names, names, as_is, [&](const auto& languages) {
            const std::size_t of_languages = take_table(languages.size());
            write_table(of_languages, languages, [](std::uint32_t language) { return Id{{}, language}; }, [&](const Data& data) {
                const std::size_t entry = next_entry;
                next_entry += 16;
                pad(out, 8);
                set32(out, entry, address + out.size());
                set32(out, entry + 4, data.bytes.size());
                set32(out, entry + 8, data.codepage);
                out.insert(out.end(), data.bytes.begin(), data.bytes.end());
                return entry;
            });
            return 0x80000000U | of_languages;
        });
        return 0x80000000U | of_names;
    });
    return out;
}

std::u16string wide(std::string_view utf8) {
    std::vector<char32_t> points;
    text::utf8_decode(utf8, points);
    std::u16string out;
    for (const char32_t c : points) {
        if (c == 0 || out.size() + 2 > kLongestText) break;
        if (c > 0xFFFF) out.push_back(static_cast<char16_t>(0xD800 + ((c - 0x10000) >> 10)));
        out.push_back(static_cast<char16_t>(c > 0xFFFF ? 0xDC00 + ((c - 0x10000) & 0x3FF) : c));
    }
    return out;
}

std::string narrow(FileBytes units) {
    std::string out;
    for (std::size_t at = 0; at + 2 <= units.size(); at += 2) {
        char32_t c = le<std::uint16_t>(units, at);
        if (c == 0) break;
        if (const char32_t low = le<std::uint16_t>(units, at + 2); c >= 0xD800 && c < 0xDC00 && low >= 0xDC00 && low < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
            at += 2;
        }
        text::utf8_append(out, c);
    }
    return out;
}

// One block of the version resource: its length, its value's length, its type, its key, its value and the blocks in it, each on a multiple of four.
template <typename Inner>
void version_block(Bytes& out, std::u16string_view key, std::size_t value_length, bool text, const Inner& inner) {
    pad(out, 4);
    const std::size_t at = out.size();
    put16(out, 0);
    put16(out, value_length);
    put16(out, text ? 1 : 0);
    for (const char16_t c : key) put(out, c);
    put16(out, 0);
    pad(out, 4);
    inner();
    set(out, at, static_cast<std::uint16_t>(out.size() - at));
}

// The leading numbers of a version, "1.2.3-beta" as 1, 2, 3 and 0.
void put_numbers(Bytes& out, std::string_view version) {
    std::uint32_t numbers[4]{};
    std::size_t part = 0;
    for (std::size_t i = 0; i < version.size() && part < 4; ++i) {
        if (version[i] >= '0' && version[i] <= '9') numbers[part] = std::min<std::uint32_t>(0xFFFF, numbers[part] * 10 + static_cast<std::uint32_t>(version[i] - '0'));
        else if (version[i] == '.' && i != 0) ++part;
        else break;
    }
    put32(out, numbers[0] << 16 | numbers[1]);
    put32(out, numbers[2] << 16 | numbers[3]);
}

Bytes version_resource(const ProgramIdentity& id, std::string_view engine) {
    Bytes out;
    version_block(out, u"VS_VERSION_INFO", kFixedInfo, false, [&] {
        put32(out, 0xFEEF04BD);  // VS_FIXEDFILEINFO
        put32(out, 0x00010000);
        put_numbers(out, id.version);
        put_numbers(out, id.version);
        for (const std::uint32_t field : {0x3FU, 0U, 0x00040004U, 1U, 0U, 0U, 0U}) put32(out, field);  // no flag, Windows, an application
        version_block(out, u"StringFileInfo", 0, true, [&] {
            version_block(out, u"000904B0", 0, true, [&] {
                const auto text = [&](std::u16string_view key, std::string_view value) {
                    const std::u16string units = wide(value);
                    version_block(out, key, units.size() + 1, true, [&] { for (const char16_t c : units) put(out, c); put16(out, 0); });
                };
                if (!engine.empty()) text(u"Comments", engine);
                text(u"CompanyName", id.company);
                text(u"FileDescription", id.product);
                text(u"FileVersion", id.version);
                text(u"InternalName", std::string_view(id.file).substr(0, id.file.rfind('.')));
                if (!id.copyright.empty()) text(u"LegalCopyright", id.copyright);
                text(u"OriginalFilename", id.file);
                text(u"ProductName", id.product);
                text(u"ProductVersion", id.version);
            });
        });
        version_block(out, u"VarFileInfo", 0, true, [&] {
            version_block(out, u"Translation", 4, false, [&] { put16(out, kEnglish); put16(out, kUnicode); });
        });
    });
    return out;
}

// take(key, value, the blocks in it) for the blocks that lie in resource[at, end)
template <typename Take>
void version_blocks(FileBytes resource, std::size_t at, std::size_t end, const Take& take) {
    while (at + 6 <= end) {
        const std::size_t length = le<std::uint16_t>(resource, at), value_length = le<std::uint16_t>(resource, at + 2), unit = le<std::uint16_t>(resource, at + 4) == 1 ? 2 : 1;
        if (length < 6 || length > end - at) return;
        const std::size_t stop = at + length;
        std::size_t key_end = at + 6;
        while (key_end + 2 <= stop && le<std::uint16_t>(resource, key_end) != 0) key_end += 2;
        const std::size_t value = std::min(stop, (key_end + 2 + 3) / 4 * 4), value_end = std::min(stop, value + value_length * unit);
        take(narrow(resource.subspan(at + 6, std::min(key_end, stop) - at - 6)), resource.subspan(value, value_end - value), std::min(stop, (value_end + 3) / 4 * 4), stop);
        at = (stop + 3) / 4 * 4;
    }
}

}  // namespace

bool is_windows_program(std::span<const std::uint8_t> bytes) noexcept { return le<std::uint16_t>(bytes, 0) == 0x5A4D; }

VersionStrings version_strings(std::span<const std::uint8_t> program) {
    VersionStrings out;
    Image image;
    Resources resources;
    if (!open_image(program, image) || !read_resources(image, resources)) return out;
    const Data* const block = first_of(resources, kVersion);
    if (block == nullptr) return out;
    const FileBytes b = block->bytes;
    version_blocks(b, 0, b.size(), [&](const std::string&, FileBytes, std::size_t info, std::size_t info_end) {
        version_blocks(b, info, info_end, [&](const std::string& key, FileBytes, std::size_t tables, std::size_t tables_end) {
            if (key != "StringFileInfo") return;
            version_blocks(b, tables, tables_end, [&](const std::string&, FileBytes, std::size_t texts, std::size_t texts_end) {
                version_blocks(b, texts, texts_end, [&](const std::string& name, FileBytes value, std::size_t, std::size_t) { out.emplace_back(name, narrow(value)); });
            });
        });
    });
    return out;
}

std::string version_text(const VersionStrings& strings, std::string_view key) {
    for (const auto& [name, value] : strings) if (name == key) return value;
    return {};
}

bool read_program_identity(std::span<const std::uint8_t> program, ProgramIdentity& out) {
    out = {};
    const VersionStrings strings = version_strings(program);
    out.product = version_text(strings, "ProductName");
    if (out.product.empty() || out.product == core::kProductName) return false;
    out.company = version_text(strings, "CompanyName");
    out.version = version_text(strings, "ProductVersion");
    out.copyright = version_text(strings, "LegalCopyright");
    out.file = version_text(strings, "OriginalFilename");
    Image image;
    Resources resources;
    if (!open_image(program, image) || !read_resources(image, resources)) return false;
    const Data* const group = first_of(resources, kIconGroup);
    const auto icons = resources.find(Id{{}, kIcon});
    if (group == nullptr || icons == resources.end()) return true;
    for (std::size_t i = 0; i < le<std::uint16_t>(group->bytes, 4); ++i) {
        const std::size_t at = 6 + i * 14;
        const auto icon = icons->second.find(Id{{}, le<std::uint16_t>(group->bytes, at + 12)});
        if (icon == icons->second.end()) { out.icons.clear(); return true; }
        const FileBytes png = icon->second.begin()->second.bytes;
        const std::uint32_t size = le<std::uint8_t>(group->bytes, at);
        out.icons.push_back({size == 0 ? 256 : size, Bytes(png.begin(), png.end())});
    }
    return true;
}

bool write_program_identity(std::vector<std::uint8_t>& program, const ProgramIdentity& id, std::string& error) {
    const auto damaged = [&](std::string_view what) {
        error = "its " + std::string(what) + " does not read as that of a Windows program, so the build cannot give it the game's icon and version; the file is damaged";
        return false;
    };
    Image image;
    if (!open_image(program, image)) return damaged("header");
    if (image.directory(kCertificates) != 0 || image.directory(kCertificates, 4) != 0) {
        error = "it is signed already, and the game's icon and version would break that signature: take a player without one and sign the built game";
        return false;
    }
    const std::uint32_t alignment = le<std::uint32_t>(program, image.optional + 32), file_alignment = le<std::uint32_t>(program, image.optional + 36);
    const auto power = [](std::uint32_t v) { return v != 0 && (v & (v - 1)) == 0; };
    if (image.entries <= kResources || !power(alignment) || !power(file_alignment) || file_alignment > alignment) return damaged("header");
    // the sections lie behind the headers, in memory and in the file, and the image ends below 4 GB
    const std::size_t table_end = image.sections.back().header + kSectionHeader;
    std::uint64_t memory_end = up(table_end, alignment), file_end = table_end;
    for (const Section& s : image.sections) {
        if (s.address % alignment != 0 || s.address < memory_end) return damaged("section table");
        memory_end = up(s.end(), alignment);
        if (memory_end > 0xFFFFFFFFU) return damaged("section table");
        if (s.raw_size == 0) continue;
        if (s.raw < file_end || s.raw % file_alignment != 0 || slice(program, s.raw, s.raw_size).empty()) return damaged("section table");
        file_end = std::uint64_t{s.raw} + s.raw_size;
    }
    if (file_end == table_end) return damaged("section table");  // no section has a byte in the file
    Resources resources;
    if (!read_resources(image, resources)) return damaged("table of resources");

    std::string engine;
    if (EngineMark mark; read_engine_mark(program, mark)) engine = mark.engine + " " + mark.version;
    for (const std::uint32_t type : {kIcon, kIconGroup, kVersion}) resources.erase(Id{{}, type});
    Bytes group;
    put16(group, 0);
    put16(group, 1);  // an icon, no cursor
    put16(group, id.icons.size());
    std::uint32_t number = 0;
    for (const assets::IconPng& icon : id.icons) {
        resources[Id{{}, kIcon}][Id{{}, ++number}][0] = Data{icon.png, 0};
        const std::uint8_t side = icon.size >= 256 ? std::uint8_t{0} : static_cast<std::uint8_t>(icon.size);
        for (const std::uint8_t field : {side, side, std::uint8_t{0}, std::uint8_t{0}}) group.push_back(field);
        put16(group, 1);   // planes
        put16(group, 32);  // bits of a pixel
        put32(group, icon.png.size());
        put16(group, number);
    }
    // number 1: the icon the window takes too (kAppIconResource in window_win32.cpp)
    if (number != 0) resources[Id{{}, kIconGroup}][Id{{}, 1}][0] = Data{group, 0};
    const Bytes version = version_resource(id, engine);
    resources[Id{{}, kVersion}][Id{{}, 1}][kEnglish] = Data{version, 0};

    // the section in its place when nothing but the base relocations follow, which no address in the program names; else a new one behind the last
    const std::vector<Section>& sections = image.sections;
    const std::uint32_t root = image.directory(kResources), relocations = image.directory(kRelocations);
    std::size_t at = 0;
    while (at < sections.size() && (root == 0 || sections[at].address != root || sections[at].raw_size == 0)) ++at;
    const bool moves = at + 2 == sections.size() && relocations != 0 && sections.back().address == relocations && sections.back().raw_size != 0;
    const bool in_place = at + 1 == sections.size() || moves;
    const std::uint32_t address = in_place ? sections[at].address : static_cast<std::uint32_t>(memory_end);
    if (!in_place) {
        std::uint64_t room = le<std::uint32_t>(program, image.optional + 60);  // the headers' size
        for (const Section& s : sections) if (s.raw_size != 0) room = std::min<std::uint64_t>(room, s.raw);
        const FileBytes free = table_end + kSectionHeader <= room ? slice(program, table_end, kSectionHeader) : FileBytes();
        if (free.empty() || std::ranges::any_of(free, [](std::uint8_t b) { return b != 0; })) {
            error = "its header has no room for the section that holds the game's icon and version";
            return false;
        }
    }
    Bytes section = write_resources(resources, address);
    const std::uint32_t size = static_cast<std::uint32_t>(section.size());
    pad(section, file_alignment);

    Bytes out(program.begin(), program.begin() + static_cast<std::ptrdiff_t>(in_place ? std::uint64_t{sections[at].raw} : file_end));
    pad(out, file_alignment);
    const std::size_t raw = out.size();
    out.insert(out.end(), section.begin(), section.end());
    std::uint64_t image_end = std::uint64_t{address} + size;
    if (moves) {
        const Section& s = sections.back();
        const FileBytes kept = slice(program, s.raw, s.raw_size);
        const std::uint64_t to = up(image_end, alignment);
        set32(out, s.header + 12, to);
        set32(out, s.header + 20, out.size());
        set32(out, image.directories + kRelocations * 8, to);
        out.insert(out.end(), kept.begin(), kept.end());
        image_end = to + (s.end() - s.address);
    }
    if (up(image_end, alignment) > 0xFFFFFFFFU || out.size() > 0xFFFFFFFFU) { error = "its icon and version would make it larger than a Windows program can be"; return false; }
    const std::size_t header = in_place ? sections[at].header : table_end;
    if (!in_place) {
        std::memcpy(out.data() + header, ".rsrc", 5);
        set32(out, header + 12, address);
        set32(out, header + 36, 0x40000040);  // initialised data that is read
        set(out, image.optional - 18, static_cast<std::uint16_t>(sections.size() + 1));
    }
    set32(out, header + 8, size);
    set32(out, header + 16, section.size());
    set32(out, header + 20, raw);
    set32(out, image.directories + kResources * 8, address);
    set32(out, image.directories + kResources * 8 + 4, size);
    set32(out, image.optional + 8, std::uint64_t{le<std::uint32_t>(program, image.optional + 8)} + section.size() - (in_place ? sections[at].raw_size : 0));
    set32(out, image.optional + 56, up(image_end, alignment));
    // what lies behind the last section stays behind it: a symbol table the header names moves along
    const std::size_t symbols = image.optional - 12;
    if (const std::uint32_t named = le<std::uint32_t>(program, symbols); named >= file_end) set32(out, symbols, named - file_end + out.size());
    out.insert(out.end(), program.begin() + static_cast<std::ptrdiff_t>(file_end), program.end());
    renew_pe_checksum(out);
    program = std::move(out);
    return true;
}

}  // namespace jage::build::detail
