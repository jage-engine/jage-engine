#include "jage/build/player_key.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "player_key_slot.hpp"
#include "program_file.hpp"
#include "jage/build/build.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using detail::be32;
using detail::FileBytes;
using detail::le;
using detail::slice;

constexpr char kDigits[] = "0123456789abcdef";

bool key_bytes(std::string_view hex, std::array<std::uint8_t, kPlayerKeyBytes>& out) {
    if (hex.size() != out.size() * 2) return false;
    for (std::size_t i = 0; i < hex.size(); ++i) {
        const char* const at = std::find(kDigits, kDigits + 16, hex[i]);
        if (at == kDigits + 16) return false;
        out[i / 2] = static_cast<std::uint8_t>(out[i / 2] << 4 | (at - kDigits));
    }
    return true;
}

// where the one slot's key lies in the file; 0: no slot, or two
std::size_t slot_at(FileBytes program) {
    std::size_t found = 0, slots = 0;
    const auto take = [&](FileBytes contents) {
        if (contents.size() < sizeof(detail::PlayerKeySlot) || std::memcmp(contents.data(), detail::kUnfilledSlot.mark, sizeof detail::kUnfilledSlot.mark) != 0) return false;
        const std::size_t at = static_cast<std::size_t>(contents.data() - program.data()) + sizeof detail::kUnfilledSlot.mark;
        if (at != found) ++slots;
        found = at;
        return false;
    };
    (void)detail::elf_notes(program, [&](std::uint32_t type, FileBytes contents) { return type == detail::kPlayerKeyNote && take(contents); });
    (void)detail::macho_sections(program, [&](std::string_view name, FileBytes contents) { return name == "__jage_key" && take(contents); });
    (void)detail::pe_sections(program, [&](std::string_view name, std::uint32_t, FileBytes contents) { return name == ".jagekey" && take(contents); });
    return slots == 1 ? found : 0;
}

void put_be32(std::span<std::uint8_t> b, std::size_t at, std::uint32_t v) {
    for (std::size_t i = 0; i < 4; ++i) b[at + i] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
}
void put_be64(std::span<std::uint8_t> b, std::size_t at, std::uint64_t v) {
    put_be32(b, at, static_cast<std::uint32_t>(v >> 32));
    put_be32(b, at + 4, static_cast<std::uint32_t>(v));
}

// Writes the ad hoc signature Apple's linker writes (one code directory of SHA-256 page hashes) over the signature the file has; a Mac starts no
// program with a page unlike its hash. The program's name and page size stay. A file without a signature stays as it is.
bool sign_ad_hoc(std::span<std::uint8_t> program, std::string& error) {
    std::uint64_t at = 0, room = 0, text_at = 0, text_size = 0;
    (void)detail::macho_commands(program, [&](std::uint32_t command, FileBytes c) {
        if (command == 0x1D) { at = le<std::uint32_t>(c, 8); room = le<std::uint32_t>(c, 12); }  // LC_CODE_SIGNATURE
        if (command == 0x19 && c.size() >= 72 && std::memcmp(c.data() + 8, "__TEXT", 7) == 0) { text_at = le<std::uint64_t>(c, 40); text_size = le<std::uint64_t>(c, 48); }
        return false;
    });
    if (at == 0) return true;
    error = "the player's code signature has a form this build does not read";
    const FileBytes old = slice(program, at, room);
    if (be32(old, 0) != 0xFADE0CC0) return false;
    std::string name;
    std::uint32_t page_bits = 0;
    for (std::uint32_t i = 0; i < be32(old, 8) && i < 32 && page_bits == 0; ++i) {
        const std::uint64_t blob = be32(old, 16 + std::uint64_t{i} * 8);
        if (be32(old, 12 + std::uint64_t{i} * 8) != 0 || be32(old, blob) != 0xFADE0C02) continue;
        const FileBytes directory = slice(old, blob, be32(old, blob + 4)), names = directory.subspan(std::min<std::size_t>(directory.size(), be32(directory, 20)));
        name.assign(names.begin(), std::find(names.begin(), names.end(), std::uint8_t{0}));
        page_bits = le<std::uint8_t>(directory, 39);
    }
    if (page_bits < 12 || page_bits > 16 || name.empty() || name.size() > 255) return false;
    constexpr std::size_t kIndex = 20, kHeader = 88, kHash = 32;
    const std::uint64_t page = std::uint64_t{1} << page_bits, pages = (at + page - 1) / page;
    const std::uint64_t hashes = kHeader + name.size() + 1, length = hashes + pages * kHash;
    if (at > program.size() || kIndex + length > room) return false;
    std::vector<std::uint8_t> made(static_cast<std::size_t>(room));
    put_be32(made, 0, 0xFADE0CC0);
    put_be32(made, 4, static_cast<std::uint32_t>(kIndex + length));
    put_be32(made, 8, 1);
    put_be32(made, 16, kIndex);
    const std::span<std::uint8_t> d = std::span(made).subspan(kIndex);
    put_be32(d, 0, 0xFADE0C02);
    put_be32(d, 4, static_cast<std::uint32_t>(length));
    put_be32(d, 8, 0x20400);
    put_be32(d, 12, 0x20002);  // ad hoc, by the linker
    put_be32(d, 16, static_cast<std::uint32_t>(hashes));
    put_be32(d, 20, kHeader);
    put_be32(d, 28, static_cast<std::uint32_t>(pages));
    put_be32(d, 32, static_cast<std::uint32_t>(at));
    d[36] = kHash;
    d[37] = 2;  // SHA-256
    d[39] = static_cast<std::uint8_t>(page_bits);
    put_be64(d, 64, text_at);
    put_be64(d, 72, text_size);
    put_be64(d, 80, le<std::uint32_t>(program, 12) == 2 ? 1 : 0);  // a main program
    std::copy(name.begin(), name.end(), d.begin() + kHeader);
    for (std::uint64_t i = 0; i < pages; ++i) {
        const core::Sha256 hash = core::sha256(slice(program, i * page, std::min(page, at - i * page)));
        std::copy(hash.bytes.begin(), hash.bytes.end(), d.begin() + static_cast<std::ptrdiff_t>(hashes + i * kHash));
    }
    std::copy(made.begin(), made.end(), program.begin() + static_cast<std::ptrdiff_t>(at));
    error.clear();
    return true;
}

// the first filled slot of a program file below `folder`
bool filled_slot(const std::string& folder, int depth, std::string& public_hex) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder, entries)) return false;
    for (const platform::FileInfo& e : entries) {
        if (e.link) continue;
        const std::string path = platform::join(folder, e.name);
        if (e.directory) {
            if (depth > 0 && filled_slot(path, depth - 1, public_hex)) return true;
        } else if (platform::MappedFile file; file.open(path) && read_player_key(file.bytes(), public_hex) && !public_hex.empty()) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool read_player_key(std::span<const std::uint8_t> program, std::string& public_hex) {
    public_hex.clear();
    const std::size_t at = slot_at(program);
    if (at == 0) return false;
    const FileBytes key = program.subspan(at, kPlayerKeyBytes);
    if (std::all_of(key.begin(), key.end(), [](std::uint8_t b) { return b == 0; })) return true;
    for (const std::uint8_t b : key) { public_hex += kDigits[b >> 4]; public_hex += kDigits[b & 15]; }
    return true;
}

bool write_player_key(std::span<std::uint8_t> program, std::string_view public_hex, std::string& error) {
    std::array<std::uint8_t, kPlayerKeyBytes> key{};
    std::string held;
    if (!key_bytes(public_hex, key) || std::all_of(key.begin(), key.end(), [](std::uint8_t b) { return b == 0; }) || public_hex == SigningKey::development().public_hex()) {
        error = "a player takes a release key of 64 lowercase hex digits, not the development key";
        return false;
    }
    if (!read_player_key(program, held)) { error = "it has no place for a game's own release key"; return false; }
    if (!held.empty()) { error = "it holds the release key " + held + " already"; return false; }
    std::copy(key.begin(), key.end(), program.begin() + static_cast<std::ptrdiff_t>(slot_at(program)));
    detail::renew_pe_checksum(program);
    return sign_ad_hoc(program, error);
}

bool copy_player_key(std::span<const std::uint8_t> from, std::span<std::uint8_t> program, std::string& error) {
    std::string key, held;
    if (!read_player_key(from, key) || key.empty()) return true;
    return (read_player_key(program, held) && held == key) || write_player_key(program, key, error);
}

std::string trusted_manifest_key(std::string_view build) {
    std::string from = platform::normalize(build), key;
    if (platform::exists(platform::join(from, "project.json"))) return trusted_manifest_key();  // a project that is not built
    // a layout inside a bundle or an unpacked package: its player lies beside it
    if (from.ends_with("/Contents/Resources")) from = std::string(platform::parent_path(platform::parent_path(from)));
    else if (from.ends_with("/assets")) from = std::string(platform::parent_path(from));
    constexpr int kDepth = 4;  // <out>/<name>.app/Contents/MacOS, <out>/apk/lib/<abi>
    return filled_slot(from, kDepth, key) ? key : trusted_manifest_key();
}

std::string content_directory(std::string_view build) {
    using core::json::Type;
    core::json::Value m;
    core::json::ParseError ignored;
    std::string text;
    if (!platform::exists(platform::join(build, "manifest.sig")) || !platform::read_text(platform::join(build, "manifest.json"), text)) return {};
    if (!core::json::parse(text, m, ignored) || m.type() != Type::Object) return {};
    const core::json::Value* player = m.find("player");
    const core::json::Value* project = player != nullptr && player->type() == Type::Object ? player->find("project") : nullptr;
    return project != nullptr && project->type() == Type::String ? platform::normalize(platform::join(build, project->as_string())) : std::string();
}

}  // namespace jage::build
