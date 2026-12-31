#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Who uses an asset (manual 14, "Project window"; the command asset.users).
namespace jage::editor {

class Session;

// A file that names an asset or one of its sub-assets: a scene, a prefab, another asset or its import settings, data, code, project.json.
struct AssetUser { std::string asset, user; };  // paths: the asset below assets/, the user below the project
struct UncheckedFile { std::string path, why; };  // it may use them too: nobody could read it
struct AssetUsers {
    std::vector<AssetUser> users;
    std::vector<UncheckedFile> unchecked;
    bool cancelled = false;
    std::string error;  // non-empty when the search could not start or files kept changing during it
};
// Counters of the most recent project text search on a session (find references, move, rename, delete).
struct TextSearchStats {
    std::uint64_t files_scanned = 0;
    std::uint64_t files_read = 0;
    std::uint64_t stamp_hits = 0;
    std::uint64_t hash_hits = 0;
    std::uint64_t retries = 0;
    double duration_ms = 0.0;
};
[[nodiscard]] TextSearchStats last_text_search_stats(Session& s);

// The users of the assets at `paths` (a folder stands for its content), unsaved edits of open scenes included, leaving out the assets themselves.
[[nodiscard]] AssetUsers asset_users(Session& s, const std::vector<std::string>& paths);
// The same, `beside` the frame where the session has a window (Session::look_beside_frame); `then` hears it on this thread.
void find_asset_users(Session& s, const std::vector<std::string>& paths, bool beside, std::function<void(Session&, const AssetUsers&)> then);

}  // namespace jage::editor
