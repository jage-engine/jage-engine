#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "jage/editor/kept_store.hpp"
#include "jage/editor/unsaved_work.hpp"
#include "jage/scene/document.hpp"

// A document's files on the disk, read and kept on any thread (manual 14, "Saving documents").
namespace jage::editor {

// Their hashes; `seen` spares the unchanged ones a read, `others` takes what lies there and in no list of the document's files. `whole` false: files are missing.
[[nodiscard]] scene::FileHashes folder_files(const std::string& folder, std::map<std::string, SeenFile>* seen, scene::FileHashes* others = nullptr, bool* whole = nullptr);
// What the open version never had goes with its save, named for the question: another program's new object, or one that was repaired since the load.
[[nodiscard]] std::string removed_note(const std::string& folder, const scene::Document& open, const scene::FileHashes& known, const scene::FileHashes& now);
// The files in `from`, or an open version, as an entry of `store`, with the line that names it; false with the reason: nothing may replace them then.
[[nodiscard]] bool keep_files_in(const KeptStore& store, std::string_view name, std::string_view what, const std::string& from, std::string& said, std::string& error, std::string* entry = nullptr);
[[nodiscard]] bool keep_version(const KeptStore& store, std::string_view name, std::string_view what, const scene::Document& doc, std::string& said, std::string& error, std::string* entry = nullptr);
// Loaded whole, every object read: nothing less may replace an open version.
[[nodiscard]] std::unique_ptr<scene::Document> load_whole(const std::string& folder, std::string& error);

using Stables = std::unordered_set<std::uint64_t>;
// An open document of a streamed world. `doc`: what it holds, null for one that is as its files say; `saved`: they are the same.
struct OpenNeighbour { std::string name, relative; std::shared_ptr<const scene::Document> doc; bool saved = false; };
using HeldDocument = std::function<std::shared_ptr<const scene::Document>(const OpenDocument&)>;
// What `version` deleted of the files it began with (`base`), or does not have of `by`, without what another one of `world` holds: that was moved there or here.
[[nodiscard]] Stables deleted_in(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view name, const std::string& relative, const scene::Document& version, const scene::FileHashes* base, const scene::Document* by,
                                 const std::vector<OpenNeighbour>& world);
// An open version that is about to be replaced, as the window's thread hands it to a job. False with `error` when it cannot be kept: then nothing may replace it.
struct VersionToKeep {
    std::string name, relative;
    std::shared_ptr<const scene::Document> doc, by;  // by: the kept version that replaces it
    scene::FileHashes base;
    std::vector<std::string> moved_with;
    std::vector<OpenNeighbour> world;
    bool in_world = false;
    bool saved = false;  // nothing of it is unsaved: while its files are as it knows them they hold it
    std::map<std::string, SeenFile> seen;
    [[nodiscard]] bool keep(const KeptStore& store, const std::shared_ptr<const platform::ResolvedRoot>& root, std::int64_t step, std::string_view what, std::string& said, std::string& error);
};
// The state of the kept version in `entry`: its step, and in a streamed world what it deleted, else the scenes it exchanged objects with.
void note_kept_state(const std::string& entry, std::int64_t step, bool in_world, const Stables& deleted, const std::vector<std::string>& moved_with);

}  // namespace jage::editor
