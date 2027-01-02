// The engine's list of its own players (manual 28, "The players of a release"): read, written, and a manifest without a class signature held against it.
#include "jage/build/player_list.hpp"

#include <algorithm>
#include <utility>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/core/json.hpp"
#include "jage/core/semver.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kListFormat = "jage-players";
constexpr std::string_view kListed = "listed ";

std::string g_test_list;
PlayerLoad* g_load = nullptr;

std::string own_list_file() { return g_test_list.empty() ? platform::join(engine_root_directory(), std::string(kPlayerList)) : g_test_list; }

// "JAGE 0.2.3", and with the commit where two engines have one version
std::string named(std::string_view engine, bool whole) { return "JAGE " + std::string(whole ? engine : engine.substr(0, engine.rfind('+'))); }

}  // namespace

bool read_player_list(const std::string& file, PlayerList& out, std::string& error) {
    out = PlayerList{};
    if (!platform::exists(file)) return true;
    Value v;
    std::string format;
    std::int64_t version = 0;
    const Value* rows = nullptr;
    if (!detail::read_json_file(file, v, error) || !detail::object_at(v, file, error) || !detail::string_member(v, "format", file, format, error) ||
        !detail::int_member(v, "version", file, version, error) || !detail::string_member(v, "engine", file, out.version, error) ||
        !detail::string_member(v, "commit", file, out.commit, error) || !detail::string_member(v, "address", file, out.address, error) ||
        !detail::array_member(v, "players", file, rows, error))
        return false;
    if (format != kListFormat || version != 1) { error = file + " is no " + std::string(kListFormat) + " of version 1"; return false; }
    for (std::size_t i = 0; i < rows->as_array().size(); ++i) {
        const Value& r = rows->as_array()[i];
        const std::string at = file + " players " + std::to_string(i);
        ListedPlayer p;
        if (!detail::object_at(r, at, error) || !detail::string_member(r, "name", at, p.name, error) || !detail::string_member(r, "platform", at, p.platform, error) ||
            !detail::string_member(r, "display_name", at, p.display_name, error) || !detail::string_member(r, "file", at, p.file, error) ||
            !detail::size_member(r, "size", at, p.size, error) || !detail::string_member(r, "sha256", at, p.sha256, error) || !detail::string_member(r, "manifest", at, p.manifest, error))
            return false;
        p.abi = detail::string_or_empty(r, "abi");
        if (!detail::plain_name(p.name) || !detail::plain_name(p.platform) || (!p.abi.empty() && !detail::plain_name(p.abi)) || !detail::archive_file_name(p.file) || !detail::hex64(p.sha256) ||
            !detail::hex64(p.manifest)) {
            error = at + " is no player: plain names, a file name of a release and two SHA-256";
            return false;
        }
        out.players.push_back(std::move(p));
    }
    if (out.version != engine_version_name() || out.commit != engine_commit_name() || engine_commit_unknown(out.commit)) {
        error = file + " is the list of JAGE " + out.version + "+" + out.commit + ", and this is JAGE " + engine_full_name() + ": install the engine again";
        out = PlayerList{};
        return false;
    }
    return true;
}

bool own_player_list(PlayerList& out, std::string& error) { return read_player_list(own_list_file(), out, error); }

bool add_to_player_list(const std::string& file, const ListedPlayer& player, std::string_view address, std::string& error) {
    PlayerList list;
    if (!read_player_list(file, list, error)) return false;
    if (!list.players.empty() && list.address != address) { error = file + " names the address " + list.address + ", not " + std::string(address); return false; }
    std::erase_if(list.players, [&](const ListedPlayer& p) { return p.name == player.name; });
    list.players.push_back(player);
    std::sort(list.players.begin(), list.players.end(), [](const ListedPlayer& a, const ListedPlayer& b) { return a.name < b.name; });
    Array rows;
    for (const ListedPlayer& p : list.players) {
        Object o{{"name", Value(p.name)}, {"platform", Value(p.platform)}};
        if (!p.abi.empty()) o.emplace_back("abi", Value(p.abi));
        o.emplace_back("display_name", Value(p.display_name));
        o.emplace_back("file", Value(p.file));
        o.emplace_back("size", Value(p.size));
        o.emplace_back("sha256", Value(p.sha256));
        o.emplace_back("manifest", Value(p.manifest));
        rows.emplace_back(std::move(o));
    }
    const Value v(Object{{"format", Value(std::string(kListFormat))}, {"version", Value(std::int64_t{1})}, {"engine", Value(engine_version_name())}, {"commit", Value(engine_commit_name())},
                         {"address", Value(std::string(address))}, {"players", Value(std::move(rows))}});
    if (platform::create_directories(std::string(platform::parent_path(file))) && platform::write_text(file, core::json::write(v))) return true;
    error = "cannot write " + file;
    return false;
}

std::vector<const ListedPlayer*> listed_players(const PlayerList& list, std::string_view platform_name, std::span<const std::string> abis) {
    std::vector<const ListedPlayer*> out;
    for (const ListedPlayer& p : list.players)
        if (p.name == platform_name) return {&p};
    for (const ListedPlayer& p : list.players)
        if (p.platform == platform_name && std::find(abis.begin(), abis.end(), p.abi) != abis.end()) out.push_back(&p);
    return out;
}

std::string player_purpose(const ListedPlayer& p) {
    return "the player for " + p.display_name + (p.abi == "arm64-v8a" ? " devices of 64 bit" : p.abi == "armeabi-v7a" ? " devices of 32 bit" : p.abi.empty() ? "" : " " + p.abi);
}

PlayerLoad::PlayerLoad(ProgressSink* progress) noexcept : sink(progress), before_(std::exchange(g_load, this)) {}
PlayerLoad::~PlayerLoad() { g_load = before_; }
const PlayerLoad* PlayerLoad::current() noexcept { return g_load; }

namespace detail {

bool listed_signature(std::string_view signature, std::string& engine) {
    const std::string line = trimmed(signature);
    if (!line.starts_with(kListed)) return false;
    engine = line.substr(kListed.size());
    const std::size_t plus = engine.rfind('+');
    core::SemVer version;
    return plus != std::string::npos && plain_name(std::string_view(engine).substr(plus + 1)) && core::parse_semver(std::string_view(engine).substr(0, plus), version);
}

std::string listed_signature_text() { return std::string(kListed) + engine_full_name() + "\n"; }

const ListedPlayer* player_of_archive(const PlayerList& list, std::span<const std::uint8_t> bytes) {
    if (std::none_of(list.players.begin(), list.players.end(), [&](const ListedPlayer& p) { return p.size == bytes.size(); })) return nullptr;
    const std::string hash = hash_hex(bytes);
    const auto it = std::find_if(list.players.begin(), list.players.end(), [&](const ListedPlayer& p) { return p.size == bytes.size() && p.sha256 == hash; });
    return it != list.players.end() ? &*it : nullptr;
}

void set_player_list_for_test(const std::string& file) { g_test_list = file; }

bool read_listed_manifest(std::string_view text, const std::string& engine, const ListedPlayer* row, ExportManifest& m, std::string& signing, std::string& error) {
    const std::string own = engine_full_name();
    if (engine != own) {
        const bool whole = engine.substr(0, engine.rfind('+')) == engine_version_name();
        error = "this is a player of " + named(engine, whole) + ", and this is " + named(own, whole) + ": take the player of " + named(own, whole);
        return false;
    }
    // no byte of the manifest is parsed before the list names it
    if (row == nullptr || hash_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) != row->manifest) {
        error = "this player carries no signature, and the list of this engine (" + std::string(kPlayerList) + ") does not name these bytes: load it again from the release of JAGE " + engine_version_name();
        return false;
    }
    if (!read_export_manifest(text, m, error)) return false;
    if (m.kind != kKindExport || m.platform != row->name || m.access != "public") {
        error = "the list of this engine names " + row->name + ", and the manifest is of " + m.kind + " " + m.platform + " of class " + m.access + ": refused";
        return false;
    }
    signing = kSigningListed;
    return true;
}

}  // namespace detail
}  // namespace jage::build
