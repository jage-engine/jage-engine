#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"

// packs.json, the project's pack document (manual 28): which shipped items go into which pack.
namespace jage::build {

// A rule matches items by document region, asset folder, type, tag, an explicit list or a world's chunk name; values may hold '*'.
struct PackRule {
    enum class By : std::uint8_t { Region, Folder, Type, Tag, List, All, Chunk };
    By by = By::All;
    std::vector<std::string> values;
};

struct PackDecl {
    std::string name;                      // [a-z0-9_-], the file is packs/<name>.jagepack
    std::vector<PackRule> include, exclude;
    std::vector<std::string> platforms;    // empty: every platform
    std::map<std::string, Compression> compression;  // by item type; absent types are stored as they are
    std::uint64_t max_size = 0;            // the builder splits a larger pack; 0: the platform's limit
    bool encrypted = false;
    bool mod_visible = false;
    bool ship = true;                      // false: its items are left out on its platforms
    bool development = false;              // true: included only in --development builds
    std::string texture_format;            // a mobile client's texture pack: "astc" or "etc2", named in the manifest's pack entry
};

// Android and iOS packs use the page as chunk: their stores patch per file, so Steam's 1 MiB chunk would only pad. Only a package of
// kMobileAlignFrom or more owns its pages (padding under 0.4 %); a smaller one follows the one before, as no reader needs more.
inline constexpr std::uint64_t kMobileChunk = 4096;
inline constexpr std::uint64_t kMobileAlignFrom = kMiB;

// The patcher's chunk and the largest pack per platform; a frozen layout may not change (consoles after the master ROM).
struct PlatformPacking {
    std::string name;
    std::uint64_t chunk = kMiB;
    std::uint64_t align = 0;       // the boundary packages lie on; 0: the chunk
    std::uint64_t align_from = 0;  // the stored size from which a package owns its boundaries; 0: one of them
    std::uint64_t limit = kGiB;
    std::string frozen_layout;  // the layout hash `jage packs validate` prints; empty: not frozen
};

// One shippable item: an asset with its derived files, a scene or prefab document, or a project file.
struct PackItem {
    std::string key;                  // "asset:<path>", "document:<name>", "file:<path>" or "chunk:<world>/<key>"
    std::string type;                 // the asset kind ("texture", "model", ...), the document kind or "chunk"
    std::string folder;               // the asset's path below assets/, a document's directory, a file's path
    std::vector<std::string> tags;    // the asset's "tags" import setting
    std::vector<std::string> regions; // the documents that are or reference the item
    std::vector<std::string> names;   // what a list rule matches: path, id, document name
    std::vector<std::string> files;   // the paths it ships as, below the project
    std::vector<std::string> sources; // where each file is read from, below the project (a model's intermediate folder ships under its asset id)
    std::uint64_t bytes = 0;
};

struct PacksDocument {
    std::vector<PackDecl> packs;
    std::vector<PlatformPacking> platforms;
    bool from_file = false;  // false: the engine's default layout
    bool own_packs = false;  // false: the default packs, which a packs.json without `packs` keeps
    [[nodiscard]] const PlatformPacking& platform(std::string_view name) const JAGE_LIFETIMEBOUND;
};

[[nodiscard]] bool parse_packs(const core::json::Value& v, PacksDocument& out, std::vector<std::string>& issues);
// The project's packs.json, or the default layout: "base" for the project files, documents and root assets, one pack per top-level asset folder.
[[nodiscard]] bool load_packs(std::string_view project, std::span<const PackItem> items, PacksDocument& out, std::vector<std::string>& issues);
[[nodiscard]] bool rule_matches(const PackRule& r, const PackItem& item) noexcept;

struct Assignment {
    std::vector<int> pack_of;           // per item: index into the document's packs, -1 when none
    std::vector<std::string> issues;    // every shipped item in exactly one pack, no pack over the limit
    std::string layout_hash;            // pack names and item assignment, for freezing a console layout
};
[[nodiscard]] Assignment assign_packs(const PacksDocument& doc, std::span<const PackItem> items, std::string_view platform, bool development = false);
[[nodiscard]] bool pack_ships_on(const PackDecl& d, std::string_view platform, bool development = false) noexcept;

using AtlasMembers = std::map<std::string, std::string, std::less<>>;  // a sprite atlas member's path below assets/, to its atlas's
// Adds to `a.issues` each atlas that ships with a member in a pack of other rules, or with no pack item (manual 28, "Sprite atlases").
void check_atlas_packs(const PacksDocument& doc, std::span<const PackItem> items, const AtlasMembers& atlas_of, std::string_view platform, Assignment& a, bool development = false);

// A derived blob that ships with the item `owner` and carries data of the item `source` as well (keys as PackItem::key).
struct CarriedSource {
    std::string blob, owner, source;
};
// A content-keyed blob that ships once, with the item `first`, and belongs to the item `other` as well.
struct SharedBlob {
    std::string blob, first, other;
};
// What a build derives across items: the atlases' members, the blobs that carry another item's data or belong to two items, the
// files a client's shader graphs compile in (the file's item key, the graph's) and each font's item key with its content's SHA-256.
struct DerivedSources {
    AtlasMembers atlas_of;
    std::vector<CarriedSource> carried;
    std::vector<SharedBlob> shared;
    std::vector<std::pair<std::string, std::string>> shader_reads;
    std::set<std::string> renderer_shaders;  // project paths of full-screen programs and all their project inputs
    std::vector<std::pair<std::string, std::string>> fonts;
};
// check_atlas_packs, then an issue for each carried source in a pack of other rules than its blob's owner, each shared blob whose
// owners follow other rules, each shader file in an encrypted pack that ships and each glyph set whose fonts have no one pack.
void check_derived_packs(const PacksDocument& doc, std::span<const PackItem> items, const DerivedSources& derived, std::string_view platform, Assignment& a, bool development = false);
// An issue for each project file among a shader pack's key inputs (key-inputs.json) in an encrypted pack that ships on `platform`.
void check_shader_inputs(const PacksDocument& doc, std::span<const PackItem> items, const Assignment& a, std::span<const std::uint8_t> key_inputs, std::string_view platform,
                         std::vector<std::string>& issues, bool development = false);

}  // namespace jage::build
