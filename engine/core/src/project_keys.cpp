#include "jage/core/project_keys.hpp"

#include <limits>
#include <utility>

namespace jage::core {

constinit Registry<SettingsSection> settings_section_registry{"project settings sections", "core", [](const SettingsSection& s) noexcept { return s.name; }};
constinit Registry<TierKeys> tier_key_registry{"quality tier keys", "core", [](const TierKeys& t) noexcept { return t.owner; }};

bool owned_tier_key(std::string_view key) noexcept {
    for (const TierKeys& t : tier_key_registry.all())
        for (const std::string_view k : t.keys) if (k == key) return true;
    return false;
}

namespace {

std::string joined(std::string_view path, std::string_view name) { return path.empty() ? std::string(name) : std::string(path) + "." + std::string(name); }

std::string_view last_segment(std::string_view dotted) noexcept {
    const std::size_t dot = dotted.rfind('.');
    return dot == std::string_view::npos ? dotted : dotted.substr(dot + 1);
}

// The members of `object` at `object_path` that none of `keys` names below `prefix`; an object with listed members is walked.
void check_keys(const json::Value& object, std::string_view object_path, std::string_view prefix, std::span<const std::string_view> keys, std::vector<UnknownKey>& out) {
    for (const auto& [name, value] : object.as_object()) {
        const std::string relative = joined(prefix, name);
        bool listed = false, has_members = false;
        for (const std::string_view k : keys) {
            if (k == relative) listed = true;
            else if (k.size() > relative.size() && k.starts_with(relative) && k[relative.size()] == '.') has_members = true;
        }
        if (!listed && !has_members) {
            std::vector<std::string_view> siblings;
            for (const std::string_view k : keys) {
                if (!prefix.empty() && !(k.size() > prefix.size() && k.starts_with(prefix) && k[prefix.size()] == '.')) continue;
                std::string_view rest = prefix.empty() ? k : k.substr(prefix.size() + 1);
                rest = rest.substr(0, rest.find('.'));
                if (std::find(siblings.begin(), siblings.end(), rest) == siblings.end()) siblings.push_back(rest);
            }
            out.push_back(unknown_member(object_path, name, siblings));
        } else if (has_members && value.type() == json::Type::Object) {
            check_keys(value, joined(object_path, name), relative, keys, out);
        }
    }
}

}  // namespace

std::size_t edit_distance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> before(b.size() + 1), row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) before[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) row[j] = std::min({before[j] + 1, row[j - 1] + 1, before[j - 1] + (a[i - 1] == b[j - 1] ? std::size_t{0} : std::size_t{1})});
        std::swap(before, row);
    }
    return before[b.size()];
}

std::string nearest_name(std::string_view key, std::span<const std::string_view> known) {
    std::string_view best;
    std::size_t best_distance = std::numeric_limits<std::size_t>::max();
    for (const std::string_view k : known) {
        const std::size_t d = edit_distance(key, k);
        if (d < best_distance && d * 2 <= std::max(key.size(), k.size())) { best = k; best_distance = d; }
    }
    return std::string(best);
}

std::vector<std::string_view> settings_section_names() {
    std::vector<std::string_view> names;
    for (const SettingsSection& s : settings_section_registry.all()) names.push_back(s.name);
    return names;
}

UnknownKey unknown_member(std::string_view path, std::string_view key, std::span<const std::string_view> known) {
    UnknownKey out{joined(path, key), std::string(key), {}};
    std::vector<std::pair<std::string, std::string_view>> candidates;
    for (const std::string_view k : known) candidates.emplace_back(joined(path, k), k);
    if (path.empty()) for (const std::string_view s : settings_section_names()) candidates.emplace_back(joined("settings", s), s);
    std::size_t best_distance = std::numeric_limits<std::size_t>::max();
    for (const auto& [shown, name] : candidates) {
        const std::size_t d = edit_distance(key, name);
        if (d < best_distance && d * 2 <= std::max(key.size(), name.size())) { out.nearest = shown; best_distance = d; }
    }
    return out;
}

void unknown_object_members(const json::Value& object, std::string_view path, std::span<const std::string_view> known, std::vector<UnknownKey>& out) {
    if (object.type() != json::Type::Object) return;
    for (const auto& [name, value] : object.as_object())
        if (std::find(known.begin(), known.end(), name) == known.end()) out.push_back(unknown_member(path, name, known));
}

void unknown_settings_keys(const json::Value& settings, std::string_view path, bool profile, std::vector<UnknownKey>& out) {
    if (settings.type() != json::Type::Object) return;
    const std::vector<std::string_view> names = settings_section_names();
    for (const auto& [name, value] : settings.as_object()) {
        const SettingsSection* section = settings_section_registry.find(name);
        if (section == nullptr) { out.push_back(unknown_member(path, name, names)); continue; }
        if (section->any || value.type() != json::Type::Object) continue;
        const std::string section_path = joined(path, name);
        if (section->unknown == nullptr) { check_keys(value, section_path, {}, section->keys, out); continue; }
        std::vector<UnknownMember> found;
        section->unknown(value, profile, found);
        for (const UnknownMember& m : found)
            out.push_back(UnknownKey{joined(section_path, m.path), std::string(last_segment(m.path)), m.nearest.empty() ? std::string() : joined(section_path, m.nearest)});
    }
}

std::string unknown_key_text(std::string_view file, const UnknownKey& key) {
    std::string text = std::string(file) + ": unknown key \"" + key.key + "\" at " + key.path;
    if (key.nearest.empty()) text += "; no known key is near it";
    else text += "; nearest known key: " + key.nearest + (key.path == key.key && key.nearest.starts_with("settings.") ? " (a section of \"settings\")" : "");
    return text;
}

}  // namespace jage::core
