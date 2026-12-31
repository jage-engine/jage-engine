#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {

// Override paths: "<prefab local id>/<component>/<field.path>", or "<component>/<field.path>" for the root.

// The scene's reference codec: EntityRef fields serialise as six-character local ids.
[[nodiscard]] const schema::RefCodec& scene_ref_codec() noexcept;

using PrefabLoader = std::function<const Document*(std::string_view path)>;  // nullptr when the prefab is missing

class Project;

// Prefab documents by path, checked below the project root, loaded once, a miss kept with its reason (manual 11, "Paths of a project").
class PrefabCache {
public:
    // nullptr for a path that leaves the project, names no document or does not load; issue(path) says why.
    [[nodiscard]] const Document* get(const Project& project, std::string_view path);
    [[nodiscard]] std::string issue(std::string_view path) const;
    // The class of a refusal by the project root (None for a miss or a document that did not load).
    [[nodiscard]] platform::PathRefusal refusal(std::string_view path) const;
    // Drops every entry whose path `used` does not hold, naming them in `dropped`; their documents go with them.
    std::size_t drop_unused(const std::set<std::string, std::less<>>& used, std::vector<std::string>& dropped);
    void clear();
    // Drops the misses and refusals, so the next get asks the disk again (the editor's viewport, each sync).
    void forget_misses();
    // The asset ids of every cached document, read once per document.
    void add_assets(std::vector<std::uint64_t>& out) const;
    // The same as get below a root alone, as a job reads.
    [[nodiscard]] const Document* get(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view path);
    // Reads the prefabs `doc` names, and those they name in turn.
    void read_named(const std::shared_ptr<const platform::ResolvedRoot>& root, const Document& doc);
    [[nodiscard]] const Document* held(std::string_view path) const;  // reads nothing; null for a miss too
    [[nodiscard]] bool empty() const;
    [[nodiscard]] bool knows(std::string_view path) const;            // held, or known to be missing
    // Each entry's files as they were read, none for a miss.
    [[nodiscard]] std::map<std::string, FileHashes, std::less<>> files() const;
    // An entry in place of the one there; what get gave for the path before is gone.
    void put(std::string_view path, std::unique_ptr<Document> doc);
    // The entry of `from` in place of the one here; without `path` each this one lacks.
    void take(PrefabCache& from, std::string_view path);
    void take_new(PrefabCache& from);
    // Changes a held document in place; false when none is held.
    bool change(std::string_view path, const std::function<void(Document&)>& with);

private:
    struct Entry {
        std::unique_ptr<Document> doc;
        std::string issue;
        platform::PathRefusal refusal = platform::PathRefusal::None;
        std::vector<std::uint64_t> assets;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Entry, std::less<>> entries_;
};

// The one prefab loader of a project: PrefabCache::get on `cache`, which must outlive the loader.
[[nodiscard]] PrefabLoader project_prefab_loader(const Project& project, PrefabCache& cache);

// Expands prefab instances of `doc` into `out`; issues name missing prefabs and unresolved override paths.
[[nodiscard]] bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues);
// The same, with `step(done, roots)` after each root; a prefab the loader returns null for is named with the cache's reason.
[[nodiscard]] bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const PrefabCache* reasons = nullptr);
[[nodiscard]] bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const PrefabCache& reasons);
// expand_prefabs in parts, in the same order. What it was given outlives it, and `doc` may not change before the last step.
class PrefabExpansion {
public:
    PrefabExpansion(const Document& doc, PrefabLoader load, Document& out, std::vector<Issue>& issues, const PrefabCache* reasons = nullptr);
    [[nodiscard]] bool step();  // one entity of `doc` with its prefab; true once there is none left
    [[nodiscard]] bool ok() const noexcept { return ok_; }  // what expand_prefabs answers
    [[nodiscard]] std::size_t done() const noexcept { return done_; }
    [[nodiscard]] std::size_t total() const noexcept { return total_; }

private:
    const Document& doc_;
    PrefabLoader load_;
    Document& out_;
    std::vector<Issue>& issues_;
    const PrefabCache* reasons_;
    std::vector<LocalId> next_;  // the next one last
    std::vector<std::string> stack_;
    std::size_t done_ = 0, total_ = 0;
    bool ok_ = true;
};
// One entity alone as expand_prefabs makes it: an instance with its prefab's entities, without the children `doc` gives it and as a root.
[[nodiscard]] bool expand_entity(const Document& doc, LocalId id, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const PrefabCache* reasons = nullptr);
// Visits every EntityRef string cell inside a component value (structs, arrays, buffers) with its dotted field path.
void visit_entity_refs(const schema::Type& type, core::json::Value& value, const std::function<void(std::string_view field_path, core::json::Value& cell)>& fn);
// Visits every EntityRef string cell inside one override value at `field_path`.
void visit_override_entity_refs(const schema::Type& type, std::string_view field_path, core::json::Value& value,
                                const std::function<void(std::string_view field_path, core::json::Value& cell)>& fn);
// Rewrites EntityRef fields in a component value through the map (prefab-local to instance-local).
void remap_references(const schema::Type& type, core::json::Value& value, const std::map<LocalId, LocalId>& map);
// The version of what a prefab override or an older build's stored world edit says of a component without naming one: today's, but for an engine
// component that rose since stored edits name theirs. Whoever raises one adds it in prefab.cpp.
[[nodiscard]] std::uint32_t unnamed_version(const schema::Type& type) noexcept;
// The component an override makes where the prefab has none: the defaults of `unnamed_version`, brought to today's.
[[nodiscard]] core::json::Value override_base(const schema::Type& type);
// Read a whole-list override with its declared key, including older files that replace the entire list.
[[nodiscard]] bool read_list_override(std::string_view path, core::json::Value& value, std::string& reason);
// Applies one override path onto an entity subtree rooted at `root` of `doc`; false when the path does not resolve.
[[nodiscard]] bool apply_override(Document& doc, LocalId root, const std::map<LocalId, LocalId>& prefab_to_local, std::string_view path, const core::json::Value& value);
// Deterministic stable id of a prefab entity inside an instance.
[[nodiscard]] std::uint64_t instance_stable_id(std::uint64_t instance_stable, std::uint64_t prefab_entity_stable) noexcept;
// Unpacks one prefab instance into `out` (one level when complete is false, recursive when true), reporting any expanded stable-id changes.
[[nodiscard]] bool unpack_prefab_instance(const Document& doc, LocalId instance, const PrefabLoader& load, bool complete,
                                          Document& out, std::vector<Issue>& issues, const PrefabCache* reasons = nullptr,
                                          std::map<std::uint64_t, std::uint64_t>* stable_remap = nullptr);

// One place a field of a prefab's entity is written in, as its file holds it before any migration: an instance's overrides, or the entity itself.
struct PrefabSource {
    const core::json::Value* overrides = nullptr;     // the "overrides" of an instance above the entity, or null
    std::string prefix;                               // the entity in them: "" for the instance's root, else "<local id>/"
    std::vector<const core::json::Value*> entities;   // the raw entity with its ancestors, the root first; empty where only the overrides name it
};
// Where the fields of a prefab's entities come from through variants and nested prefabs, for a migration that needs an old field's value.
// Reads each prefab once; the project outlives it.
class PrefabSources {
public:
    explicit PrefabSources(const Project& project);
    ~PrefabSources();
    PrefabSources(const PrefabSources&) = delete;
    PrefabSources& operator=(const PrefabSources&) = delete;
    // The places of the entity `target` names in an instance of the prefab (invalid: its root), the winning one first, until `fn` returns true.
    // False when a prefab or the entity is missing before that.
    [[nodiscard]] bool visit(std::string_view prefab, LocalId target, const std::function<bool(const PrefabSource&)>& fn);

private:
    struct Raw;
    [[nodiscard]] Raw* read(const std::string& prefab);
    [[nodiscard]] bool visit(const std::string& prefab, LocalId target, const std::function<bool(const PrefabSource&)>& fn, int depth);
    const Project& project_;
    PrefabCache cache_;
    std::map<std::string, std::unique_ptr<Raw>, std::less<>> raw_;
};

}  // namespace jage::scene
