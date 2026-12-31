#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"

// Where texts of a project name assets: read by Find References and written by the moves (asset_references.cpp).
namespace jage::editor {
struct OpenDocument;
}  // namespace jage::editor

namespace jage::editor::text_refs {

struct PathHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
using PathSet = std::unordered_set<std::string, PathHash, std::equal_to<>>;
[[nodiscard]] std::shared_ptr<const PathSet> asset_paths(Session& s);  // every asset and folder below assets/

// The assets and folders given or named by a command, without a trailing slash, each once and none inside another.
[[nodiscard]] bool tidy_paths(Session& s, std::vector<std::string> given, std::vector<std::string>& out, std::string& error);
[[nodiscard]] bool read_paths(Session& s, const CommandArgs& a, std::vector<std::string>& out, std::string& error);
[[nodiscard]] bool asset_full(Session& s, std::string_view path, std::string& full, std::string& error);

enum class TextKind : std::uint8_t { Data, Markup, Style, Code };
enum class ParseMode : std::uint8_t { Data, Code, CodePython, Markup, Style };
[[nodiscard]] std::optional<TextKind> text_kind(std::string_view path);
[[nodiscard]] std::optional<ParseMode> parse_mode(std::string_view path);

// Parsed reference tokens of one text file, reusable across searches and identical files by content hash.
struct ParsedFile {
    std::vector<std::uint64_t> ids;       // sorted unique 16-hex-digit AssetId values
    std::vector<std::uint64_t> stables;   // those of them a "stable" key gives: the objects a scene file holds, sorted
    std::vector<std::string> strings;     // unique unescaped string literals in first-occurrence order
    std::vector<std::string> objects;     // what a scene file's own "objects" lists: the names of its object files
    bool derives = false;                 // JSON: its objects may have ids it does not give, as an instance's, one without "stable", or a text cut off
    std::vector<std::string> raw_links;   // raw decoded src= and url() targets in first-occurrence order
    bool has_resources = false;
};

class TextSearchCache;
[[nodiscard]] std::shared_ptr<TextSearchCache> text_search_cache(Session& s);
// Session-scoped test seam invoked once between the first pass and verification pass (empty clears it).
void set_text_search_mid_hook(Session& s, std::function<void(std::size_t done, std::size_t total)> hook);

// What one file of the project says about the assets a search looks for.
struct FileRefs {
    std::string path;                   // below the project
    core::ContentHash hash;             // of the bytes that were read
    std::vector<ValueChange> changes;   // a move: the values of a JSON file that follow
    std::optional<std::string> text;    // a move: the whole file as it reads afterwards
    std::vector<std::string> named;     // a move: what it names and nobody rewrites there
    std::string refusal;                // a move: why it cannot go on
    std::set<std::string> uses;         // a search for users: the assets it names
    std::string problem;                // why nobody can say what it names
    std::uint64_t scene_hash = 0;       // a move: a scene file's scene::file_hash as it was read
    [[nodiscard]] bool empty() const noexcept { return changes.empty() && !text && named.empty() && refusal.empty() && uses.empty() && problem.empty(); }
};

struct SearchOutcome {
    std::vector<FileRefs> files;
    std::optional<std::string> project_json;
    std::string project_json_problem;
    bool changed_during_search = false;
    bool out_of_time = false;  // the scope's deadline or stop came first
    std::uint64_t digest = 0;  // of every file looked at and what it holds: the same while none of them changes
    TextSearchStats stats;
};

// The files a search walks and what it may take of the machine.
struct SearchScope {
    std::vector<std::string> folders;  // below the project, nothing in them left out and each link a problem; none: all of it but links, hidden files and build folders
    std::string left_out;              // a folder in them that is not walked
    std::size_t threads = 8;
    std::int64_t deadline_ns = 0;      // of platform::monotonic_ns; 0: none
    const char* step = "Searching who uses the assets";
    std::shared_ptr<const std::atomic<bool>> stop;  // set: it ends as if its deadline had passed
};

// Called from worker threads: return true when `parsed` (and optional `loaded_text`) answered the file, or false to request full text from disk.
using CachedLook = std::function<bool(const std::string& path, const ParsedFile& parsed, const core::ContentHash& hash, const std::string* loaded_text, FileRefs& out)>;

// Walks the project, reuses settled stamps and content-hashed parses, and rechecks disk consistency at the end of the pass.
void search_texts(const std::string& project, const std::shared_ptr<TextSearchCache>& cache, const CachedLook& look, core::Work& work, SearchOutcome& out, const SearchScope& scope = {});

[[nodiscard]] std::string document_of(const std::string& path);
[[nodiscard]] std::string document_user_path(Session& s, const OpenDocument& d);
[[nodiscard]] bool scene_file(std::string_view path);
[[nodiscard]] std::string resolved_in(const std::string& folder, std::string_view ref);
// Every string between quotes of a JSON text or of code, unescaped; `single`: between single quotes too, as Python writes them.
void each_string(std::string_view text, const std::function<void(std::string_view)>& visit, bool single = false);
[[nodiscard]] std::string decoded(std::string text);

}  // namespace jage::editor::text_refs
