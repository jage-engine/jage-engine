#include "notices.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "json_members.hpp"
#include "jage/build/build.hpp"
#include "jage/roads/survey.hpp"
#include "jage/core/third_party.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"

namespace jage::build::detail {
namespace {
constexpr std::string_view road_heading = "\nRoad survey sources\n";
}

bool road_notices(const std::string& project, std::string& notices, std::string& error) {
    namespace fs = jage::platform;
    const auto root = fs::resolved_path(project);
    if (root.empty()) { error = "Cannot resolve the project for road credits."; return false; }
    if (!fs::exists(fs::join(root,"roads"))) return true;
    std::vector<std::string> folders{"roads"};
    std::set<std::string> lines;
    std::uint64_t remaining = 128*1024*1024;
    for (std::size_t index = 0; index < folders.size(); ++index) {
        const auto relative = folders[index];
        const auto folder = fs::join(root,relative);
        std::vector<fs::FileInfo> files;
        if (fs::is_link(folder) || !fs::list_directory_beneath(folder,root,files)) {
            error = "Cannot read road credits in "+relative;
            return false;
        }
        for (const auto& file : files) {
            const auto path = relative+"/"+file.name;
            if (file.directory) {
                if (folders.size() >= 4096) { error = "Too many road folders."; return false; }
                folders.push_back(path);
                continue;
            }
            if (!file.name.ends_with(".network.json")) continue;
            std::vector<std::uint8_t> bytes;
            core::json::Value network;
            core::json::ParseError why;
            if (!fs::read_file_below(root,path,std::min<std::uint64_t>(remaining,8388608),bytes) || bytes.empty() ||
                !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()),bytes.size()),network,why)) {
                error = "Cannot read road survey credits in "+path;
                return false;
            }
            remaining -= bytes.size();
            if (const auto* survey = network.find("survey")) {
                core::json::Array credits;
                roads::Problems problems;
                if (!roads::survey_credits(*survey,credits,problems)) {
                    error = path+" "+problems.front().sentence;
                    return false;
                }
                for (const auto& row : credits)
                    lines.insert(row.find("name")->as_string()+" ("+row.find("licence")->as_string()+") "+row.find("credit")->as_string());
            }
        }
    }
    if (!lines.empty()) {
        notices += road_heading;
        for (const auto& line : lines) notices += line+"\n";
    }
    return true;
}

void keep_road_notices(const std::vector<std::uint8_t>& before, std::string& notices) {
    if (before.empty()) return;
    const std::string_view text(reinterpret_cast<const char*>(before.data()),before.size());
    const auto pos = text.find(road_heading);
    if (pos != std::string_view::npos) notices += text.substr(pos);
}


namespace {

struct Notice {
    std::string name, key, feature, file, text;
};

// a feature selector of the catalogue: empty, or lower case letters, digits and dashes
bool valid_feature(std::string_view f) {
    return std::all_of(f.begin(), f.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }) && (f.empty() || f[0] != '-');
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool same_name(std::string_view a, std::string_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) { return lower(x) == lower(y); });
}

// The entries of every ABI's runtime-notices.json: equal ones once, unequal ones refused, every feature of the build in at least one.
bool read_catalogues(std::span<const std::string> runtimes, std::string_view platform, const std::vector<std::string>& features, std::vector<Notice>& rows, std::string& error) {
    if (runtimes.empty()) { error = "no player runtime for target notices"; return false; }
    std::set<std::string> present;
    for (const std::string& runtime : runtimes) {
        const std::string file = jage::platform::join(runtime, "runtime-notices.json");
        std::string source;
        if (!jage::platform::read_text(file, source)) {
            error = "cannot read target notices at " + file + "; rebuild jage_player_runtime for " + std::string(platform);
            return false;
        }
        core::json::Value catalogue;
        core::json::ParseError parse_error;
        if (!core::json::parse(source, catalogue, parse_error)) { error = "invalid target notices at " + file; return false; }
        std::int64_t version = 0;
        std::string target;
        const core::json::Value* entries = nullptr;
        if (!object_at(catalogue, file, error) || !int_member(catalogue, "version", file, version, error) ||
            !string_member(catalogue, "platform", file, target, error) || !array_member(catalogue, "entries", file, entries, error)) return false;
        if (version != 1 || target != platform || entries->as_array().empty()) { error = "invalid version, platform or empty entries in " + file; return false; }
        const std::size_t earlier = rows.size();
        for (const core::json::Value& entry : entries->as_array()) {
            Notice row;
            if (!object_at(entry, file, error) || !string_member(entry, "name", file, row.name, error) ||
                !string_member(entry, "feature", file, row.feature, error) || !string_member(entry, "text", file, row.text, error) ||
                (entry.find("file") != nullptr && !string_member(entry, "file", file, row.file, error))) return false;
            if (row.name.empty() || row.text.empty() || !valid_feature(row.feature)) {
                error = "invalid name, text or feature in " + file;
                return false;
            }
            present.insert(row.feature);
            const auto existing = std::find_if(rows.begin(), rows.end(), [&](const Notice& n) { return same_name(n.name, row.name); });
            if (existing == rows.end()) { rows.push_back(std::move(row)); continue; }
            if (static_cast<std::size_t>(existing - rows.begin()) >= earlier) { error = "duplicate notice name in " + file; return false; }
            if (existing->feature != row.feature || existing->file != row.file || existing->text != row.text) { error = "conflicting notice " + row.name + " in " + file; return false; }
        }
    }
    for (const std::string& f : features)
        if (!present.contains(f)) { error = "missing selected feature notices for " + f; return false; }
    return true;
}

}  // namespace

bool game_notices(const std::string& runtime, std::string_view platform, bool host_notices, const std::vector<std::string>& features,
                  const LayoutHolds& holds, std::string& notices, std::string& error) {
    return game_notices(std::span<const std::string>(&runtime, 1), platform, host_notices, features, holds, notices, error);
}

bool game_notices(std::span<const std::string> runtimes, std::string_view platform, bool host_notices, const std::vector<std::string>& features,
                  const LayoutHolds& holds, std::string& notices, std::string& error) {
    notices.clear();
    std::vector<Notice> rows;
    if (platform == host_platform() && host_notices) {
        for (const core::GameNotice& n : core::game_notices())
            rows.push_back({std::string(n.name), {}, std::string(n.feature), std::string(n.file), std::string(core::third_party_notices().substr(n.begin, n.size))});
    } else if (!read_catalogues(runtimes, platform, features, rows, error)) {
        return false;
    }
    for (Notice& row : rows) {
        row.key = row.name == core::kProductName ? " " : row.name;  // the engine's own entry stands first
        std::transform(row.key.begin(), row.key.end(), row.key.begin(), lower);
    }
    std::sort(rows.begin(), rows.end(), [](const Notice& a, const Notice& b) { return a.key < b.key; });
    notices = "Third-party software in JAGE and in the games built with it\n\n";
    for (const Notice& row : rows) {
        if (!row.feature.empty() && std::find(features.begin(), features.end(), row.feature) == features.end()) continue;
        if (row.file.empty() || holds(row.file)) notices += row.text;
    }
    return true;
}

}  // namespace jage::build::detail
