#include "jage/build/engine_mark.hpp"

#include <algorithm>
#include <cstring>

#include "program_file.hpp"
#include "jage/build/app.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/unicode.hpp"

namespace jage::build {
namespace {

using Bytes = detail::FileBytes;
using detail::be32;
using detail::le;
using detail::slice;

// "JAGE Engine <version>", up to its NUL
bool read_text(Bytes b, EngineMark& out) {
    const std::string_view text(reinterpret_cast<const char*>(b.data()), static_cast<std::size_t>(std::find(b.begin(), b.end(), std::uint8_t{0}) - b.begin()));
    if (text.size() <= core::kProductName.size() + 1 || !text.starts_with(core::kProductName) || text[core::kProductName.size()] != ' ') return false;
    out.engine = std::string(core::kProductName);
    out.version = std::string(text.substr(core::kProductName.size() + 1));
    return true;
}

bool read_elf(Bytes b, EngineMark& out) {
    return detail::elf_notes(b, [&](std::uint32_t, Bytes text) { return read_text(text, out); });
}

bool read_macho(Bytes b, EngineMark& out) {
    if (be32(b, 0) == 0xCAFEBABE) b = slice(b, be32(b, 16), be32(b, 20));  // a universal file: its first slice
    return detail::macho_sections(b, [&](std::string_view name, Bytes text) { return name == "__jage_mark" && read_text(text, out); });
}

// where the value of a string of a version resource begins: UTF-16, on the next multiple of four behind its key; the resource's size without the key
std::size_t value_at(Bytes resource, std::string_view key) {
    std::vector<std::uint8_t> wide;
    for (const char c : key) { wide.push_back(static_cast<std::uint8_t>(c)); wide.push_back(0); }
    wide.insert(wide.end(), 2, 0);
    const auto found = std::search(resource.begin(), resource.end(), wide.begin(), wide.end());
    return found == resource.end() ? resource.size() : std::min(resource.size(), (static_cast<std::size_t>(found - resource.begin()) + wide.size() + 3) / 4 * 4);
}

std::string version_string(Bytes resource, std::string_view key) {
    std::string out;
    for (std::uint64_t at = value_at(resource, key); at + 2 <= resource.size(); at += 2) {
        const std::uint16_t c = le<std::uint16_t>(resource, at);
        if (c == 0) break;
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return out;
}

// the bytes of a PE file's version resource; empty without one
Bytes version_resource(Bytes b) {
    const std::uint64_t pe = le<std::uint32_t>(b, 0x3C), optional = pe + 24;
    if (le<std::uint32_t>(b, pe) != 0x00004550) return {};  // "PE\0\0"
    const bool wide = le<std::uint16_t>(b, optional) == 0x20B;
    const std::uint32_t root = le<std::uint32_t>(b, optional + (wide ? 112 : 96) + 16);  // the resource directory of the data directories
    // where an address in memory lies in the file; the file's end outside every section
    const auto file_offset = [&](std::uint32_t rva) {
        std::uint64_t at = b.size();
        (void)detail::pe_sections(b, [&](std::string_view, std::uint32_t start, Bytes section) {
            if (rva < start || rva - start >= section.size()) return false;
            at = static_cast<std::uint64_t>(section.data() - b.data()) + (rva - start);
            return true;
        });
        return at;
    };
    if (root == 0) return {};
    const std::uint64_t base = file_offset(root);
    // type 16 (RT_VERSION), then its first name and its first language
    std::uint64_t directory = base;
    for (int level = 0; level < 3; ++level) {
        const std::uint32_t named = le<std::uint16_t>(b, directory + 12), ids = le<std::uint16_t>(b, directory + 14);
        std::uint32_t entry = 0;
        for (; entry < named + ids; ++entry)
            if (level != 0 || le<std::uint32_t>(b, directory + 16 + std::uint64_t{entry} * 8) == 16) break;
        if (entry == named + ids) return {};
        const std::uint32_t to = le<std::uint32_t>(b, directory + 20 + std::uint64_t{entry} * 8);
        if (((to & 0x80000000U) != 0) != (level < 2)) return {};
        directory = base + (to & 0x7FFFFFFFU);
    }
    return slice(b, file_offset(le<std::uint32_t>(b, directory)), le<std::uint32_t>(b, directory + 4));
}

bool read_pe(Bytes b, EngineMark& out) {
    const Bytes resource = version_resource(b);
    out.engine = version_string(resource, "ProductName");
    out.version = version_string(resource, "ProductVersion");
    return out.engine == core::kProductName && !out.version.empty();
}

std::string plist_text(std::string_view plist, std::string_view key) {
    const std::size_t at = plist.find("<key>" + std::string(key) + "</key>");
    const std::size_t begin = at == std::string_view::npos ? at : plist.find("<string>", at), end = begin == std::string_view::npos ? begin : plist.find("</string>", begin);
    return end == std::string_view::npos ? std::string() : std::string(plist.substr(begin + 8, end - begin - 8));
}

bool is_package(std::string_view name) { return name.ends_with(".apk") || name.ends_with(".aab") || name.ends_with(".ipa"); }

void read_file_mark(Bytes bytes, std::string file, GameInfo& out) {
    if (std::string key; out.release_key.empty() && read_player_key(bytes, key)) out.release_key = std::move(key);
    EngineMark mark;
    if (!read_engine_mark(bytes, mark)) return;
    mark.file = std::move(file);
    out.marks.push_back(std::move(mark));
}

void read_identity(std::string_view manifest, GameInfo& out) {
    core::json::Value m;
    core::json::ParseError ignored;
    if (!core::json::parse(manifest, m, ignored)) return;
    const core::json::Value* identity = m.find("identity");
    if (identity == nullptr || identity->type() != core::json::Type::Object) return;
    const auto text = [&](std::string_view key) {
        const core::json::Value* v = identity->find(key);
        return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
    };
    out.product = text("product");
    out.version = text("version");
    out.platform = text("platform");
    out.profile = text("profile");
    out.build = text("build");
    out.engine = text("engine");
}

bool read_package(const std::string& path, const std::string& shown, GameInfo& out, std::string& error) {
    const auto tree = std::make_shared<ZipTree>();
    if (!tree->open(path, "", error)) return false;
    for (const std::string& name : tree->names()) {
        const std::string_view leaf = platform::file_name(name);
        const bool manifest = leaf == "manifest.json" && out.build.empty();
        // the player's library, an iOS bundle's executable (no extension) and its Info.plist
        if (!manifest && !leaf.ends_with(".so") && leaf != "Info.plist" && leaf.find('.') != std::string_view::npos) continue;
        std::vector<std::uint8_t> bytes;
        if (!tree->read(name, bytes)) continue;
        if (manifest) read_identity(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out);
        else read_file_mark(bytes, shown + "/" + name, out);
    }
    return true;
}

void read_folder(const std::string& root, const std::string& rel, GameInfo& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(platform::join(root, rel), entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (e.link) continue;
        const std::string at = rel.empty() ? e.name : rel + "/" + e.name;
        std::string ignored;
        if (e.directory) read_folder(root, at, out);
        else if (is_package(e.name)) (void)read_package(platform::join(root, at), at, out, ignored);
        else if (platform::MappedFile file; file.open(platform::join(root, at))) read_file_mark(file.bytes(), at, out);
    }
}

}  // namespace

bool read_engine_mark(std::span<const std::uint8_t> bytes, EngineMark& out) {
    out = {};
    if (bytes.size() < 64) return false;
    const std::uint32_t magic = be32(bytes, 0);
    if (magic == 0x7F454C46) return read_elf(bytes, out);
    if (magic == 0xCFFAEDFE || magic == 0xCAFEBABE) return read_macho(bytes, out);
    if (magic >> 16 == 0x4D5A) return read_pe(bytes, out);
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!text.starts_with("<?xml") || text.substr(0, 256).find("<!DOCTYPE plist") == std::string_view::npos) return false;
    out.engine = plist_text(text, "JAGEEngine");
    out.version = plist_text(text, "JAGEEngineVersion");
    return out.engine == core::kProductName && !out.version.empty();
}

bool name_program(std::span<std::uint8_t> program, std::string_view name) {
    constexpr std::string_view kKey = "FileDescription";
    const Bytes resource = version_resource(program);
    const std::size_t at = value_at(resource, kKey), header = (6 + (kKey.size() + 1) * 2 + 3) / 4 * 4;  // three 16-bit fields (its length, its value's, its type) and the key
    if (at == resource.size() || at < header) return false;
    std::size_t room = 0;
    while (at + room * 2 + 2 <= resource.size() && le<std::uint16_t>(resource, at + room * 2) != 0) ++room;
    std::vector<char32_t> points;
    text::utf8_decode(name, points);
    std::vector<std::uint16_t> units;
    for (const char32_t c : points) {
        if (units.size() + (c > 0xFFFF ? 2 : 1) > room) break;
        if (c > 0xFFFF) units.push_back(static_cast<std::uint16_t>(0xD800 + ((c - 0x10000) >> 10)));
        units.push_back(static_cast<std::uint16_t>(c > 0xFFFF ? 0xDC00 + ((c - 0x10000) & 0x3FF) : c));
    }
    if (units.empty()) return false;
    const std::span<std::uint8_t> target = program.subspan(static_cast<std::size_t>(resource.data() - program.data()), resource.size());
    const auto put = [&](std::size_t to, std::uint16_t v) { std::memcpy(target.data() + to, &v, sizeof v); };
    for (std::size_t i = 0; i < room; ++i) put(at + i * 2, i < units.size() ? units[i] : std::uint16_t{0});
    put(at - header + 2, static_cast<std::uint16_t>(units.size() + 1));
    return true;
}

bool read_game_info(std::string_view path, GameInfo& out, std::string& error) {
    out = {};
    const std::string root = platform::absolute_path(path);
    if (!platform::exists(root)) { error = "no build at " + root; return false; }
    if (!platform::is_directory(root)) {
        if (!read_package(root, std::string(platform::file_name(root)), out, error)) return false;
    } else {
        std::string manifest;
        if (platform::read_text(platform::join(layout_directory(root), "manifest.json"), manifest)) read_identity(manifest, out);
        read_folder(root, "", out);
    }
    if (!out.build.empty() || !out.marks.empty()) return true;
    error = root + " is no game made with " + std::string(core::kProductName) + ": it holds neither a build's manifest nor an engine mark";
    return false;
}

}  // namespace jage::build
