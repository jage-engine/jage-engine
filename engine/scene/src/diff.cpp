#include "jage/scene/diff.hpp"

#include <algorithm>
#include <map>

#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::scene {
namespace {
void diff_values(const std::string& entity, std::uint64_t stable, const std::string& component, const std::string& prefix, const core::json::Value& a, const core::json::Value& b, std::vector<Change>& out) {
    if (a.type() == core::json::Type::Object && b.type() == core::json::Type::Object) {
        std::vector<std::string> keys;
        for (const auto& [k, v] : a.as_object()) keys.push_back(k);
        for (const auto& [k, v] : b.as_object()) if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
        for (const std::string& k : keys) {
            const core::json::Value *av = a.find(k), *bv = b.find(k);
            const std::string path = prefix.empty() ? k : prefix + "." + k;
            if (av == nullptr || bv == nullptr) { out.push_back(Change{Change::PropertyChanged, entity, stable, component, path, av != nullptr ? *av : core::json::Value(), bv != nullptr ? *bv : core::json::Value()}); continue; }
            diff_values(entity, stable, component, path, *av, *bv, out);
        }
        return;
    }
    if (core::json::write(a) != core::json::write(b)) out.push_back(Change{Change::PropertyChanged, entity, stable, component, prefix, a, b});
}
std::string value_text(const core::json::Value& v) { std::string s = core::json::write(v); s.erase(std::remove(s.begin(), s.end(), '\n'), s.end()); return s; }
}  // namespace

std::vector<Change> diff(const Document& before, const Document& after) {
    JAGE_PROFILE_ZONE("scene.diff", "scene");
    std::vector<Change> out;
    std::map<std::uint64_t, const Entity*> a, b;
    for (const LocalId id : before.all()) a[before.find(id)->stable] = before.find(id);
    for (const LocalId id : after.all()) b[after.find(id)->stable] = after.find(id);
    for (const auto& [stable, e] : a) if (!b.contains(stable)) out.push_back(Change{Change::EntityRemoved, e->name, stable, "", "", {}, {}});
    for (const auto& [stable, e] : b) if (!a.contains(stable)) out.push_back(Change{Change::EntityAdded, e->name, stable, "", "", {}, {}});
    for (const auto& [stable, ea] : a) {
        const auto it = b.find(stable);
        if (it == b.end()) continue;
        const Entity* eb = it->second;
        if (ea->name != eb->name) out.push_back(Change{Change::Renamed, eb->name, stable, "", "", core::json::Value(ea->name), core::json::Value(eb->name)});
        const std::uint64_t pa = ea->parent.valid() ? before.find(ea->parent)->stable : 0, pb = eb->parent.valid() ? after.find(eb->parent)->stable : 0;
        if (pa != pb) out.push_back(Change{Change::Reparented, eb->name, stable, "", "", core::json::Value(pa != 0 ? before.find(ea->parent)->name : "(root)"), core::json::Value(pb != 0 ? after.find(eb->parent)->name : "(root)")});
        for (const auto& [type, value] : ea->components) if (!eb->components.contains(type)) out.push_back(Change{Change::ComponentRemoved, eb->name, stable, type, "", value, {}});
        for (const auto& [type, value] : eb->components) {
            const auto ca = ea->components.find(type);
            if (ca == ea->components.end()) { out.push_back(Change{Change::ComponentAdded, eb->name, stable, type, "", {}, value}); continue; }
            diff_values(eb->name, stable, type, "", ca->second, value, out);
        }
        const std::string oa = ea->prefab != nullptr ? core::json::write(before.entity_json(ea->id).find("prefab") != nullptr ? *before.entity_json(ea->id).find("prefab") : core::json::Value()) : "";
        const std::string ob = eb->prefab != nullptr ? core::json::write(after.entity_json(eb->id).find("prefab") != nullptr ? *after.entity_json(eb->id).find("prefab") : core::json::Value()) : "";
        if (oa != ob) out.push_back(Change{Change::OverrideChanged, eb->name, stable, "prefab", "", core::json::Value(oa), core::json::Value(ob)});
        if (ea->component_order != eb->component_order) {
            core::json::Array fa, fb;
            for (const std::string& t : ea->component_order) fa.emplace_back(t);
            for (const std::string& t : eb->component_order) fb.emplace_back(t);
            out.push_back(Change{Change::ComponentReordered, eb->name, stable, "", "component_order", core::json::Value(std::move(fa)), core::json::Value(std::move(fb))});
        }
    }
    for (const auto& [type, value] : before.singletons()) { const auto it = after.singletons().find(type); if (it == after.singletons().end()) out.push_back(Change{Change::SingletonChanged, "", 0, type, "", value, {}}); else diff_values("", 0, type, "", value, it->second, out); }
    for (const auto& [type, value] : after.singletons()) if (!before.singletons().contains(type)) out.push_back(Change{Change::SingletonChanged, "", 0, type, "", {}, value});
    for (Change& c : out) if (c.kind == Change::PropertyChanged && c.entity.empty()) c.kind = Change::SingletonChanged;
    return out;
}

std::string format_diff(std::span<const Change> changes) {
    std::string s;
    for (const Change& c : changes) {
        switch (c.kind) {
            case Change::EntityAdded: s += "+ entity " + c.entity + "\n"; break;
            case Change::EntityRemoved: s += "- entity " + c.entity + "\n"; break;
            case Change::Renamed: s += "~ entity " + c.before.as_string() + " renamed to " + c.after.as_string() + "\n"; break;
            case Change::Reparented: s += "~ entity " + c.entity + " moved from " + c.before.as_string() + " to " + c.after.as_string() + "\n"; break;
            case Change::ComponentAdded: s += "+ " + c.entity + " " + c.component + "\n"; break;
            case Change::ComponentRemoved: s += "- " + c.entity + " " + c.component + "\n"; break;
            case Change::PropertyChanged: s += "~ " + c.entity + " " + c.component + "." + c.field + ": " + value_text(c.before) + " -> " + value_text(c.after) + "\n"; break;
            case Change::SingletonChanged: s += "~ singleton " + c.component + (c.field.empty() ? "" : "." + c.field) + ": " + value_text(c.before) + " -> " + value_text(c.after) + "\n"; break;
            case Change::OverrideChanged: s += "~ " + c.entity + " prefab overrides changed\n"; break;
            case Change::ComponentReordered: s += "~ " + c.entity + " component order changed\n"; break;
        }
    }
    return s.empty() ? "no changes\n" : s;
}

bool load_from_git(std::string_view repo, std::string_view ref, std::string_view scene_path, Document& out, std::string& error) {
    JAGE_PROFILE_ZONE("scene.load-git", "scene");
    if (ref.starts_with('-')) {
        error = "invalid scene ref '" + std::string(ref) + "': a ref cannot start with '-'";
        return false;
    }
    platform::ProcessResult res;
    const std::vector<std::pair<std::string, std::string>> env = platform::git_reading_environment();
    if (ref.starts_with('-')) { error = "a revision does not begin with a dash: " + std::string(ref); return false; }
    const std::string spec = std::string(ref) + ":" + std::string(scene_path);
    const std::string_view ls_args[] = {"ls-tree", "-r", "--name-only", ref, "--", scene_path};
    if (!platform::run_process(platform::ProgramClass::Toolchain, "git", ls_args, res, repo, env, true) || res.exit_code != 0) { error = "git ls-tree failed: " + res.stderr_text; return false; }
    platform::ScopedTempDir tmp_dir("scene-git");
    const std::string& tmp = tmp_dir.path();
    std::size_t pos = 0;
    while (pos < res.stdout_text.size()) {
        std::size_t end = res.stdout_text.find('\n', pos);
        if (end == std::string::npos) end = res.stdout_text.size();
        const std::string file = res.stdout_text.substr(pos, end - pos);
        pos = end + 1;
        if (file.empty()) continue;
        platform::ProcessResult show;
        const std::string show_spec = std::string(ref) + ":" + file;
        const std::string_view show_args[] = {"cat-file", "blob", show_spec};
        if (!platform::run_process(platform::ProgramClass::Toolchain, "git", show_args, show, repo, env, true) || show.exit_code != 0) { error = "git cat-file failed for " + file; return false; }
        const std::string rel = file.substr(scene_path.size() + (file.size() > scene_path.size() && file[scene_path.size()] == '/' ? 1 : 0));
        const std::string dest = platform::join(tmp, rel);
        if (!platform::create_directories(std::string(platform::parent_path(dest))) || !platform::write_text(dest, show.stdout_text)) { error = "cannot write " + dest; return false; }
    }
    std::vector<Issue> issues;
    const bool ok = out.load(tmp, issues);
    if (!ok) error = "scene at " + spec + " does not load";
    return ok;
}

}  // namespace jage::scene
