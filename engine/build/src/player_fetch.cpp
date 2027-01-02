// The players of this engine's own list (manual 28, "The players of a release") fetched from its release, for the install command and for a build that lacks one.
#include <map>
#include <mutex>

#include "package_internal.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/process.hpp"

namespace jage::build {
namespace {

// installed for this engine and whole, as a build finds it
bool whole(std::string_view home, const ListedPlayer& p, InstalledExport& x) {
    bool found = false;
    std::string ignored;
    return installed_runtime(home, p.name, x, found, ignored);
}

bool install_one(std::string_view home, const PlayerList& list, const ListedPlayer& p, InstalledExport& out, std::string& error, ProgressSink* progress) {
    if (whole(home, p, out)) return true;
    detail::Download download;
    if (!detail::fetch_player(home, list, p, download, error, progress) || !report_progress(progress, "install " + p.file, 0, 0, error)) return false;
    ExportInstallOptions o;
    o.from = download.file;
    o.home = std::string(home);
    return install_export(o, out, error);
}

// the row a part's name stands for, when it is not installed yet
bool lacking(std::string_view part, PlayerList& list, ListedPlayer& out) {
    std::string ignored;
    if (!own_player_list(list, ignored)) return false;
    for (const ListedPlayer& p : list.players) {
        if (p.name != part) continue;
        InstalledExport x;
        out = p;
        return !whole({}, p, x);
    }
    return false;
}

std::string missing_text(const ListedPlayer& p) { return missing_part_text(p.name, player_purpose(p), p.size); }

}  // namespace

std::string fetch_command(const ListedPlayer& p) { return "jage export install " + p.name; }

bool install_listed_players(std::string_view home, std::string_view platform_name, std::span<const std::string> abis, std::vector<InstalledExport>& out, bool& named, std::string& error,
                            ProgressSink* progress) {
    out.clear();
    PlayerList list;
    named = false;
    if (!own_player_list(list, error)) { named = true; return false; }
    for (const ListedPlayer* p : listed_players(list, platform_name, abis)) {
        named = true;
        InstalledExport x;
        if (!install_one(home, list, *p, x, error, progress)) return false;
        out.push_back(std::move(x));
    }
    return named;
}

std::vector<ListedPlayer> missing_players(std::string_view platform_name, std::span<const std::string> abis) {
    PlayerList list;
    std::string ignored;
    std::vector<ListedPlayer> out;
    if (!own_player_list(list, ignored)) return out;
    for (const ListedPlayer* p : listed_players(list, platform_name, abis))
        if (InstalledExport x; !whole({}, *p, x)) out.push_back(*p);
    return out;
}

bool engine_lacks(std::string_view part) {
    PlayerList list;
    ListedPlayer p;
    return lacking(part, list, p) || running_engine_lacks(part);
}

bool fetch_for_command(std::string_view part, std::string& error) {
    static std::mutex mutex;
    static std::map<std::string, std::string, std::less<>> refused;
    PlayerList list;
    ListedPlayer p;
    std::string listed;
    if (!own_player_list(list, listed) || listed_players(list, part, {}).empty()) return fetch_part_for_command(part, error);
    const std::lock_guard lock(mutex);
    error.clear();
    if (const auto it = refused.find(part); it != refused.end()) { error = it->second; return false; }
    if (!lacking(part, list, p)) return true;
    // an MCP call writes nothing on the side
    if (std::string mode; platform::confined() || (PlayerLoad::current() == nullptr && platform::get_env(std::string(kEnginePartsVariable), mode) && mode == "ask")) {
        error = missing_text(p) + ": " + fetch_command(p) + " fetches it";
        return false;
    }
    core::emit(core::Severity::Info, "engine-part", missing_text(p) + ": fetching it once");
    const std::unique_ptr<ProgressSink> tenths = detail::download_tenths(part);
    const PlayerLoad* const load = PlayerLoad::current();
    ProgressSink* const progress = load != nullptr && load->sink != nullptr ? load->sink : tenths.get();
    InstalledExport x;
    if (!install_one({}, list, p, x, error, progress)) { refused.emplace(std::string(part), error); return false; }
    core::emit(core::Severity::Info, "engine-part", p.name + " is installed in " + x.folder);
    return true;
}

}  // namespace jage::build
