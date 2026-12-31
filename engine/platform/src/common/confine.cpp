// The rule on the processes an MCP call starts and on a jage started by one (manual 04, "Children of an MCP call").
#include "jage/platform/confine.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <utility>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "role_folder_internal.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace jage::platform {

struct detail::ConfinementNode {
    Confinement given;
    std::vector<std::string> write;  // `given` with the resolved spelling of each folder
    std::vector<std::string> read;
    std::vector<std::string> game;                  // the game's folders, reached where `plays` is set
    bool plays = false;
    std::shared_ptr<const ConfinementNode> play{};  // the same for the play the call runs; null without game folders

    static const EngineRootAccess* next(const EngineRootAccess& a) noexcept { return a.outer_; }
    static const std::string& folder(const EngineRootAccess& a) noexcept { return a.folder_; }
    static bool everywhere(const EngineRootAccess& a) noexcept { return a.everywhere_; }
    static bool writes(const EngineRootAccess& a) noexcept { return a.write_; }
};

namespace {
constinit thread_local const std::shared_ptr<const detail::ConfinementNode>* t_confinement = nullptr;
constinit thread_local const EngineRootAccess* t_engine = nullptr;
constinit thread_local bool t_applied = false;
constinit thread_local bool t_unchecked = false;  // the check's own file calls
constinit thread_local bool t_refused = false;
constinit thread_local std::uint64_t t_files_asked = 0;
std::atomic<const detail::ConfinementNode*> g_process{nullptr};

struct Unchecked {
    bool outer = t_unchecked;
    Unchecked() noexcept { t_unchecked = true; }
    ~Unchecked() { t_unchecked = outer; }
    Unchecked(const Unchecked&) = delete;
    Unchecked& operator=(const Unchecked&) = delete;
};

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string listed(std::span<const std::string> folders) {
    std::string out;
    for (const std::string& f : folders) out += (out.empty() ? "" : ", ") + detail::quoted(f);
    return out;
}
// a program file or a link to one; `target` is the file a link leads to
bool runnable(const std::string& file, std::string& target) {
#if defined(_WIN32)
    return detail::linked_program(file, target);
#else
    target = resolved_path(file);  // sh is a link on Linux
    return is_executable(file) && ::access(file.c_str(), X_OK) == 0;
#endif
}
// `path` as two names of one place are compared
std::string compared(std::string path) {
#if defined(_WIN32)
    std::replace(path.begin(), path.end(), '\\', '/');
    return ascii_lower(path);
#else
    return path;
#endif
}
// an entry's volume and its number there, the same under every name it has; false where the system gives none
using DiskId = std::pair<std::uint64_t, std::uint64_t>;
bool disk_id(const std::string& path, DiskId& out) {
#if defined(_WIN32)
    return detail::disk_number(path, out.first, out.second);
#else
    struct ::stat st{};
    if (::stat(path.c_str(), &st) != 0 || st.st_ino == 0) return false;
    out = {static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
    return true;
#endif
}
std::string place_of(std::string_view path, bool entry_itself);
// the folders a call may write, there yet or not, by their names and by what they are on disk
struct Written {
    std::vector<std::string> names;
    std::vector<DiskId> ids;
    explicit Written(std::span<const std::string> folders) {
        for (const std::string& f : folders) {
            if (f.empty()) continue;
            names.push_back(compared(f));
            if (std::string real = place_of(f, false); !real.empty()) names.push_back(compared(std::move(real)));
            if (DiskId id; disk_id(f, id)) ids.push_back(id);
        }
    }
    [[nodiscard]] bool named(const std::string& path) const {
        return std::any_of(names.begin(), names.end(), [at = compared(path)](const std::string& f) { return detail::root_contains(at, f); });
    }
    // `at` is one of them under any name, or lies below one by its name
    [[nodiscard]] bool holds(const std::string& at) const {
        DiskId id;
        return named(at) || (!ids.empty() && disk_id(at, id) && std::find(ids.begin(), ids.end(), id) != ids.end());
    }
};
// the length of an absolute path's root, its slash included: "/", "C:/" or "//server/share/"
std::size_t root_length(std::string_view path) noexcept {
#if defined(_WIN32)
    if (!path.starts_with("//")) return std::min<std::size_t>(3, path.size());
    const std::size_t server = path.find('/', 2), share = server == std::string_view::npos ? server : path.find('/', server + 1);
    return share == std::string_view::npos ? path.size() : share + 1;
#else
    return std::min<std::size_t>(1, path.size());
#endif
}
void to_parent(std::string& folder) {
    const std::size_t root = root_length(folder);
    const std::size_t slash = folder.rfind('/');
    if (folder.size() > root) folder.resize(slash == std::string::npos ? root : std::max(root, slash));
}
enum class Way : std::uint8_t { Clear, Held, Lost };
// `path` followed from its root one name at a time to `at`: Held when a write folder holds its end, a link on it or a folder it leaves by "..", Lost when it cannot be followed
Way way_of(std::string_view path, const Written& written, std::string& at) {
    std::string rest(path), next;
#if defined(_WIN32)
    rest = normalize(rest);  // Windows folds ".." in the text before it looks at a link
    if (rest.starts_with('/') && !rest.starts_with("//")) rest.insert(0, current_directory().substr(0, 2));
    if (!rest.starts_with("//") && (rest.size() < 3 || rest[1] != ':' || rest[2] != '/')) return Way::Held;  // "C:x" hangs on the drive's working folder
#endif
    std::size_t inside = 0;  // the length of `at` where the way entered a write folder, 0 outside
    const auto from_root = [&](std::string& whole) {
        const std::size_t root = root_length(whole);
        at = whole.substr(0, root);
        whole.erase(0, root);
        inside = written.holds(at) || written.named(resolved_path(at)) ? at.size() : 0;
    };
    from_root(rest);
    for (int hops = 0; !rest.empty();) {
        const std::size_t cut = std::min(rest.find('/'), rest.size());
        const std::string part = rest.substr(0, cut);
        rest.erase(0, cut + 1);
        if (part.empty() || part == ".") continue;
        if (part == "..") {  // `at` holds no link, so this is the parent on disk
            if (inside != 0 && at.size() > inside) return Way::Held;
            to_parent(at);
            if (at.size() < inside) inside = 0;
            continue;
        }
        std::string place = at + (at.back() == '/' ? "" : "/") + part;
        const detail::EntryKind kind = detail::entry_kind(place);
        // a reparse entry whose folder may not be listed can still be a link: reading it decides
        const bool link = (kind == detail::EntryKind::Link || kind == detail::EntryKind::Reparse) && read_directory_link(place, next);
        if (!link && (kind == detail::EntryKind::Plain || kind == detail::EntryKind::Reparse)) {
            at = std::move(place);
            if (inside == 0 && written.holds(at)) inside = at.size();
            continue;
        }
        const std::string soon = rest.empty() ? place : place + "/" + rest;
        if (inside != 0 || (!link && (written.named(soon) || written.named(place_of(soon, false))))) return Way::Held;
        if (!link || ++hops > 64) return Way::Lost;
#if defined(_WIN32)
        if (next.starts_with("Volume{")) next.insert(0, "//?/");
        if (next.starts_with('/') && !next.starts_with("//")) {  // rooted on the link's own drive or share
            std::string drive = at.substr(0, root_length(at));
            if (drive.ends_with('/')) drive.pop_back();
            next.insert(0, drive);
        }
        next = normalize(next);  // Windows folds a target's inner '..' in the text
#endif
        if (is_absolute(next)) from_root(next);
        rest = next + "/" + rest;
    }
    return inside != 0 ? Way::Held : Way::Clear;
}
// whether a write folder has a part in what `program` starts; `target` is the file it `runs` now, and a way to that which cannot be followed or ends elsewhere counts
bool leads_into(const std::string& program, const std::string& target, bool runs, const Written& written) {
    std::string end, other;
    const Way way = way_of(program, written, end);
    if (way == Way::Held || !runs) return way == Way::Held;  // a program that is not there or does not run fails at its start
    if (way == Way::Lost) return true;
    const std::string last = resolved_path(end);
    // a Store alias does not open itself: the program it names is followed
    if (last.empty()) return detail::entry_kind(end) != detail::EntryKind::Reparse || way_of(target, written, other) == Way::Held;
    if (written.named(last)) return true;
    DiskId ended, meant;
    return disk_id(last, ended) && disk_id(target, meant) ? ended != meant : compared(last) != compared(resolved_path(target));
}
#if defined(_WIN32)
constexpr char kPathSeparator = ';';
#else
constexpr char kPathSeparator = ':';
#endif
// a program named without a folder, through the absolute entries of PATH; empty when none holds it, `skipped` a link left out
std::string on_absolute_path(std::string_view program, const Written& written, std::string& skipped) {
    std::string path;
    if (!get_env("PATH", path)) return {};
#if defined(_WIN32)
    const std::string_view endings[] = {"", ".exe", ".com"};
#else
    const std::string_view endings[] = {""};
#endif
    for (std::size_t start = 0; start <= path.size();) {
        const std::size_t end = std::min(path.find(kPathSeparator, start), path.size());
        const std::string_view entry = std::string_view(path).substr(start, end - start);
        start = end + 1;
        if (entry.empty() || !is_absolute(entry)) continue;
        for (const std::string_view ending : endings) {
            std::string candidate = join(entry, std::string(program) + std::string(ending)), target;
#if defined(_WIN32)
            std::replace(candidate.begin(), candidate.end(), '/', '\\');  // cmd.exe reads the /c of system32/cmd.exe as its option
#endif
            if (!runnable(candidate, target)) continue;
            if (!leads_into(candidate, target, true, written)) return candidate;
            skipped = std::move(candidate);
        }
    }
    return {};
}
bool names_a_folder(std::string_view program) noexcept {
#if defined(_WIN32)
    return program.find_first_of("/\\:") != std::string_view::npos;
#else
    return program.find('/') != std::string_view::npos;
#endif
}

std::shared_ptr<const detail::ConfinementNode> make_node(Confinement given) {
    const Unchecked own;
    auto node = std::make_shared<detail::ConfinementNode>();
    const auto both = [](const std::vector<std::string>& folders, std::vector<std::string>& out) {
        for (const std::string& f : folders) {
            out.push_back(f);
            if (std::string r = resolved_path(f); !r.empty() && r != f) out.push_back(std::move(r));
        }
    };
    both(given.folders, node->write);
    both(given.game_folders, node->game);
    both(given.read, node->read);
    node->given = std::move(given);
    if (!node->game.empty()) {
        auto play = std::make_shared<detail::ConfinementNode>(*node);
        play->plays = true;
        node->play = std::move(play);
    }
    return node;
}
// below <game folder>/annotations: the packaged build's inbox is no place of the play either
bool packaged_inbox(std::string_view place, std::span<const std::string> game) {
    return std::any_of(game.begin(), game.end(), [&](const std::string& f) {
        if (!detail::root_contains(place, f)) return false;
        std::string_view rest = place.substr(std::min(f.size(), place.size()));
        while (rest.starts_with('/')) rest.remove_prefix(1);
        return ascii_lower(rest.substr(0, rest.find('/'))) == "annotations";
    });
}
// `path` made absolute and its deepest existing part resolved; empty when that cannot be said
std::string place_of(std::string_view path, bool entry_itself) {
    std::string at = is_absolute(path) ? std::string(path) : join(current_directory(), path);
#if defined(_WIN32)
    at = normalize(at);
#endif
    while (at.size() > 1 && at.back() == '/') at.pop_back();
    std::string rest;
    if (entry_itself) {
        rest = std::string(file_name(at));
        if (rest == ".." || rest == ".") return {};
        at = std::string(parent_path(at));
    }
    for (;;) {
        const detail::EntryKind kind = detail::entry_kind(at);
        if (kind != detail::EntryKind::Missing) {
            std::string full = resolved_path(at);
            if (full.empty()) return {};  // a link to nothing, or a folder this process may not enter
            if (rest.empty()) return full;
            return full + (full.back() == '/' ? "" : "/") + rest;
        }
        const std::string name(file_name(at));
        std::string up(parent_path(at));
        if (name == ".." || up.empty() || up.size() >= at.size()) return {};
        if (!name.empty() && name != ".") rest = rest.empty() ? name : name + "/" + rest;
        at = std::move(up);
    }
}
bool below_any(const std::string& place, std::span<const std::string> folders) {
    return std::any_of(folders.begin(), folders.end(), [&](const std::string& f) { return detail::root_contains(place, f); });
}
// the engine's own files, which hold nothing of the user: below the folders that hold this program's share/jage, or a checkout's sources and build
const std::vector<std::string>& install_folders() {
    static const std::vector<std::string>* const folders = [] {
        const Unchecked own;
        auto* out = new std::vector<std::string>;
        std::string at = resolved_path(executable_directory());
        if (!at.empty()) out->push_back(at);
        for (int up = 0; up < 6 && !at.empty(); ++up) {
            if (is_directory(join(at, "share/jage")))
                for (const char* part : {"share", "lib", "bin", "csharp", "dotnet", "player"}) out->push_back(join(at, part));
            if (exists(join(at, "CMakePresets.json")) && is_directory(join(at, "engine/platform")))
                for (const char* part : {"engine", "templates", "docs", "csharp", "build", "tools"}) out->push_back(join(at, part));
            std::string parent(parent_path(at));
            if (parent.size() >= at.size()) break;
            at = std::move(parent);
        }
        return out;
    }();
    return *folders;
}
bool process_temp_part(const std::string& place) {
    static const std::string* const root = [] {
        const Unchecked own;
        std::string t = resolved_path(temp_directory());
        if (!t.empty() && t.back() != '/') t += '/';
        return new std::string(std::move(t));
    }();
    return !root->empty() && place.starts_with(*root) && std::string_view(place).substr(root->size()).starts_with(std::string(kTempPrefix) + std::to_string(current_process_id()) + "-");
}
// Whether a program of the system or an installed application is there says nothing of the user; its bytes stay unread.
bool system_place(const std::string& place) {
#if defined(_WIN32)
    static const std::vector<std::string>* const folders = [] {
        auto* out = new std::vector<std::string>;
        const Unchecked own;
        for (const char* name : {"SystemRoot", "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"})
            if (std::string v; get_env(name, v) && is_absolute(v))
                if (std::string at = resolved_path(v); !at.empty()) out->push_back(std::move(at));
        return out;
    }();
#else
    static const std::vector<std::string>* const folders = new std::vector<std::string>{"/usr", "/bin", "/sbin", "/lib", "/lib64", "/System/Library", "/System/Applications", "/Applications", "/Library/Fonts", "/Library/Developer", "/opt"};
#endif
    return below_any(place, *folders);
}
// Windows spells PATH as Path and takes either
bool same_variable(std::string_view a, std::string_view b) {
#if defined(_WIN32)
    return ascii_lower(a) == ascii_lower(b);
#else
    return a == b;
#endif
}
// the first link in the folder `entry` that a write folder has a part in, by the rule for a program; false when there is none
bool link_into(const std::string& entry, const Written& written, std::string& why) {
    std::vector<FileInfo> names;
    if (!list_directory_all(entry, names) && exists(entry)) {
        why = "it cannot be listed";
        return true;
    }
    for (const FileInfo& f : names) {
        std::string target;
        const std::string file = join(entry, f.name);
        if (!f.link || !leads_into(file, target, runnable(file, target), written)) continue;
        why = detail::quoted(f.name) + " in it leads into a folder the call may write";
        return true;
    }
    return false;
}
// PATH without its empty and relative entries, those a write folder has a part in and those with a link into one, by the rule for a program
std::string child_path(const std::string& path, const Written& written) {
    std::string out, at, why;
    for (std::size_t start = 0; start <= path.size();) {
        const std::size_t end = std::min(path.find(kPathSeparator, start), path.size());
        const std::string entry = path.substr(start, end - start);
        start = end + 1;
        if (entry.empty() || !is_absolute(entry) || way_of(entry, written, at) == Way::Held || written.named(resolved_path(entry))) continue;
        if (link_into(entry, written, why)) {
            core::emit(core::Severity::Warning, "platform", "a child of this MCP call gets PATH without " + detail::quoted(entry) + ": " + why);
            continue;
        }
        (out.empty() ? out : out += kPathSeparator) += entry;
    }
    return out;
}
const detail::ConfinementNode* held_node() noexcept { return t_confinement != nullptr ? t_confinement->get() : g_process.load(std::memory_order_acquire); }
}  // namespace

ConfinementScope::ConfinementScope(Confinement given) : outer_(t_confinement) {
    Confinement own;
    for (std::string& f : given.folders) own.folders.push_back(normalize_as_used(f));
    for (std::string& f : given.read) own.read.push_back(normalize_as_used(f));
    own.no_code = given.no_code;
    own.game = std::move(given.game);
    for (std::string& f : given.game_folders) own.game_folders.push_back(normalize_as_used(f));
    if (const Confinement* held = platform::confinement(); held != nullptr) {
        const Unchecked look;
        std::vector<std::string> reach = held->folders;
        reach.insert(reach.end(), held->read.begin(), held->read.end());
        std::vector<std::string> read = narrowed(own.read, reach);
        for (std::string& f : narrowed(own.folders, held->read))
            if (std::find(read.begin(), read.end(), f) == read.end()) read.push_back(std::move(f));
        own.folders = narrowed(own.folders, held->folders);
        own.read = std::move(read);
        own.no_code = own.no_code || held->no_code;
        if (held->game) {
            own.game = held->game;
            own.game_folders = held->game_folders;
        } else {
            own.game_folders = narrowed(own.game_folders, held->folders);
        }
    }
    held_ = make_node(std::move(own));
    t_confinement = &held_;
}
ConfinementScope::~ConfinementScope() { t_confinement = outer_; }


EngineRootAccess::EngineRootAccess(EngineRoot root, std::string_view folder, bool write) : root_(root), write_(write), active_(held_node() != nullptr && !folder.empty()), outer_(t_engine) {
    if (!active_) return;
    const Unchecked own;
    folder_ = place_of(folder, false);
    active_ = !folder_.empty();
    if (active_) t_engine = this;
}
EngineRootAccess::EngineRootAccess(EngineRoot root, EveryFolder) : root_(root), write_(false), active_(held_node() != nullptr), everywhere_(true), outer_(t_engine) {
    if (active_) t_engine = this;
}
namespace {
bool own_user_folder(std::string_view folder) {
    if (held_node() == nullptr || folder.empty() || has_parent_segment(folder)) return false;
    const Unchecked own;
    const std::string place = place_of(folder, false);
    if (place.empty()) return false;
    for (const std::string& f : {engine_cache_directory(), engine_data_directory(), engine_local_data_directory()})
        if (const std::string root = place_of(f, false); !root.empty() && place != root && detail::root_contains(place, root)) return true;  // it may not be there yet
    return false;
}
struct EngineReads {
    std::shared_mutex mutex;
    std::vector<std::string> folders, without;
};
EngineReads& engine_reads() {
    static EngineReads* const r = new EngineReads;
    return *r;
}
bool below_engine_reads(const std::string& place) {
    EngineReads& r = engine_reads();
    const std::shared_lock lock(r.mutex);
    return below_any(place, r.folders) && !below_any(place, r.without);
}
}  // namespace

EngineRootAccess::EngineRootAccess(EngineRoot root, std::string_view folder, EngineFolderOnly) : root_(root), write_(true), active_(own_user_folder(folder)), outer_(t_engine) {
    if (!active_) return;
    const Unchecked own;
    folder_ = place_of(folder, false);
    t_engine = this;
}
bool make_folder_of(std::string_view file) {
    const std::string folder(parent_path(file));
    std::optional<EngineRootAccess> own;
    if (confined()) {
        const Unchecked look;
        const std::string place = place_of(folder, false);
        for (const std::string& f : {engine_data_directory(), engine_local_data_directory()})
            if (!own && !place.empty() && place == place_of(f, false)) own.emplace(EngineRoot::Platform, folder);
    }
    return folder.empty() || create_directories(folder);
}
void admit_engine_reads(std::string_view folder, std::initializer_list<std::string_view> without) {
    const Unchecked own;
    std::string place = place_of(folder, false);
    if (place.empty()) return;
    EngineReads& r = engine_reads();
    const std::unique_lock lock(r.mutex);
    if (std::find(r.folders.begin(), r.folders.end(), place) != r.folders.end()) return;
    for (const std::string_view name : without) r.without.push_back(place + "/" + std::string(name));
    r.folders.push_back(std::move(place));
}
EngineRootAccess::~EngineRootAccess() { if (active_) t_engine = outer_; }

CallMarks CallMarks::current() noexcept {
    CallMarks out;
    if (t_confinement != nullptr) out.confinement_ = *t_confinement;
    out.calls_ = core::thread_mcp_calls();
    return out;
}
CallMarks CallMarks::of_play() const {
    CallMarks out = *this;
    if (confinement_ != nullptr && confinement_->play != nullptr) out.confinement_ = confinement_->play;
    return out;
}
CallMarksScope::CallMarksScope(CallMarks marks) noexcept
    : marks_(std::move(marks)), outer_(t_confinement), outer_engine_(std::exchange(t_engine, nullptr)), outer_calls_(core::thread_mcp_calls()) {
    t_confinement = marks_.confinement_ != nullptr ? &marks_.confinement_ : nullptr;
    core::set_thread_mcp_calls(marks_.calls_);
}
CallMarksScope::~CallMarksScope() {
    t_confinement = outer_;
    t_engine = outer_engine_;
    core::set_thread_mcp_calls(outer_calls_);
}

const Confinement* confinement() noexcept {
    const detail::ConfinementNode* node = held_node();
    return node != nullptr ? &node->given : nullptr;
}
bool confined() noexcept { return held_node() != nullptr; }
void process_plays() noexcept {
    if (const detail::ConfinementNode* node = g_process.load(std::memory_order_acquire); node != nullptr && node->play != nullptr) g_process.store(node->play.get(), std::memory_order_release);
}
bool detail::reaches_game_folders() noexcept {
    const ConfinementNode* node = held_node();
    return node == nullptr || node->plays;
}
bool refused_by_confinement() noexcept { return t_refused && held_node() != nullptr; }

std::string detail::outside_text(std::string_view path) {
    return (closed_to_this_job(path) ? "its project is closed: " : "outside the folders this MCP server may use: ") + std::string(path);
}

std::uint64_t detail::files_asked() noexcept { return t_files_asked; }

bool detail::refused_path(std::string_view path, FileUse use) {
    ++t_files_asked;
    if (t_unchecked) return false;
    const bool write = use == FileUse::Write || use == FileUse::WriteLink;
    if (write && refused_by_closing(path)) {
        t_refused = false;
        return true;
    }
    const ConfinementNode* node = held_node();
    if (node == nullptr) return false;
    t_refused = false;
    const Unchecked own;
    const std::string place = place_of(path, use == FileUse::WriteLink || use == FileUse::LookLink);
    if (!place.empty()) {
        if ((use == FileUse::Look || use == FileUse::LookLink) && system_place(place)) return false;
        if (below_any(place, node->write) || (!write && below_any(place, node->read))) return false;
        if (node->plays && below_any(place, node->game) && !packaged_inbox(place, node->game)) return false;
        if (process_temp_part(place) || (!write && (below_any(place, install_folders()) || below_engine_reads(place)))) return false;
    }
    for (const EngineRootAccess* a = t_engine; a != nullptr; a = ConfinementNode::next(*a)) {
        const std::string& folder = ConfinementNode::folder(*a);
        if (write && !ConfinementNode::writes(*a)) continue;
        if (ConfinementNode::everywhere(*a) || (!place.empty() && root_contains(place, folder))) return false;
    }
    t_refused = true;
    if (use != FileUse::Look && use != FileUse::LookLink) core::emit(core::Severity::Warning, "platform", outside_text(path));
    return true;
}

namespace {
// a bare name is the system's own library, except where the working folder holds the file: loaders look there too
bool in_working_folder(std::string_view name) {
    const Unchecked own;
    const std::string file = join(current_directory(), name);
#if defined(_WIN32)
    if (exists(file + ".dll")) return true;
#endif
    return exists(file);
}
}  // namespace

bool detail::refused_library(std::string_view path, std::string& error) {
    const ConfinementNode* node = held_node();
    if (node == nullptr || t_unchecked || (!names_a_folder(path) && !in_working_folder(path))) return false;
    if (node->given.no_code) {
        const Unchecked own;
        const std::string place = place_of(path, false);
        if (!place.empty() && below_any(place, install_folders())) return false;
        t_refused = true;
        error = std::string(path) + " is project code; this MCP server was started with --no-code";
        return true;
    }
    if (!refused_path(path, FileUse::Read)) return false;
    error = outside_text(path);
    return true;
}

namespace {
bool inside_as_written(std::string_view path, const std::string& folder, std::string& why) {
    const ResolvedRoot root{folder};
    std::string relative, full;
    return root.relative_of(path, relative, why) && root.inside(relative, full, why, FolderItself::Allowed);
}
bool plain_names(std::string_view path) noexcept {
#if defined(_WIN32)
    for (std::size_t i = 1; i <= path.size(); ++i)
        if ((i == path.size() || path[i] == '/' || path[i] == '\\') && (path[i - 1] == '.' || path[i - 1] == ' ')) return false;
#endif
    return path.find('\0') == std::string_view::npos && !has_parent_segment(path);
}
// `path` below `folder` when one of the folders on its way is `folder` under another name, as /tmp and /private/tmp; the rest is checked as written
bool inside_by_another_name(std::string_view path, const std::string& folder, std::string& why) {
    const std::string real = resolved_path(folder);
    if (real.empty() || !plain_names(path)) return false;
    const std::string whole = normalize_as_used(path);
#if defined(_WIN32)
    if (!whole.starts_with("//") && !(whole.size() >= 3 && whole[1] == ':' && whole[2] == '/')) return false;  // "C:x" hangs on the drive's working folder
#endif
    for (std::string at = whole;;) {
        if (resolved_path(at) == real) return inside_as_written(real + whole.substr(at.size()), real, why);
        const std::size_t before = at.size();
        to_parent(at);
        if (at.size() == before || at.size() <= root_length(at)) return false;
    }
}
}  // namespace

std::vector<std::string> narrowed(std::span<const std::string> inner, std::span<const std::string> outer) {
    std::vector<std::string> out;
    const auto add = [&out](const std::string& f) {
        if (std::find(out.begin(), out.end(), f) == out.end()) out.push_back(f);
    };
    std::string why;
    for (const std::string& f : inner) {
        // a folder inside under another name is kept by the name it has on disk, which no link moves later
        const auto kept = [&why](const std::string& folder, const std::string& in) -> std::string {
            if (inside_as_written(folder, in, why)) return folder;
            std::string real = resolved_path(folder);
            return !real.empty() && inside_as_written(real, resolved_path(in), why) ? real : std::string();
        };
        bool whole = false;
        for (const std::string& o : outer)
            if (const std::string k = kept(f, o); !whole && !k.empty()) { add(k); whole = true; }
        if (whole) continue;
        for (const std::string& o : outer)
            if (const std::string k = kept(o, f); !k.empty()) add(k);
    }
    return out;
}

namespace {
bool ordinary_folder_name(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ') return false;
    if (std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos; })) return false;
    std::string head(name.substr(0, name.find('.')));
    while (!head.empty() && head.back() == ' ') head.pop_back();
    const auto lower = [](std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return s; };
    head = lower(std::move(head));
    for (const std::string_view device : {"con", "prn", "aux", "nul", "conin$", "conout$"}) if (head == device) return false;
    if (head.starts_with("com") || head.starts_with("lpt")) {
        const std::string_view digit = std::string_view(head).substr(3);
        if ((digit.size() == 1 && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" || digit == "\xC2\xB2" || digit == "\xC2\xB3") return false;
    }
    return lower(std::string(name)) != lower(std::string(kEngineFolder));
}
}  // namespace

std::string game_folder_refusal(std::string_view name) {
    if (ordinary_folder_name(name))
        return "the game's folder " + detail::quoted(name) + " in the user's data holds files that no start of this game wrote, or is no folder of its own: play the game once yourself when they are "
               "its own, else set the project's product_name to another name";
    return "the game's folder name " + detail::quoted(name) + " is not one ordinary folder name of its own; set the project's product_name (or its name) to one";
}
bool admit_game(std::string_view name, Confinement& out) {
    out.game = std::string();
    out.game_folders.clear();
    if (!ordinary_folder_name(name)) return false;
    std::vector<std::string> engine;
    for (const std::string& own : {engine_data_directory(), engine_local_data_directory(), engine_cache_directory()}) {
        engine.push_back(place_of(own, false));
        if (engine.back().empty()) return false;
    }
    std::vector<std::string> folders;
    for (const std::string& f : {user_data_directory(name), user_local_data_directory(name), user_cache_directory(name)}) {
        // the folder named for the game: on Windows the cache lies one level below it
        const std::string own = file_name(f) == name ? f : std::string(parent_path(f));
        const std::string at = place_of(own, false), parent = place_of(parent_path(own), false);  // a new user has none of them yet
        if (at.empty() || parent.empty() || std::string(parent_path(at)) != parent) return false;
        for (const std::string& e : engine) if (detail::root_contains(at, e) || detail::root_contains(e, at)) return false;
        if (std::find(folders.begin(), folders.end(), at) == folders.end()) folders.push_back(at);
    }
    // another program's folder has the name too, as "Google": a folder that holds files is the game's when a start of it left its mark in one of them
    if (std::none_of(folders.begin(), folders.end(), &detail::marked_game_folder) && !std::all_of(folders.begin(), folders.end(), [](const std::string& f) { return !exists(f) || detail::holds_no_file(f); })) return false;
    out.game = std::string(name);
    out.game_folders = std::move(folders);
    return true;
}
std::string confined_game_name(std::string_view product, std::string& error) {
    const Confinement* held = confinement();
    if (held == nullptr || !held->game) return std::string(product);
    if (held->game->empty()) error = game_folder_refusal(product);
    return *held->game;
}

bool adopt_confinement(bool& confined, std::string& error) {
    confined = false;
    detail::leave_working_folder_out();
    std::string value;
    if (!get_env(kConfineVariable, value)) return true;
    confined = true;
    core::json::Value doc;
    core::json::ParseError perr;
    const bool parsed = core::json::parse(value, doc, perr) && doc.type() == core::json::Type::Object;
    // an absent read list is an empty one; folders may be empty too, a confinement that lets the child write nothing
    const auto take = [](const core::json::Value* list, bool required, std::vector<std::string>& out) {
        if (list == nullptr) return !required;
        if (list->type() != core::json::Type::Array) return false;
        for (const core::json::Value& f : list->as_array()) {
            if (f.type() != core::json::Type::String || !is_absolute(f.as_string())) return false;
            out.push_back(normalize_as_used(f.as_string()));
        }
        return true;
    };
    Confinement taken;
    const core::json::Value* no_code = parsed ? doc.find("no_code") : nullptr;
    const core::json::Value* game = parsed ? doc.find("game") : nullptr;
    if (!parsed || !take(doc.find("folders"), true, taken.folders) || !take(doc.find("read"), false, taken.read) || (no_code != nullptr && no_code->type() != core::json::Type::Bool) ||
        (game != nullptr && game->type() != core::json::Type::String) || !take(doc.find("game_folders"), false, taken.game_folders)) {
        error = std::string(kConfineVariable) + " does not hold {\"folders\": [...], \"read\": [...], \"no_code\": true} with absolute folders: " + detail::quoted(value);
        return false;
    }
    taken.no_code = no_code != nullptr && no_code->as_bool();
    if (game != nullptr) taken.game = game->as_string();
    static std::shared_ptr<const detail::ConfinementNode>* const held = new std::shared_ptr<const detail::ConfinementNode>(make_node(std::move(taken)));  // until the process ends
    g_process.store(held->get(), std::memory_order_release);
    return true;
}

std::string confinement_value(const Confinement& given) {
    const auto list = [](std::span<const std::string> folders) {
        core::json::Array out;
        for (const std::string& f : folders) out.emplace_back(core::json::Value(f));
        return core::json::Value(std::move(out));
    };
    core::json::Object o;
    o.emplace_back("folders", list(given.folders));
    o.emplace_back("read", list(given.read));
    if (given.no_code) o.emplace_back("no_code", core::json::Value(true));
    if (given.game) o.emplace_back("game", core::json::Value(*given.game));
    if (!given.game_folders.empty()) o.emplace_back("game_folders", list(given.game_folders));
    std::string line = core::json::write_line(core::json::Value(std::move(o)));  // cmd.exe expands a variable to its first line
    line.pop_back();
    return line;
}

namespace {
bool inside_one(std::string_view path, std::span<const std::string> folders, std::string& last) {
    for (const std::string& folder : folders) {
        std::string why;
        if (inside_as_written(path, folder, why) || inside_by_another_name(path, folder, why)) return true;
        if (last.empty() || why.find(" goes through the link ") != std::string::npos || why.find(", outside its root ") != std::string::npos) last = std::move(why);
    }
    return false;
}
#if !defined(_WIN32)
// whether the file system of `folder` takes no name as long as `name`; false when that cannot be asked
bool name_too_long(const std::string& folder, const std::string& name) {
    const int at = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (at < 0) return false;
    struct ::stat st{};
    const bool too_long = ::fstatat(at, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENAMETOOLONG;
    (void)::close(at);
    return too_long;
}
// `path` up to its first name longer than its volume takes, where every use of it ends, so escaped JSON or code is no unexaminable file
std::string_view openable_part(std::string_view path) {
    if (has_parent_segment(path)) return path;
    std::string deepest(path.starts_with('/') ? "/" : ".");  // the deepest folder of the path that exists
    for (std::size_t start = 0; start < path.size();) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        if (end - start > 255 && name_too_long(deepest, std::string(path.substr(start, end - start)))) return path.substr(0, start);
        if (end > start && is_directory(path.substr(0, end))) deepest = std::string(path.substr(0, end));
        start = end + 1;
    }
    return path;
}
#endif
}  // namespace

bool inside_folders(std::string_view path, std::span<const std::string> folders, std::string& error) {
    const Unchecked own;
    std::string last;
    const auto refuse = [&](std::string_view read_as) {
        error = detail::quoted(path) + std::string(read_as) + " lies outside " + listed(folders) + (last.empty() ? std::string() : " (" + last + ")");
        return false;
    };
#if !defined(_WIN32)
    if (backslash_in_name(path)) {
        if (!inside_one(openable_part(path), folders, last)) return refuse(", its backslash a letter of the name,");
        std::string separated(path);
        std::replace(separated.begin(), separated.end(), '\\', '/');
        return inside_one(separated, folders, last) || refuse(", its backslash read as a separator,");
    }
#endif
    return inside_one(path, folders, last) || refuse({});
}

bool confinement_admits_write(std::string_view path, std::string& error) {
    const Confinement* held = confinement();
    std::string why;
    if (held == nullptr || inside_folders(is_absolute(path) ? std::string(path) : join(current_directory(), path), held->folders, why)) return true;
    error = why + "; an MCP call writes in the project and the server's --allow folders only";
    core::emit(core::Severity::Warning, "platform", error);
    return false;
}

bool confinement_admits_read(std::string_view path, std::string& error) {
    const Confinement* held = confinement();
    if (held == nullptr) return true;
    std::vector<std::string> reach = held->folders;
    reach.insert(reach.end(), held->read.begin(), held->read.end());
    std::string why;
    if (inside_folders(is_absolute(path) ? std::string(path) : join(current_directory(), path), reach, why)) return true;
    error = why + "; an MCP call reads in the project and the server's --allow and --allow-read folders only";
    return false;
}

bool backslash_in_name(std::string_view path) noexcept { return host_path_form() != PathForm::Windows && path.find('\\') != std::string_view::npos; }

bool has_parent_segment(std::string_view path) noexcept {
    for (std::size_t start = 0; start <= path.size();) {
        const std::size_t end = std::min(path.find_first_of("/\\", start), path.size());
        if (path.substr(start, end - start) == "..") return true;
        start = end + 1;
    }
    return false;
}

bool is_web_address(std::string_view text) noexcept {
    for (const std::string_view scheme : {std::string_view("http://"), std::string_view("https://")}) {
        const std::string_view start = text.substr(0, scheme.size()), rest = text.substr(start.size());
        const bool same = std::equal(start.begin(), start.end(), scheme.begin(), scheme.end(), [](char a, char b) { return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b; });
        if (!same) continue;
        // without a host "http://" names the entry "http:" itself
        return !rest.empty() && rest.find_first_of("/\\.") != 0 && std::none_of(rest.begin(), rest.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20u; });
    }
    return false;
}

std::string confined_argument_refusal(std::span<const std::string_view> args, std::span<const std::string> folders, std::string_view base, const core::Command* command) {
    const std::string here = base.empty() ? current_directory() : std::string(base);
    std::string error;
    if (!inside_folders(here, folders, error))
        return base.empty() ? "the working folder " + error + "; start the server in the project folder" : "the project folder " + error;
    return detail::check_arguments(command, args, host_path_form(), [&](std::string_view path, std::string& why) {
        return inside_folders(is_absolute(path) ? std::string(path) : join(here, path), folders, why);
    });
}

std::string detail::check_arguments(const core::Command* command, std::span<const std::string_view> args, PathForm form,
                                    const std::function<bool(std::string_view, std::string&)>& inside) {
    using core::OptionKind;
    const core::CommandOptions empty{};
    const auto& options = command ? command->options : empty;
    std::vector<std::string_view> operands;
    operands.reserve(args.size());
    bool tail = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--") tail = true;
        if (command && args[i] == "--batch-mode") continue;
        if (command && !tail && args[i] == "--jobs") {
            if (i + 1 < args.size() && !args[i + 1].starts_with("--")) ++i;
            continue;
        }
        operands.push_back(args[i]);
    }
    const std::size_t first = options.start && !operands.empty() ? options.start(operands) : options.first;
    std::size_t values = 0, paths = 0;
    std::string error;
    tail = false;
    for (std::size_t i = 0; i < operands.size(); ++i) {
        const std::string_view arg = operands[i];
        if (arg == "--") tail = true;
        if (!tail && i >= first) {
            if (values != 0) {
                --values;
                continue;
            } else if (paths != 0) {
                --paths;
            } else if (arg.starts_with("--")) {
                const OptionKind kind = options.kind(arg);
                if (kind == OptionKind::Value) {
                    if (arg.substr(2) == options.group.name) {
                        values = options.group.values;
                        paths = options.group.paths;
                    } else values = 1;
                } else if (kind != OptionKind::Flag) paths = 1;
            }
        }
        const std::size_t eq = arg.find('=');
        if (has_parent_segment(arg) || (eq != std::string_view::npos && has_parent_segment(arg.substr(eq + 1))))
            return "the argument " + detail::quoted(arg) + " has a '..' segment, which a path of an MCP caller never has";
        for (const std::string_view part : detail::argument_paths(arg, form)) {
            const bool url = is_file_url(part);
            std::string url_path;  // git reads the escapes after this check
            if (url && !file_url_path(part, url_path, error)) return "the argument " + detail::quoted(arg) + ": " + error;
            const std::string_view named = url ? std::string_view(url_path) : part;
            if (has_parent_segment(named)) return "the argument " + detail::quoted(arg) + " has a '..' segment, which a path of an MCP caller never has";
            if (!inside(named, error)) return "the argument " + detail::quoted(arg) + ": " + error;
        }
    }
    return {};
}

namespace {
// A binding's control, "<Keyboard>/g" or "<Gamepad>/leftStick/x": no Windows file name holds a '<'.
bool is_control_path(std::string_view text) noexcept {
    for (const std::string_view device : {std::string_view("<Keyboard>/"), std::string_view("<Mouse>/"), std::string_view("<Gamepad>/"), std::string_view("<Pen>/")}) {
        if (!text.starts_with(device)) continue;
        const std::string_view name = text.substr(device.size());
        const std::size_t slash = name.find('/');
        const auto word = [](std::string_view s) {
            return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
        };
        return slash == std::string_view::npos ? word(name) : word(name.substr(0, slash)) && word(name.substr(slash + 1));
    }
    return false;
}
}  // namespace

namespace detail {
std::vector<std::string_view> argument_paths(std::string_view arg, PathForm form) {
    const std::size_t eq = arg.find('=');
    std::string_view whole = arg, value = eq == std::string_view::npos ? std::string_view() : arg.substr(eq + 1);
    if (form == PathForm::Windows && is_web_address(value)) {
        whole = arg.substr(0, eq);
        value = {};
    }
    // the URL itself is checked as the path git opens
    if (form == PathForm::Windows && is_file_url(value)) whole = arg.substr(0, eq);
    if (form == PathForm::Windows && (is_web_address(arg) || is_control_path(arg))) whole = {};
    std::vector<std::string_view> out;
    for (const std::string_view part : {whole, value})
        if (!part.empty()) out.push_back(part);
    return out;
}
bool confine_child(ProgramClass program_class, std::string_view program, std::string_view working_directory, std::span<const std::pair<std::string, std::string>> environment,
                   bool& confined, ChildStart& out, std::string& error) {
    const Confinement* held = t_applied ? nullptr : confinement();
    confined = held != nullptr;
    if (!confined) return true;
    const Unchecked own;
    const auto refuse = [&error](std::string why) {
        core::emit(core::Severity::Warning, "platform", why);
        error = std::move(why);
        return false;
    };
    std::vector<std::string> folders = held->folders;
    folders.insert(folders.end(), held->game_folders.begin(), held->game_folders.end());
    const Written written(folders);
    if (!names_a_folder(program)) {
        std::string skipped;
        out.program = on_absolute_path(program, written, skipped);
        if (out.program.empty())
            return refuse(quoted(program) + " is on no absolute entry of PATH, and a child of an MCP call starts from one only" +
                          (skipped.empty() ? std::string() : "; " + quoted(skipped) + " is in or leads into a folder the call may write"));
    } else if (is_absolute(program)) {
        out.program = std::string(program);
        if (program_class != ProgramClass::ProjectCode && program_class != ProgramClass::Engine) {
            std::string target;
            const bool runs = runnable(out.program, target);
            bool held_back = leads_into(out.program, target, runs, written);
#if defined(_WIN32)
            // the system may add the ending: both names are judged, and the one that is a program is handed on
            if (ascii_lower(extension(out.program)) != ".exe") {
                std::string ended = out.program + ".exe";
                const bool ended_runs = runnable(ended, target);
                held_back = held_back || leads_into(ended, target, ended_runs, written);
                if (!runs && ended_runs) out.program = std::move(ended);
            }
#endif
            if (held_back) return refuse(quoted(program) + " lies in or leads into a folder the call may write");
        }
    } else {
        return refuse(quoted(program) + " names its program relative to the working folder, which a child of an MCP call never does");
    }
    if (program_class == ProgramClass::Engine) {
        const std::string place = resolved_path(out.program), self = resolved_path(executable_path());
        if (place.empty() || (place != self && !below_any(place, install_folders()))) return refuse(quoted(program) + " is not this engine's own program");
    }
#if defined(_WIN32)
    if (const std::string ending = ascii_lower(extension(out.program)); ending == ".bat" || ending == ".cmd")
        return refuse(quoted(program) + " is a batch file, which a child of an MCP call never is");
#endif
    if (held->no_code && (program_class == ProgramClass::ProjectBuild || program_class == ProgramClass::ProjectCode))
        return refuse(quoted(program) + " runs project code; this MCP server was started with --no-code");
    out.work_dir = std::string(working_directory);
    out.environment.assign(environment.begin(), environment.end());
    if (std::string outside; out.work_dir.empty() && (held->folders.empty() || !inside_folders(current_directory(), held->folders, outside)))
        out.work_dir = held->folders.empty() ? normalize_as_used(temp_directory()) : held->folders.front();
    std::erase_if(out.environment, [](const auto& v) { return same_variable(v.first, kConfineVariable); });
    out.environment.emplace_back(std::string(kConfineVariable), confinement_value(*held));
    std::string path;
    if (const auto own_path = std::find_if(out.environment.begin(), out.environment.end(), [](const auto& v) { return same_variable(v.first, "PATH"); }); own_path != out.environment.end()) {
        own_path->second = child_path(own_path->second, written);
    } else if (get_env("PATH", path)) {
        out.environment.emplace_back("PATH", child_path(path, written));
    }
#if defined(_WIN32)
    // a build's own steps may lie in its working folder, so a tool alone gets this
    if (program_class == ProgramClass::Toolchain) out.environment.emplace_back("NoDefaultCurrentDirectoryInExePath", "1");
#endif
    return true;
}
bool refused_detached(ProgramClass program_class, std::string_view program) {
    if (t_applied || confinement() == nullptr || program_class == ProgramClass::UserSetting) return false;
    core::emit(core::Severity::Warning, "platform", quoted(program) + " would outlive the MCP call that starts it, which only a program of the user's settings does");
    return true;
}
bool refused_default_app(std::string_view path_or_url) {
    if (held_node() == nullptr) return false;
    t_refused = true;
    core::emit(core::Severity::Warning, "platform", "an MCP call opens nothing in the default application: " + std::string(path_or_url));
    return true;
}
ConfinementApplied::ConfinementApplied() noexcept : outer_(t_applied) { t_applied = true; }
ConfinementApplied::~ConfinementApplied() { t_applied = outer_; }
PathChecked::PathChecked() noexcept : outer_(t_unchecked) { t_unchecked = true; }
PathChecked::~PathChecked() { t_unchecked = outer_; }
}  // namespace detail

}  // namespace jage::platform
