#include "jage/framework/achievements.hpp"
#include "jage/core/command.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace jage::framework {
namespace {
using namespace jage::core::json;

constexpr std::string_view keys[] = {"showUnlocked"};
JAGE_SETTINGS_SECTION("achievements", keys);

bool name_ok(std::string_view name) {
    return !name.empty() && name.size() <= 512 &&
           std::ranges::none_of(name, [](unsigned char ch) { return ch < 32 || ch == 127; });
}

bool field(const Value& row, const char* key, std::string& value) {
    const auto* v = row.find(key);
    if (!v) return true;
    if (v->type() != Type::String || !name_ok(v->as_string())) return false;
    value = v->as_string();
    return true;
}
bool flag(const Value& row, const char* key, bool& value) {
    const auto* v = row.find(key);
    if (!v) return true;
    if (v->type() != Type::Bool) return false;
    value = v->as_bool();
    return true;
}
bool count(const Value& row, const char* key, int& value) {
    const auto* v = row.find(key);
    if (!v) return true;
    if (v->type() != Type::Int || v->as_int() < 0 || v->as_int() > INT32_MAX) return false;
    value = static_cast<int>(v->as_int());
    return true;
}
bool parse_stat(const Value& row, Definition& d) {
    std::string type;
    if (!field(row, "type", type) || (type != "int" && type != "float") ||
        !flag(row, "incrementOnly", d.increment_only)) return false;
    const bool integer = type == "int";
    d.kind = integer ? Kind::Int : Kind::Float;
    const double limit = static_cast<double>(std::numeric_limits<float>::max());
    const double low = integer ? INT32_MIN : -limit, high = integer ? INT32_MAX : limit;
    auto number = [&](const char* key, double& out, double fallback) {
        const auto* v = row.find(key);
        if (v && !v->is_number()) return false;
        const double n = v ? v->as_double() : fallback;
        if (!std::isfinite(n) || n < low || n > high || (integer && std::trunc(n) != n)) return false;
        out = integer ? n : static_cast<double>(static_cast<float>(n));
        return n == 0 || out != 0;
    };
    return number("min", d.minimum, low) && number("max", d.maximum, high) &&
           number("default", d.initial, 0) && number("maxChange", d.max_change, 0) &&
           d.minimum <= d.initial && d.initial <= d.maximum && d.max_change >= 0;
}

bool parse_entry(const Value& row, bool stat, Catalog& catalog) {
    std::string id;
    Definition d;
    if (!field(row, "id", id) || id.empty() || !field(row, "steam", d.steam) ||
        !field(row, "googlePlay", d.google_play) || !field(row, "gameCenter", d.game_center)) return false;
    if (stat) {
        if (!parse_stat(row, d)) return false;
    } else if (!count(row, "target", d.target) || !count(row, "notifySteps", d.notify_steps) ||
               !field(row, "stat", d.stat) || !field(row, "title", d.title) || !flag(row, "hidden", d.hidden) ||
               (!d.target && (!d.stat.empty() || d.notify_steps))) return false;
    return catalog.emplace(id, std::move(d)).second;
}

int command(std::span<const std::string_view> args) {
    if ((args.size() != 1 && (args.size() != 3 || args[1] != "--project")) ||
        (args[0] != "validate" && args[0] != "list")) return 2;
    const jage::platform::ResolvedRoot assets(jage::platform::join(args.size() == 3 ? args[2] : ".", "assets"));
    std::string path, text, error;
    Catalog catalog;
    if (!assets.inside("achievements.json", path, error) || !jage::platform::read_text(path, text) ||
        !read_catalog(text, catalog, error)) {
        std::printf("achievements.json: %s\n", error.empty() ? "cannot read catalog" : error.c_str());
        return 1;
    }
    if (args[0] == "list") {
        for (const auto& [id, d] : catalog)
            std::printf("%s\t%s\t%d\t%s\n", id.c_str(), d.kind == Kind::Achievement ? "achievement" :
                        d.kind == Kind::Int ? "int" : "float", d.target, d.stat.c_str());
    } else {
        for (const auto& [id, d] : catalog)
            if (d.kind == Kind::Achievement && d.title.empty()) std::printf("%s: no title, the box shows the id\n", id.c_str());
        std::printf("%zu definitions valid\n", catalog.size());
    }
    return 0;
}

bool probe() {
    Catalog c;
    std::string error;
    if (!read_catalog(R"({"achievements":[{"id":"visitor","target":2}]})", c, error)) return false;
    Achievements a(std::move(c), Backend::Local);
    return a.bind("local") && a.advance("visitor", 2) && a.toast() == "visitor" && !a.pending();
}
}  // namespace

std::string_view backend_name(Backend backend) {
    switch (backend) {
    case Backend::Steam: return "steam";
    case Backend::GooglePlay: return "googlePlay";
    case Backend::GameCenter: return "gameCenter";
    default: return "local";
    }
}

const std::string& Definition::name(Backend backend, const std::string& id) const {
    if (backend == Backend::Steam && !steam.empty()) return steam;
    if (backend == Backend::GooglePlay && !google_play.empty()) return google_play;
    if (backend == Backend::GameCenter && !game_center.empty()) return game_center;
    return id;
}

double Definition::clamp(double value) const {
    value = std::clamp(value, minimum, maximum);
    return kind == Kind::Int ? std::trunc(value) : static_cast<double>(static_cast<float>(value));
}

bool read_catalog(std::string_view json, Catalog& catalog, std::string& error) {
    Value root;
    ParseError issue;
    if (json.starts_with("\xef\xbb\xbf")) json.remove_prefix(3);
    if (!parse(json, root, issue) || root.type() != Type::Object ||
        (!root.find("achievements") && !root.find("stats"))) {
        error = "expected an achievements or stats array";
        return false;
    }
    Catalog next;
    for (std::string_view key : {"stats", "achievements"}) {
        const auto* rows = root.find(key);
        if (!rows) continue;
        if (rows->type() != Type::Array) { error = std::string(key) + " must be an array"; return false; }
        std::size_t index = 0;
        for (const auto& row : rows->as_array()) {
            if (!parse_entry(row, key == "stats", next)) {
                error = "invalid or duplicate " + std::string(key) + " entry " + std::to_string(index);
                return false;
            }
            ++index;
        }
    }
    for (const auto& [id, d] : next) {
        if (!d.stat.empty() && (!next.contains(d.stat) || next.at(d.stat).kind != Kind::Int)) {
            error = id + " must follow an integer stat";
            return false;
        }
    }
    for (auto backend : {Backend::Steam, Backend::GooglePlay, Backend::GameCenter}) {
        std::set<std::string> names;
        for (const auto& [id, d] : next) {
            if (backend != Backend::Steam && d.kind != Kind::Achievement) continue;
            if (!names.insert(d.name(backend, id)).second) {
                error = id + " duplicates a " + std::string(backend_name(backend)) + " name";
                return false;
            }
        }
    }
    catalog = std::move(next);
    return true;
}
}  // namespace jage::framework

JAGE_COMMAND("achievements", "framework", "inspect and validate the achievement and stat catalog",
             "list | validate [--project <folder>]", &jage::framework::command, None,
             {.paths = "project"});
JAGE_TEST_SCENE_PROBE("achievements", "framework", &jage::framework::probe);
