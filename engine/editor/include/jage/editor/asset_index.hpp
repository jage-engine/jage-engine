#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"

// The project's assets in the order people read them: folders and names sorted once per change of the database (manual 14, "Project window").
namespace jage::editor {

class Session;

enum class AssetSort : std::uint8_t { Name, Type, Date, Size };
[[nodiscard]] std::string_view asset_sort_name(AssetSort sort) noexcept;
[[nodiscard]] bool parse_asset_sort(std::string_view text, AssetSort& out) noexcept;

struct AssetItem {
    std::string path, name, type;   // type: "material" of a .material.json, a tool file's name for people, else the importer's kind
    std::string module;             // the package whose tools open it, of a tool file
    bool module_held = false;       // this engine holds that package's module
    std::string name_key;           // text::natural_key of the name
    std::string fold;               // text::fold_for_search of the path
    std::uint32_t fold_name = 0;    // where the name starts in fold
    std::uint32_t folder = 0;
    assets::AssetId id;
    assets::Kind kind = assets::Kind::Unknown;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    bool imported = false, in_flight = false;
    std::string error;
    std::vector<std::string> same_id;  // the other files that give its id too, or one of its parts' (command asset.new_id)
    [[nodiscard]] bool waits() const noexcept { return !module.empty() && !module_held; }
    [[nodiscard]] std::string waits_text() const { return "opens with the module " + module + ", which is not in this engine"; }
};
struct AssetFolder {
    std::string path, name, name_key;
    std::uint32_t parent = 0;
    int depth = 0;                        // 0 for the assets folder itself
    std::vector<std::uint32_t> folders;   // by name
    std::vector<std::uint32_t> assets;    // by name
};

class AssetIndex {
public:
    static constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    void rebuild(const assets::Database& db) { rebuild(db.contents()); }
    void rebuild(const assets::Database::Contents& of);  // on any thread
    void take(AssetIndex&& built);  // one rebuilt elsewhere, counted as this one's next rebuild
    void clear();
    [[nodiscard]] const std::vector<AssetItem>& items() const noexcept JAGE_LIFETIMEBOUND { return items_; }
    [[nodiscard]] const std::vector<AssetFolder>& folders() const noexcept JAGE_LIFETIMEBOUND { return folders_; }  // [0] is assets/
    [[nodiscard]] const std::vector<assets::IdClash>& clashes() const noexcept JAGE_LIFETIMEBOUND { return clashes_; }  // the ids two files give
    [[nodiscard]] std::uint32_t folder(std::string_view path) const;  // kNone when there is none
    [[nodiscard]] std::uint32_t item(std::string_view path) const;
    // The nearest folder of `path` that exists: the folder itself, else a parent.
    [[nodiscard]] std::uint32_t nearest_folder(std::string_view path) const;
    void sort(std::vector<std::uint32_t>& items, AssetSort by, bool descending) const;
    // Every item whose folded path holds each word of `query`, names before paths; "*.png" and "props/*" are patterns, "t:material" keeps types starting so.
    [[nodiscard]] std::vector<std::uint32_t> search(std::string_view query, std::string_view kind, AssetSort by, bool descending) const;
    [[nodiscard]] std::uint64_t rebuilds() const noexcept { return rebuilds_; }

private:
    struct PathHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    using PathMap = std::unordered_map<std::string, std::uint32_t, PathHash, std::equal_to<>>;
    std::uint32_t add_folder(std::string_view path);
    [[nodiscard]] bool before(const AssetItem& a, const AssetItem& b, AssetSort by) const;
    std::vector<AssetItem> items_;
    std::vector<AssetFolder> folders_;
    std::vector<assets::IdClash> clashes_;
    PathMap folder_at_, item_at_;
    std::uint64_t rebuilds_ = 0;
};

// The session's index, rebuilt when the database changed since the last call.
[[nodiscard]] const AssetIndex& asset_index(Session& s JAGE_LIFETIMEBOUND);
// For what a window shows: the index as last built, and a job that builds the next one when the database moved on, taken between two frames.
// Without a window, and in a project that has none yet, the same as asset_index().
[[nodiscard]] const AssetIndex& asset_index_shown(Session& s JAGE_LIFETIMEBOUND);
// An index built beside the frame from the database at `database` and `folders` (its two revisions): the session's from now on, unless the
// database moved on since. On the window's thread.
void adopt_asset_index(Session& s, AssetIndex&& built, std::uint64_t database, std::uint64_t folders);

// The project's own asset files whose paths end so, below the folder `below`, sorted: in a window as the asset database has them, without one from the folders.
[[nodiscard]] std::vector<std::string> assets_ending(Session& s, std::string_view ending, std::string_view below = {}, bool packages = false);
[[nodiscard]] std::vector<std::string> asset_files_ending(Session& s, std::string_view ending);  // with their full paths

// How the Project window shows the assets, kept per project in the preferences (command asset.view).
struct AssetView {
    std::string folder;                 // "" assets/, "*" every asset, "#scripts" the scripts
    std::vector<std::string> unfolded;  // the tree's open folders
    AssetSort sort = AssetSort::Name;
    bool descending = false;
    bool thumbnails = false;
    float thumb = 96;                   // points
    float tree_width = 200;             // points
    [[nodiscard]] bool open(std::string_view path) const;
    void set_open(std::string_view path, bool on);
    void reveal(std::string_view path);  // opens every folder above `path`
};
inline constexpr float kThumbSmallest = 48, kThumbLargest = 192, kTreeNarrowest = 80, kTreeWidest = 800;
[[nodiscard]] AssetView asset_view(const Session& s);
void store_asset_view(Session& s, const AssetView& view, bool save = true);  // the preferences keep it

}  // namespace jage::editor
