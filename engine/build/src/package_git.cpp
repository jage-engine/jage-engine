// Git sources of project packages: mirror, fetch, the commit's subfolder in the store (manual 45, "Git sources").
#include "jage/build/package_git.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <utility>

#include "git_read_watch.hpp"
#include "package_internal.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

using Env = std::vector<std::pair<std::string, std::string>>;
constexpr std::string_view kLfsPointer = "version https://git-lfs.github.com/spec/";
constexpr std::uint64_t kMaxPackageBytes = 0xFFFFFFFFu;  // what a package archive, a zip without zip64, holds
constexpr std::string_view kSshOptions = " -o BatchMode=yes -o ConnectTimeout=30 -o ServerAliveInterval=30 -o ServerAliveCountMax=4";

std::string short_hex(std::string_view s) { return std::string(s.substr(0, 12)); }
bool hex_commit(std::string_view s) { return assets::lower_hex(s, 40) || assets::lower_hex(s, 64); }

// git's message with any user part of a URL taken out, so no credential a configuration added reaches a sentence
std::string redacted(std::string_view text) {
    std::string out(text);
    for (std::size_t at = out.find("://"); at != std::string::npos; at = out.find("://", at + 3)) {
        const std::size_t start = at + 3;
        const std::size_t end = out.find_first_of("/ '\"\n", start);
        const std::size_t user = out.rfind('@', end == std::string::npos ? out.size() : end);
        if (user != std::string::npos && user >= start) out.erase(start, user + 1 - start);
    }
    return out;
}
std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
        at = end + 1;
    }
    return lines;
}
// git's first fatal: or error: line, with the line before it that ssh or the server wrote; else its last line
std::string git_said(const std::string& text) {
    const std::vector<std::string> lines = lines_of(text);
    if (lines.empty()) return "git gave no reason";
    const auto first = std::ranges::find_if(lines, [](const std::string& l) { return l.starts_with("fatal:") || l.starts_with("error:"); });
    if (first == lines.end()) return redacted(lines.back());
    const bool before = first != lines.begin() && !(first - 1)->starts_with("hint:") && !(first - 1)->starts_with("warning:");
    return redacted(before ? *(first - 1) + " " + *first : *first);
}
std::string first_line(const std::string& text) {
    const std::vector<std::string> lines = lines_of(text);
    return lines.empty() ? std::string() : lines.front();
}
bool ssh_source(std::string_view url) { return url.starts_with("ssh://") || url.find("://") == std::string_view::npos; }
// "git version 2.43.0" and its vendor forms ("2.43.0.windows.1", "2.39.5 (Apple Git-154)") at 2.30 or newer, which rev-parse --end-of-options needs
bool git_new_enough(std::string_view version) {
    constexpr std::string_view kPrefix = "git version ";
    if (!version.starts_with(kPrefix)) return false;
    version.remove_prefix(kPrefix.size());
    unsigned major = 0, minor = 0;
    const auto [dot, ec] = std::from_chars(version.data(), version.data() + version.size(), major);
    if (ec != std::errc() || dot == version.data() + version.size() || *dot != '.') return false;
    if (std::from_chars(dot + 1, version.data() + version.size(), minor).ec != std::errc()) return false;
    return major > 2 || (major == 2 && minor >= 30);
}

// The mirror's git: only these protocols, no prompt, the mirror its one repository and no repository variable of the caller's.
Env mirror_environment(const std::string& mirror) {
    const Env own{{"GIT_ALLOW_PROTOCOL", "https:ssh:file"}, {"GIT_TERMINAL_PROMPT", "0"}, {"GCM_INTERACTIVE", "never"}, {"GIT_ASKPASS", ""},
                  {"SSH_ASKPASS_REQUIRE", "never"}, {"GIT_DIR", mirror}};
    return platform::git_environment(own);
}

// One mirror's git: hooks off, no background maintenance, no submodules, the mirror named for every call.
struct Git {
    std::string name, url, mirror, hooks;
    Env env;
    [[nodiscard]] std::vector<std::string> base() const {
        return {"-c", "core.hooksPath=" + hooks, "-c", "gc.auto=0", "-c", "maintenance.auto=false", "-c", "fetch.recurseSubmodules=false", "-c", "core.fsmonitor=false",
                "-c", "credential.interactive=never", "-c", "http.lowSpeedLimit=1", "-c", "http.lowSpeedTime=120", "--git-dir=" + mirror};
    }
    bool run(const std::vector<std::string>& args, platform::ProcessResult& r, std::string& error, bool with_dir = true) const {
        std::vector<std::string> all = with_dir ? base() : std::vector<std::string>{"-c", "core.hooksPath=" + hooks};
        all.insert(all.end(), args.begin(), args.end());
        const std::vector<std::string_view> views(all.begin(), all.end());
        if (!platform::run_process(platform::ProgramClass::Toolchain, "git", views, r, {}, env, true)) { error = "git is not on the PATH: " + (name.empty() ? "the git source " + url : "package " + name) + " needs git 2.30 or newer"; return false; }
        return true;
    }
};
std::string who_of(const Git& g) { return g.name.empty() ? "the git source " + g.url : "package " + g.name; }

// The ssh command with the stall options: GIT_SSH_COMMAND, else the core.sshCommand the mirror's git reads (system and user), else ssh.
bool ssh_command(Git& g, std::string& error) {
    if (!ssh_source(g.url)) return true;
    std::string ssh, program;
    if (!platform::get_env("GIT_SSH_COMMAND", ssh) || ssh.empty()) {
        if (platform::get_env("GIT_SSH", program) && !program.empty()) return true;
        platform::ProcessResult r;
        if (!g.run({"config", "--get", "core.sshCommand"}, r, error)) return false;
        ssh = r.exit_code == 0 && !first_line(r.stdout_text).empty() ? first_line(r.stdout_text) : std::string("ssh");
    }
    std::erase_if(g.env, [](const std::pair<std::string, std::string>& v) { return v.first == "GIT_SSH_COMMAND"; });
    g.env.emplace_back("GIT_SSH_COMMAND", ssh + std::string(kSshOptions));
    return true;
}
bool open_mirror(Git& g, platform::FileLock& lock, std::string& error) {
    const std::string root = package_git_mirror_folder();
    g.mirror = package_git_mirror(g.url);
    g.hooks = platform::join(root, "hooks-off");
    g.env = mirror_environment(g.mirror);
    if (!platform::create_private_directories(root) || !platform::create_directories(g.hooks)) { error = "cannot make " + root + " a folder of this user's own"; return false; }
    platform::ProcessResult r;
    if (!g.run({"version"}, r, error, false)) return false;
    if (r.exit_code != 0 || !git_new_enough(first_line(r.stdout_text))) {
        error = who_of(g) + " needs git 2.30 or newer, and the PATH has " + (first_line(r.stdout_text).empty() ? std::string("a git that names no version") : first_line(r.stdout_text));
        return false;
    }
    if (!detail::lock_store_entry(root, std::string(platform::file_name(g.mirror)), lock, error)) return false;
    if (!platform::exists(platform::join(g.mirror, "HEAD"))) {
        (void)platform::remove_directory(g.mirror);
        if (!g.run({"init", "--bare", "--quiet", "--template=", "--", g.mirror}, r, error, false)) return false;
        if (r.exit_code != 0) { error = "git cannot make the mirror " + g.mirror + ": " + git_said(r.stderr_text); return false; }
    }
    return ssh_command(g, error);
}
// The text of one of git's small files; git reads a .git file up to the same size.
bool small_file(const std::string& path, std::string& text) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(path, std::uint64_t{1} << 20, bytes)) return false;
    text.assign(bytes.begin(), bytes.end());
    return text.find('\0') == std::string::npos;
}
std::string without_line_ends(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}
// A path one of git's files names, from `base` unless git takes it as absolute: on Windows also one that begins with a separator or a drive.
std::string named_path(const std::string& base, const std::string& named) {
    const bool windows = platform::host_path_form() == platform::PathForm::Windows;
    const bool absolute = named.starts_with('/') || (windows && (named.starts_with('\\') || (named.size() > 1 && named[1] == ':')));
    return absolute ? named : base + "/" + named;
}
std::string on_disk(const std::string& path) {
    const std::string real = platform::resolved_path(path);
    return real.empty() ? platform::normalize_as_used(path) : real;
}
// The repository git's upload-pack opens for a file:// path: its .git, itself, then both with .git added, and the folder a .git file names; empty without one.
std::string opened_repository(const std::string& path) {
    for (const std::string_view ending : {"/.git", "", ".git/.git", ".git"}) {
        const std::string at = path + std::string(ending);
        if (platform::is_directory(at)) {
            const bool parts = platform::exists(at + "/commondir") || (platform::is_directory(at + "/objects") && platform::is_directory(at + "/refs"));
            if (parts && platform::exists(at + "/HEAD")) return on_disk(at);
        } else if (platform::exists(at)) {
            constexpr std::string_view kNames = "gitdir: ";
            std::string text;
            if (!small_file(at, text) || !text.starts_with(kNames)) return {};
            return on_disk(named_path(std::string(platform::parent_path(at)), without_line_ends(text.substr(kNames.size()))));
        }
    }
    return {};
}
// Whether everything git reads of a repository lies in the folders of an MCP call.
struct RepositoryCheck {
    const Git& git;
    std::vector<std::string> folders;
    std::vector<std::string> seen;  // the object folders checked, since alternates may name each other in a circle

    bool inside(const std::string& path, std::string& error) const { return platform::inside_folders(path, folders, error); }
    static bool itself(const std::string& path, std::string& error) {
        if (!platform::is_link(path)) return true;
        error = platform::detail::quoted(path) + " is a link, which git follows and an MCP call does not";
        return false;
    }
    static bool no_link(const std::string& path, std::string& error) {
        if (!itself(path, error)) return false;
        std::vector<platform::FileInfo> entries;
        if (!platform::is_directory(path)) return true;
        if (!platform::list_directory_all(path, entries)) { error = platform::detail::quoted(path) + " cannot be listed"; return false; }
        return std::ranges::all_of(entries, [&](const platform::FileInfo& e) { return (!e.link && !e.directory) || no_link(path + "/" + e.name, error); });
    }
    bool objects(const std::string& folder, std::string& error) {
        if (std::ranges::find(seen, folder) != seen.end()) return true;
        seen.push_back(folder);
        if (!inside(folder, error) || !no_link(folder, error)) return false;
        const std::string file = folder + "/info/alternates";
        std::string text;
        if (!platform::exists(file)) return true;
        if (!small_file(file, text)) { error = platform::detail::quoted(file) + " cannot be read"; return false; }
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            if (line.empty() || line.starts_with('#')) continue;
            if (line.starts_with('"')) { error = platform::detail::quoted(file) + " names a folder in quotes, which an MCP call does not follow"; return false; }
            if (!objects(on_disk(platform::normalize_as_used(named_path(folder, line))), error)) return false;  // git folds a '..' here in the text
        }
        return true;
    }
    // Why a value of the config leads git out of the repository, empty when it does not. An extension git gains later may name a place too, so only known ones pass.
    static std::string leads_out(std::string_view key, std::string_view value) {
        if (key == "extensions.partialclone" || (key.starts_with("remote.") && (key.ends_with(".promisor") || key.ends_with(".partialclonefilter")))) return "a partial clone, which git completes from elsewhere";
        if ((key.starts_with("include.") || key.starts_with("includeif.")) && key.ends_with(".path")) return "which names another file";
        if (!key.starts_with("extensions.")) return {};
        const std::string_view name = key.substr(11);
        if (name == "refstorage") return value == "files" || value == "reftable" ? std::string() : "which names a place for the refs";
        for (const std::string_view known : {"noop", "noop-v1", "preciousobjects", "worktreeconfig", "objectformat", "compatobjectformat", "relativeworktrees", "submodulepathconfig"})
            if (name == known) return {};
        return "an extension this JAGE does not know";
    }
    // An include names a file anywhere, and an older git fetches what a partial clone lacks from its promisor remote, anywhere too, while it serves the source.
    bool config(const std::string& file, std::string& error) const {
        if (!platform::exists(file)) return true;
        platform::ProcessResult r;
        if (!git.run({"config", "--file", file, "--no-includes", "--list", "-z"}, r, error)) return false;
        if (r.exit_code != 0) { error = platform::detail::quoted(file) + " cannot be read: " + git_said(r.stderr_text); return false; }
        for (std::size_t at = 0; at < r.stdout_text.size();) {
            const std::size_t end = std::min(r.stdout_text.find('\0', at), r.stdout_text.size());
            const std::string row = r.stdout_text.substr(at, end - at), key = row.substr(0, row.find('\n'));  // git writes section and name in small letters
            at = end + 1;
            if (const std::string why = leads_out(key, std::string_view(row).substr(std::min(key.size() + 1, row.size()))); !why.empty()) {
                error = platform::detail::quoted(file) + " sets " + key + ", " + why + "; an MCP call takes no such source";
                return false;
            }
        }
        return true;
    }
    bool repository(const std::string& folder, std::string& error) {
        std::string common = folder, text;
        if (!inside(folder, error)) return false;
        if (const std::string file = folder + "/commondir"; platform::exists(file)) {
            if (!small_file(file, text)) { error = platform::detail::quoted(file) + " cannot be read"; return false; }
            common = on_disk(named_path(folder, without_line_ends(text)));
            if (!inside(common, error)) return false;
        }
        for (const std::string& at : {folder, common}) {
            for (const std::string_view name : {"HEAD", "config", "config.worktree", "commondir", "packed-refs", "shallow", "refs", "reftable", "info/grafts"})
                if (!no_link(at + "/" + std::string(name), error)) return false;
            if (!itself(at + "/info", error)) return false;  // of its files git reads only the grafts to serve a fetch
            if (!config(at + "/config", error) || !config(at + "/config.worktree", error)) return false;
        }
        return objects(common + "/objects", error);
    }
};
// The options and the URL of a fetch. Under an MCP call a file:// source is the repository git would open for it, checked, and --strict keeps git to it.
bool fetch_source(const Git& g, std::vector<std::string>& source, std::string& error) {
    source = {"--", g.url};
    const platform::Confinement* held = platform::confinement();
    if (held == nullptr || !platform::is_file_url(g.url)) return true;
    RepositoryCheck check{g, held->folders, {}};
    check.folders.insert(check.folders.end(), held->read.begin(), held->read.end());
    std::string path, why;
    if (!platform::file_url_path(g.url, path, why) || !check.inside(path, why)) { error = "the git source " + g.url + ": " + why; return false; }
    while (path.size() > 1 && path.ends_with('/')) path.pop_back();
    const std::string repository = opened_repository(path);
    if (repository.empty()) { error = "git cannot fetch " + g.url + ": " + platform::detail::quoted(path) + " does not appear to be a git repository, or it opens a repository this MCP server may not read"; return false; }
    if (!check.repository(repository, why)) { error = "the git source " + g.url + " opens a repository this MCP server may not read: " + why; return false; }
    source = {"--upload-pack=git-upload-pack --strict", "--", platform::file_url(repository)};
    return true;
}
// No rev, or HEAD with or without a suffix such as ~1: the source's HEAD, which the mirror keeps as refs/jage/head.
bool source_head(std::string_view rev) { return rev.empty() || rev == "HEAD" || (rev.starts_with("HEAD") && std::string_view("~^@:{").find(rev[4]) != std::string_view::npos); }
bool fetch(const Git& g, const std::vector<std::string>& source, std::string_view rev, std::string& error) {
    std::vector<std::string> args{"fetch", "--quiet", "--no-recurse-submodules", "--no-tags", "--prune", "--force"};
    args.insert(args.end(), source.begin(), source.end());
    args.insert(args.end(), {"+refs/heads/*:refs/heads/*", "+refs/tags/*:refs/tags/*"});
    if (source_head(rev)) args.emplace_back("+HEAD:refs/jage/head");
    platform::ProcessResult r;
    if (!g.run(args, r, error)) return false;
    if (r.exit_code != 0) { error = "git cannot fetch " + g.url + ": " + git_said(r.stderr_text); return false; }
    return true;
}
bool commit_of(const Git& g, std::string_view rev, std::string& commit) {
    platform::ProcessResult r;
    std::string ignored;
    const std::string spec = (source_head(rev) ? "refs/jage/head" + std::string(rev.substr(std::min<std::size_t>(rev.size(), 4))) : std::string(rev)) + "^{commit}";
    if (!g.run({"rev-parse", "--verify", "--quiet", "--end-of-options", spec}, r, ignored) || r.exit_code != 0) return false;
    commit = r.stdout_text.substr(0, r.stdout_text.find_first_of("\r\n"));
    return hex_commit(commit);
}
// The mirror fetched and `rev` resolved; a commit no branch or tag reaches is asked for by its hash.
bool fetched_commit(const Git& g, std::string_view rev, std::string& commit, std::string& error) {
    std::vector<std::string> source;
    if (!fetch_source(g, source, error) || !fetch(g, source, rev, error)) return false;
    if (commit_of(g, rev, commit)) return true;
    if (hex_commit(rev)) {
        platform::ProcessResult r;
        std::vector<std::string> args{"fetch", "--quiet", "--no-recurse-submodules", "--no-tags"};
        args.insert(args.end(), source.begin(), source.end());
        args.emplace_back(rev);
        if (!g.run(args, r, error)) return false;
        if (r.exit_code == 0 && commit_of(g, rev, commit)) return true;
    }
    error = "the git source " + g.url + " has no revision " + (rev.empty() ? std::string("HEAD") : std::string(rev));
    return false;
}

struct Blob {
    std::string path, oid;
    bool executable = false;
};
// The tree below the subfolder: what pack would leave out is left out, a submodule, a link and two paths one under case folding refused.
bool list_tree(const Git& g, std::string_view commit, std::string_view subfolder, std::vector<Blob>& blobs, std::string& error) {
    platform::ProcessResult r;
    const std::string spec = std::string(commit) + (subfolder.empty() ? std::string() : ":" + std::string(subfolder));
    if (!g.run({"ls-tree", "-r", "-z", "-l", "--end-of-options", spec}, r, error)) return false;
    if (r.exit_code != 0) { error = "the git source " + g.url + " at " + short_hex(commit) + " has no folder " + std::string(subfolder); return false; }
    struct Entry {
        std::string mode, type, oid, path;
        std::uint64_t size = 0;
    };
    std::vector<Entry> entries;
    std::set<std::string> project_folders;
    for (std::size_t at = 0; at < r.stdout_text.size();) {
        const std::size_t end = std::min(r.stdout_text.find('\0', at), r.stdout_text.size());
        const std::string line = r.stdout_text.substr(at, end - at);
        at = end + 1;
        const std::size_t tab = line.find('\t');
        if (line.empty() || tab == std::string::npos) continue;
        std::vector<std::string> fields;
        for (std::size_t f = 0; f < tab;) {
            const std::size_t space = std::min(line.find(' ', f), tab);
            if (space > f) fields.push_back(line.substr(f, space - f));
            f = space + 1;
        }
        if (fields.size() != 4) continue;
        Entry e{fields[0], fields[1], fields[2], line.substr(tab + 1)};
        if (std::from_chars(fields[3].data(), fields[3].data() + fields[3].size(), e.size).ec != std::errc()) e.size = 0;
        if (e.path.ends_with(".csproj")) project_folders.insert(e.path.find('/') == std::string::npos ? std::string() : e.path.substr(0, e.path.rfind('/')));
        entries.push_back(std::move(e));
    }
    const std::string who = who_of(g);
    std::map<std::string, std::string> folded;
    std::uint64_t bytes = 0;
    for (const Entry& e : entries) {
        bool left_out = false;
        for (std::size_t start = 0; start <= e.path.size();) {
            const std::size_t end = std::min(e.path.find('/', start), e.path.size());
            const std::string parent = start == 0 ? std::string() : e.path.substr(0, start - 1);
            if (assets::csharp_build_leaves_out(std::string_view(e.path).substr(start, end - start), end < e.path.size(), project_folders.contains(parent))) { left_out = true; break; }
            start = end + 1;
        }
        if (left_out) continue;
        std::string folded_path, ignored;
        if (e.path.size() > assets::kMaxPackagePathLength) { error = who + ": " + e.path + " is longer than 120 characters"; return false; }
        if (e.path.find('\\') != std::string::npos || !platform::fold_relative(e.path, folded_path, ignored, platform::FolderItself::Refused, platform::PathForm::Windows) ||
            folded_path != e.path)
            { error = who + ": the name " + e.path + " is no path every system can hold (rule W of manual 04)"; return false; }
        if (e.mode == "160000") { error = who + ": " + e.path + " is a submodule, which a git source does not take"; return false; }
        if (e.mode == "120000") { error = who + ": " + e.path + " is a link, which a package may not hold"; return false; }
        if (e.type != "blob") { error = who + ": " + e.path + " is a git " + e.type + ", not a file"; return false; }
        std::string lower = e.path;
        std::ranges::transform(lower, lower.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        if (const auto [it, fresh] = folded.emplace(lower, e.path); !fresh) { error = who + ": " + it->second + " and " + e.path + " are one path under case folding, which a package may not hold"; return false; }
        bytes += e.size;
        if (e.size > kMaxPackageBytes || bytes > kMaxPackageBytes) { error = who + ": its files pass 4 GiB at " + e.path + ", more than a package archive holds"; return false; }
        blobs.push_back(Blob{e.path, e.oid, e.mode == "100755"});
    }
    if (blobs.empty()) { error = "the git source " + g.url + " at " + short_hex(commit) + " holds no files" + (subfolder.empty() ? std::string() : " in " + std::string(subfolder)); return false; }
    return true;
}

// Each blob's committed bytes through one git cat-file --batch, no filter, no attribute and no configuration between them and the file.
bool write_blobs(const Git& g, const std::vector<Blob>& blobs, const std::string& partial, std::string& error) {
    platform::Process p;
    std::vector<std::string> args = g.base();
    args.insert(args.end(), {"cat-file", "--batch"});
    const std::vector<std::string_view> views(args.begin(), args.end());
    if (!p.start(platform::ProgramClass::Toolchain, "git", views, {}, true, g.env, platform::ProcessTree::Child, true)) { error = "git is not on the PATH: " + who_of(g) + " needs it"; return false; }
    std::string buffer;
    for (const Blob& b : blobs) {
        if (!p.write(b.oid + "\n")) { error = "git cat-file stopped before " + b.path; return false; }
        std::size_t need = 0, header = 0;
        detail::GitReadWatch watch(platform::monotonic_ns());
        for (;;) {
            if (need == 0 && (header = buffer.find('\n')) != std::string::npos) {
                const std::string line = buffer.substr(0, header);
                const std::size_t space = line.rfind(' ');
                std::uint64_t size = 0;
                if (space == std::string::npos || line.find(" blob ") == std::string::npos ||
                    std::from_chars(line.data() + space + 1, line.data() + line.size(), size).ec != std::errc()) { error = "git cat-file gives no blob for " + b.path + ": " + line; return false; }
                need = header + 1 + static_cast<std::size_t>(size) + 1;
            }
            if (need != 0 && buffer.size() >= need) break;
            const std::size_t had = buffer.size();
            const bool open = p.read(buffer, detail::GitReadWatch::kPollMs);
            if (watch.stopped(platform::monotonic_ns(), open, buffer.size() != had)) { error = "git cat-file stopped while it gave " + b.path; return false; }
        }
        const std::string_view bytes = std::string_view(buffer).substr(header + 1, need - header - 2);
        if (bytes.size() < 1024 && bytes.starts_with(kLfsPointer)) {
            error = who_of(g) + ": " + b.path + " is a Git LFS pointer, and a git source takes the committed bytes only: commit the file itself (git lfs migrate export)";
            return false;
        }
        const std::string file = platform::join(partial, b.path);
        bool exists = false;
        const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
        if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::create_exclusive(file, std::span(data, bytes.size()), &exists, false)) {
            error = exists ? who_of(g) + ": " + b.path + " is one file with another of the package on this file system, which folds its names" : "cannot write " + file;
            return false;
        }
        if (b.executable && !platform::set_executable(file)) { error = "cannot mark " + file + " executable"; return false; }
        buffer.erase(0, need);
    }
    p.close_stdin();
    (void)p.wait(10000);
    return true;
}

// The commit's subfolder into `partial`, its tree and its lock row.
bool check_out(Git& g, std::string_view commit, std::string_view rev, std::string_view subfolder, const std::string& partial, assets::LockedPackage& out, std::string& error) {
    std::vector<Blob> blobs;
    (void)platform::remove_directory(partial);
    if (!list_tree(g, commit, subfolder, blobs, error)) return false;
    if (!platform::create_directories(partial) || !write_blobs(g, blobs, partial, error)) return false;
    assets::PackageDescriptor d;
    if (!assets::read_package_descriptor(partial, d, error)) { error = "the git source " + g.url + " at " + short_hex(commit) + ": " + error; return false; }
    if (!g.name.empty() && d.name != g.name) { error = "the git source " + g.url + " at " + short_hex(commit) + " holds the package " + d.name + ", not " + g.name; return false; }
    g.name = d.name;
    std::vector<ExportFile> files;
    if (!package_folder_tree(partial, d.name, files, out.tree, error)) return false;
    for (const ExportFile& f : files)
        if (!platform::set_read_only(platform::join(partial, f.path.substr(kPackageFolder.size() + 1)))) { error = "cannot make a file of " + partial + " read-only"; return false; }
    out.name = d.name; out.version = d.version; out.source = "git"; out.git = g.url; out.rev = std::string(rev); out.subfolder = std::string(subfolder); out.commit = std::string(commit);
    out.prefix = d.prefix; out.has_engine = d.has_engine; out.engine = d.engine; out.dependencies = d.dependencies; out.tool_files = d.tool_files;
    return true;
}

// `partial` in place of the entry <store>/_git/<name>/<commit> under its lock; an entry that gives the same tree is kept.
bool install(const std::string& partial, const assets::LockedPackage& l, std::string& error) {
    const std::string parent = platform::join(platform::join(assets::package_store_directory(), "_git"), l.name);
    const std::string entry = platform::join(parent, l.commit);
    if (!platform::create_directories(parent)) { error = "cannot write " + parent; return false; }
    platform::FileLock lock;
    if (!detail::lock_store_entry(parent, l.commit, lock, error)) return false;
    std::vector<std::string> mismatches;
    std::string why;
    if (platform::is_directory(entry) && !platform::is_link(entry) && verify_git_entry(entry, l, mismatches, why) && mismatches.empty()) {
        (void)platform::remove_directory(partial);
        return true;
    }
    if ((platform::exists(entry) || platform::is_link(entry)) && !detail::remove_aside(entry, error)) return false;
    if (!platform::rename(partial, entry, &why)) {
        (void)platform::remove_directory(partial);
        error = "cannot move " + partial + " to " + entry + (why.empty() ? "" : ": " + why);
        return false;
    }
    (void)platform::sync_directory(parent);
    return true;
}

std::string partial_of(std::string_view commit) {
    const std::string root = platform::join(assets::package_store_directory(), "_git");
    return platform::join(root, "." + std::string(commit) + ".partial-" + std::to_string(platform::current_process_id()));
}
bool open_store(std::string& error) {
    const std::string store = assets::package_store_directory();
    if (!platform::create_private_directories(store) || !platform::create_directories(platform::join(store, "_git"))) { error = "cannot make the package store " + store + " a folder of this user's own"; return false; }
    return true;
}

}  // namespace

std::string package_git_mirror_folder() { return platform::join(platform::engine_cache_directory(), "packages/git"); }
std::string package_git_mirror(std::string_view url) { return platform::join(package_git_mirror_folder(), core::sha256(url).hex()); }

bool fetch_git_package(std::string_view name, std::string_view url, std::string_view rev, std::string_view subfolder, bool dry_run, assets::LockedPackage& out, std::string& error,
                       const GitFetchStep& step) {
    out = assets::LockedPackage{};
    const platform::EngineRootAccess own_store(platform::EngineRoot::Packages, assets::package_store_directory());
    const platform::EngineRootAccess own_mirror(platform::EngineRoot::GitMirror, package_git_mirror_folder());
    std::string why;
    if (!assets::git_source_ok(url, why)) { error = "a git dependency" + (name.empty() ? std::string() : " (" + std::string(name) + ")") + ": " + why; return false; }
    Git g{std::string(name), std::string(url), {}, {}, {}};
    platform::FileLock mirror_lock;
    std::string commit;
    if (!open_store(error) || !open_mirror(g, mirror_lock, error) || (step && !step(g.url, error)) || !fetched_commit(g, rev, commit, error)) return false;
    const std::string partial = partial_of(commit);
    if (!check_out(g, commit, rev, subfolder, partial, out, error)) { (void)platform::remove_directory(partial); return false; }
    if (dry_run) { (void)platform::remove_directory(partial); return true; }
    return install(partial, out, error);
}

bool restore_git_package(const assets::LockedPackage& l, bool offline, std::string& missing, std::string& error, const GitFetchStep& step) {
    missing.clear();
    const platform::EngineRootAccess own_store(platform::EngineRoot::Packages, assets::package_store_directory());
    const platform::EngineRootAccess own_mirror(platform::EngineRoot::GitMirror, package_git_mirror_folder());
    const std::string entry = platform::join(platform::join(platform::join(assets::package_store_directory(), "_git"), l.name), l.commit);
    std::vector<std::string> mismatches;
    std::string why;
    if (platform::is_directory(entry) && !platform::is_link(entry) && verify_git_entry(entry, l, mismatches, why) && mismatches.empty()) return true;
    Git g{l.name, l.git, {}, {}, {}};
    platform::FileLock mirror_lock;
    if (!assets::git_source_ok(l.git, why)) { error = "package " + l.name + ": git: " + why; return false; }
    if (!open_store(error) || !open_mirror(g, mirror_lock, error)) return false;
    std::string commit;
    if (!commit_of(g, l.commit, commit) || commit != l.commit) {
        if (offline) { missing = l.name + " " + l.version + " (commit " + short_hex(l.commit) + ") is neither in the store nor in the mirror of " + l.git + ", and --offline fetches nothing"; return true; }
        if (step && !step(g.url, error)) return false;
        if (!fetched_commit(g, l.commit, commit, why) || commit != l.commit) { missing = l.name + " " + l.version + " (commit " + short_hex(l.commit) + "): " + why; return true; }
    }
    const std::string partial = partial_of(l.commit);
    assets::LockedPackage got;
    if (!check_out(g, l.commit, l.rev, l.subfolder, partial, got, error)) { (void)platform::remove_directory(partial); return false; }
    if (got.tree != l.tree || got.version != l.version) {
        (void)platform::remove_directory(partial);
        error = "the git source " + l.git + " at " + short_hex(l.commit) + " gives " + l.name + " " + got.version + " with the tree " + short_hex(got.tree) + ", the lock records " + l.version +
                " with " + short_hex(l.tree) + ": the lock was edited, or written by an engine that takes other files of a commit: run jage package update " + l.name;
        return false;
    }
    return install(partial, l, error);
}

bool verify_git_entry(std::string_view folder, const assets::LockedPackage& l, std::vector<std::string>& mismatches, std::string& error) {
    mismatches.clear();
    std::vector<ExportFile> files;
    std::string tree;
    if (!package_folder_tree(folder, l.name, files, tree, error)) return false;
    if (tree != l.tree) mismatches.push_back("its files give the tree " + tree + ", the lock records " + l.tree);
    assets::PackageDescriptor d;
    std::string why;
    if (!assets::read_package_descriptor(folder, d, why)) mismatches.push_back("its package.json does not read: " + why);
    else if (d.name != l.name || d.version != l.version) mismatches.push_back("it holds " + d.name + " " + d.version + ", the lock names " + l.name + " " + l.version);
    return true;
}

}  // namespace jage::build
