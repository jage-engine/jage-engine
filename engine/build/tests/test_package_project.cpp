#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "git_read_watch.hpp"
#include "package_fixture.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/assets/http.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/package_git.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/git.hpp"
#include "jage/test/test.hpp"
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
namespace a = jage::assets;
namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

bool write(const std::string& file, std::string_view text) { return p::create_directories(p::parent_path(file)) && p::write_text(file, text); }

// Every tracked file of a game: what a command may change; the cache and the asset database's own file are the command's to write.
void snapshot(const std::string& root, const std::string& rel, std::map<std::string, std::string>& out) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(rel.empty() ? root : p::join(root, rel), entries)) return;
    for (const p::FileInfo& e : entries) {
        const std::string child = rel.empty() ? e.name : rel + "/" + e.name;
        if (child == "cache" || child == "assets.manifest.json") continue;
        if (e.directory) snapshot(root, child, out);
        else if (std::string text; p::read_text(p::join(root, child), text)) out[child] = text;
    }
}
std::map<std::string, std::string> files_of(const std::string& root) {
    std::map<std::string, std::string> out;
    snapshot(root, {}, out);
    return out;
}
// The files that differ between two snapshots.
std::vector<std::string> changed(const std::map<std::string, std::string>& before, const std::map<std::string, std::string>& after) {
    std::vector<std::string> out;
    for (const auto& [file, text] : after) if (!before.contains(file) || before.at(file) != text) out.push_back(file);
    for (const auto& [file, text] : before) if (!after.contains(file)) out.push_back(file);
    return out;
}
int package(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> list(args);
    return b::package_command(list);
}
// The last line of a process's output that is not empty.
std::string last_line(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    const std::size_t at = text.rfind('\n');
    return at == std::string::npos ? text : text.substr(at + 1);
}
std::string text_of(const std::string& file) {
    std::string text;
    return p::read_text(file, text) ? text : std::string();
}
j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    return j::parse(text, v, e) ? v : j::Value();
}
a::LockedPackage locked(const std::string& game, std::string_view name) {
    a::PackageLock lock;
    std::string error;
    if (!a::parse_package_lock(text_of(p::join(game, "packages.lock.json")), lock, error)) return {};
    const a::LockedPackage* l = a::locked_package(lock, name);
    return l == nullptr ? a::LockedPackage{} : *l;
}
namespace pf = package_fixture;
// A folder as a file:// URL, which git reads as a local repository.
std::string file_url(const std::string& folder) { return "file://" + std::string(folder.starts_with('/') ? "" : "/") + folder; }
// git in a test repository under a jage::test::GitIsolation, `input` on its stdin; the first line of its output into `out`.
bool git(const std::string& repo, std::initializer_list<std::string_view> args, std::string* out = nullptr, std::string_view input = {}) {
    std::vector<std::string_view> all{"-C", repo, "-c", "user.name=JAGE test", "-c", "user.email=test@invalid", "-c", "commit.gpgsign=false", "-c", "tag.gpgsign=false",
                                      "-c", "core.autocrlf=false", "-c", "init.defaultBranch=main"};
    all.insert(all.end(), args.begin(), args.end());
    p::Process child;
    std::string text, errors;
    if (!child.start(p::ProgramClass::Toolchain, "git", all, {}, true)) return false;
    const bool wrote = child.write(input);
    child.close_stdin();
    for (bool open = true, err_open = true; open || err_open;) {
        if (open) open = child.read(text, 100);
        if (err_open) err_open = child.read_stderr(errors, 100);
    }
    const bool ok = wrote && child.wait(60000) == 0;
    if (!ok) std::printf("    git %s: %s\n", std::string(*args.begin()).c_str(), errors.c_str());
    if (out != nullptr) *out = text.substr(0, text.find_first_of("\r\n"));
    return ok;
}
constexpr std::string_view kNeedsGlyphs = R"([{"name":"glyphs","range":{"from":"1.0.0","below":"2.0.0"}}])";

// A game in a repository and a folder feed in it or beside it; the export home and the package store are the test's own.
struct FeedGame {
    jage::test::TempDir temp;
    std::string dir, repo, feed, game, home, store;
    pf::EnvVar home_var, store_var;
    FeedGame(std::string_view tag, bool feed_in_repository)
        : temp(tag, false), dir(temp.path()), repo(p::join(dir, "repo")), feed(p::join(feed_in_repository ? repo : dir, "feeds/local")), game(p::join(repo, "game")),
          home(p::join(dir, "home")), store(p::join(dir, "store")), home_var("JAGE_EXPORT_HOME", home), store_var("JAGE_PACKAGES_DIR", store) {
        std::string error;
        JAGE_CHECK(p::create_directories(p::join(repo, ".git")) && jage::scene::Project::create(game, "Game", error));
    }
    bool publish(const std::string& name, const std::string& version, std::string_view dependencies = "[]") {
        return pf::publish(feed, {pf::pack(dir, name, version, dependencies)}, home);
    }
};
// A row's range as from..below.
std::string row_range(const std::string& game, std::string_view name) {
    const j::Value doc = parse(text_of(p::join(game, "project.json")));
    const j::Value* rows = doc.find("dependencies");
    if (rows == nullptr) return {};
    for (const j::Value& r : rows->as_array())
        if (const j::Value* n = r.find("name"); n != nullptr && n->as_string() == name)
            if (const j::Value* range = r.find("range"); range != nullptr) return range->find("from")->as_string() + ".." + range->find("below")->as_string();
    return {};
}
// The game's lock after `edit`, written back.
bool edit_lock(const std::string& game, const std::function<void(a::PackageLock&)>& edit) {
    a::PackageLock lock;
    std::string error;
    if (!a::parse_package_lock(text_of(p::join(game, "packages.lock.json")), lock, error)) return false;
    edit(lock);
    return p::write_text(p::join(game, "packages.lock.json"), a::write_package_lock(lock));
}
// Everything below a folder with its bytes, by relative name.
std::map<std::string, std::string> tree_of(const std::string& folder) {
    std::map<std::string, std::string> out;
    snapshot(folder, {}, out);
    return out;
}
// stdout as a pipe whose reader is gone: the records' reader of an editor that cancelled, from the first record on
class ReaderGone {
public:
    ReaderGone() {
        std::fflush(stdout);
        (void)std::setvbuf(stdout, nullptr, _IONBF, 0);
        int ends[2] = {-1, -1};
#if defined(_WIN32)
        if (::_pipe(ends, 4096, _O_BINARY) != 0) return;
        saved_ = ::_dup(::_fileno(stdout));
        (void)::_dup2(ends[1], ::_fileno(stdout));
        (void)::_close(ends[1]);
        (void)::_close(ends[0]);
#else
        if (::pipe(ends) != 0) return;
        pipe_signal_ = std::signal(SIGPIPE, SIG_IGN);
        saved_ = ::dup(::fileno(stdout));
        (void)::dup2(ends[1], ::fileno(stdout));
        (void)::close(ends[1]);
        (void)::close(ends[0]);
#endif
    }
    ~ReaderGone() {
        if (saved_ < 0) return;
#if defined(_WIN32)
        (void)::_dup2(saved_, ::_fileno(stdout));
        (void)::_close(saved_);
#else
        (void)::dup2(saved_, ::fileno(stdout));
        (void)::close(saved_);
        (void)std::signal(SIGPIPE, pipe_signal_);
#endif
        std::clearerr(stdout);
        (void)std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
    }
    ReaderGone(const ReaderGone&) = delete;
    ReaderGone& operator=(const ReaderGone&) = delete;
    [[nodiscard]] bool ok() const { return saved_ >= 0; }
private:
    int saved_ = -1;
#if !defined(_WIN32)
    void (*pipe_signal_)(int) = SIG_DFL;
#endif
};
}  // namespace

// add, remove and resolve with path rows change the row and the lock and nothing else; --dry-run writes nothing; a merge of two rows resolves.
JAGE_TEST(package_project, commands_change_only_what_they_name) {
    const jage::test::TempDir temp("package-project-commands", false);
    const std::string kit = p::join(temp.path(), "kit"), audio = p::join(temp.path(), "audio"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.4.0","prefix":"kitbase","project":"source/Kit.csproj","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(kit, "source/Kit.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />"));
    JAGE_CHECK(write(p::join(kit, "assets/fonts/font.txt"), "shared font bytes"));
    JAGE_CHECK(write(p::join(audio, "package.json"), R"({"name":"sf-audio","version":"1.2","assets":"assets","licence":"proprietary"})"));
    JAGE_CHECK(write(p::join(audio, "assets/tone.txt"), "tone"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(write(p::join(game, "source/Game.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n</Project>\n"));
    const std::string g = game;

    auto before = files_of(game);
    JAGE_CHECK(package({"add", "../kit", "--project", g, "--json"}) == 0);
    auto after = files_of(game);
    JAGE_CHECK(changed(before, after) == (std::vector<std::string>{"packages.lock.json", "project.json"}));
    JAGE_CHECK(locked(game, "kit").version == "1.4.0" && locked(game, "kit").source == "path");
    const std::string props = text_of(p::join(game, "cache/code/Jage.Packages.props"));
    JAGE_CHECK(props.find("$(MSBuildThisFileDirectory)../../../kit/source/Kit.csproj") != std::string::npos);
    JAGE_CHECK(props.find("<JagePackageAssemblies>;Kit;</JagePackageAssemblies>") != std::string::npos);
    JAGE_CHECK(text_of(p::join(game, "source/Game.csproj")).find("JagePackages") == std::string::npos);
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(game, read, error) && read.size() == 1 && read[0].prefix == "kitbase" && read[0].source == "path");
    const std::string lock_one = text_of(p::join(game, "packages.lock.json")), project_one = text_of(p::join(game, "project.json"));

    before = after;
    JAGE_CHECK(package({"add", "../audio", "--project", g, "--dry-run"}) == 0);
    JAGE_CHECK(changed(before, files_of(game)).empty());
    JAGE_CHECK(package({"add", "../audio", "--project", g}) == 0);
    after = files_of(game);
    JAGE_CHECK(changed(before, after) == (std::vector<std::string>{"packages.lock.json", "project.json"}));
    JAGE_CHECK(locked(game, "sf-audio").version == "1.2.0" && locked(game, "kit").version == "1.4.0");
    const std::string lock_two = text_of(p::join(game, "packages.lock.json")), project_two = text_of(p::join(game, "project.json"));

    before = after;
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(game)).empty());
    JAGE_CHECK(package({"remove", "sf-audio", "--project", g, "--dry-run"}) == 0);
    JAGE_CHECK(changed(before, files_of(game)).empty());
    JAGE_CHECK(package({"remove", "sf-audio", "--project", g}) == 0);
    JAGE_CHECK(text_of(p::join(game, "packages.lock.json")) == lock_one && text_of(p::join(game, "project.json")) == project_one);
    JAGE_CHECK(package({"remove", "sf-audio", "--project", g}) == 1);

    // a git merge of two adds: the rows of both, the lock of one side, project.json formatted by another tool; resolve writes the lock alone
    JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write_line(parse(project_two))));
    JAGE_CHECK(!a::read_packages(game, read, error) && error.find("jage package resolve") != std::string::npos);
    before = files_of(game);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(game)) == (std::vector<std::string>{"packages.lock.json"}));
    JAGE_CHECK(text_of(p::join(game, "packages.lock.json")) == lock_two);

    // a version bump and an engine range in a path package make the lock stale by rule (b); resolve takes them
    JAGE_CHECK(write(p::join(audio, "package.json"), R"({"name":"sf-audio","version":"1.3.0","assets":"assets","licence":"proprietary"})"));
    JAGE_CHECK(!a::read_packages(game, read, error) && error.find("is 1.3.0 now") != std::string::npos);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(locked(game, "sf-audio").version == "1.3.0" && locked(game, "kit").version == "1.4.0");
    JAGE_CHECK(write(p::join(audio, "package.json"), R"({"name":"sf-audio","version":"1.3.0","engine":{"compatible":{"from":"0.0.0-a","below":"99999.0.0"}},"assets":"assets","licence":"proprietary"})"));
    JAGE_CHECK(!a::read_packages(game, read, error) && error.find("the engine range of the path package sf-audio changed") != std::string::npos);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(locked(game, "sf-audio").has_engine && locked(game, "sf-audio").engine.from == "0.0.0-a");

    // usage errors are exit 2, refusals exit 1
    JAGE_CHECK(package({"list", "--dry-run", "--project", g}) == 2);
    JAGE_CHECK(package({"add", "../kit", "--project", g}) == 1);
    JAGE_CHECK(package({"add", "../nowhere", "--project", g}) == 1);
}

// Every descriptor key is validated, assemblies and tests among them; the keys this engine does not read refuse the package by name.
JAGE_TEST(package_project, every_descriptor_key_is_checked_and_an_unread_one_refuses_the_package) {
    const jage::test::TempDir temp("package-project-descriptor", false);
    const std::string kit = p::join(temp.path(), "kit");
    JAGE_CHECK(write(p::join(kit, "assets/a.txt"), "a"));
    JAGE_CHECK(write(p::join(kit, "lib/Kit.dll"), "il") && write(p::join(kit, "lib/Kit.txt"), "il") && write(p::join(kit, "other/kit.dll"), "il"));
    a::PackageDescriptor d;
    std::string error;
    const auto refused = [&](std::string_view descriptor, std::string_view words) {
        if (!write(p::join(kit, "package.json"), descriptor)) return false;
        const bool ok = a::read_package_descriptor(kit, d, error);
        return !ok && error.find(words) != std::string::npos;
    };
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","ios":{"usage":{"camera":""}}})", "ios.usage.camera must be the text the system shows"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","ios":{"plist":"lib/Kit.txt"}})", "ios.plist must name a .json file"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","ios":{"entitlements":"x"}})", "ios has the member entitlements, which is neither plist nor usage"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","native_libraries":{"foo-bar":["lib/Kit.dll"]}})", "native_libraries names the key foo-bar, which is no native library key"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","notices":"lib/None.txt"})", "notices names lib/None.txt, which is no file of the package"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","cmake_module":"lib"})", "cmake_module must name a folder of the package that holds jage_module.cmake"));
    for (const char* module : {"a;b", "mod[1]", "m#x", "m$x", "m@x", "m%x", "m'x"})
        JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","cmake_module":")" + std::string(module) + R"("})", "cmake_module " + std::string(module) + " holds the character"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","platforms":[]})", "platforms must be a list of platform names"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","platforms":["macos","macos"]})", "platforms names a platform twice"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assemblies":["lib/Kit.txt"]})", "assemblies names lib/Kit.txt, which is no .dll file"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assemblies":["lib/Kit.dll","other/kit.dll"]})", "assemblies names two files called kit.dll"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assemblies":[]})", "assemblies must be a list of .dll files"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","tests":"lib/Kit.dll"})", "tests must name a .csproj file"));
    JAGE_CHECK(write(p::join(kit, "tests/Kit.Tests.csproj"), "<Project />"));
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","assemblies":["lib/Kit.dll"],"tests":"tests/Kit.Tests.csproj"})"));
    JAGE_CHECK(a::read_package_descriptor(kit, d, error) && d.parts == (std::vector<std::string>{"assemblies"}));
    JAGE_CHECK(write(p::join(kit, "cmake/jage_module.cmake"), "jage_module(NAME kit LIBRARIES kit)\n"));
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","notices":"lib/Kit.txt","platforms":["macos","android"],"cmake_module":"cmake"})"));
    JAGE_CHECK(a::read_package_descriptor(kit, d, error) && d.parts == (std::vector<std::string>{"cmake_module"}) && d.notices == "lib/Kit.txt" && d.cmake_module == "cmake");
    JAGE_CHECK(d.platforms == (std::vector<std::string>{"android", "macos"}));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","dependencies":[{"name":"b","path":"../b"}]})", "names path"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0-RC.1","licence":"MIT","assets":"assets"})", "version must be"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"01.2.0","licence":"MIT","assets":"assets"})", "version must be"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT"})", "it has none of project"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"../outside"})", "assets"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","engine":{"compatible":{"from":"0.3.0","below":"0.2.0"}}})", "engine must be"));
    JAGE_CHECK(write(p::join(kit, "jage-export.json"), "{}"));
    JAGE_CHECK(refused(R"({"name":"kit","version":"1.0","licence":"MIT","assets":"assets"})", "jage-export.json at its root"));
    JAGE_CHECK(a::read_package_descriptor(kit, d, error, a::DescriptorRead::StoreEntry) && d.version == "1.0.0" && d.parts == (std::vector<std::string>{"assets"}));
}

JAGE_TEST(package_project, tool_parts_and_server_libraries_are_checked_together) {
    const jage::test::TempDir temp("package-tool-parts", false);
    const std::string kit = p::join(temp.path(), "kit");
    const std::string descriptor = R"({"name":"kit","version":"1.0.0","licence":"MIT","tool_parts":{"parts":[{"id":"sdk","version":"1.0","folder":"packages/kit/sdk","archives":[{"host":"macos-arm64","file":"sdk.zip","size":1,"sha256":"0000000000000000000000000000000000000000000000000000000000000000","format":"zip"}],"files":{"libClient.dylib":"0000000000000000000000000000000000000000000000000000000000000000","libServer.dylib":"0000000000000000000000000000000000000000000000000000000000000000"}}]},"native_libraries":{"osx-arm64":["tool:sdk/libClient.dylib"]},"server_native_libraries":{"osx-arm64":["tool:sdk/libServer.dylib"]}})";
    JAGE_CHECK(write(p::join(kit, "package.json"), descriptor));
    a::PackageDescriptor d;
    std::string error;
    JAGE_CHECK(a::read_package_descriptor(kit, d, error));
    JAGE_CHECK(d.tool_parts.type() == j::Type::Object && d.server_native_libraries.size() == 1);
    JAGE_CHECK(d.native_libraries[0].second == (std::vector<std::string>{"tool:sdk/libClient.dylib"}));
    JAGE_CHECK(d.server_native_libraries[0].second == (std::vector<std::string>{"tool:sdk/libServer.dylib"}));
    const std::string game = p::join(temp.path(), "game");
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(package({"add", "../kit", "--project", game, "--json"}) == 0);
    const std::string home = p::join(temp.path(), "isolated-home");
    const auto unknown = package_fixture::cli({"engine", "module", "install", "unknown-module", "--progress"}, {{"JAGE_EXPORT_HOME", home}});
    j::Value refusal;
    j::ParseError parse_error;
    JAGE_CHECK(unknown.exit_code != 0 && j::parse(unknown.stdout_text, refusal, parse_error));
    JAGE_CHECK(refusal.find("ok") != nullptr && refusal.find("ok")->type() == j::Type::Bool && !refusal.find("ok")->as_bool() && refusal.find("error") != nullptr);
    const std::string archives = p::join(temp.path(), "archives");
    JAGE_CHECK(write(p::join(archives, "tiny"), "x"));
    a::GamePackage local;
    local.name = "kit";
    local.tool_parts = d.tool_parts;
    auto unlicensed = local;
    unlicensed.tool_parts.find("parts")->as_array().front().set("licence", j::Value("unknown"));
    b::ModuleTable refused;
    JAGE_CHECK(!b::package_module_table(unlicensed, refused, error) && error.contains("licence"));
    error.clear();
    auto& pin = local.tool_parts.find("parts")->as_array().front();
    auto& archive = pin.find("archives")->as_array().front();
    archive.set("host", j::Value(b::tool_host()));
    archive.set("file", j::Value("tiny"));
    archive.set("format", j::Value("file"));
    archive.set("sha256", j::Value(jage::core::sha256(std::string_view("x")).hex()));
    b::ModuleInstallOptions install;
    install.home = home;
    install.archives = archives;
    for (const char* path : {"packages/kit/sdk", "packages/kit/other"}) {
        pin.set("folder", j::Value(path));
        b::ModuleTable pins;
        std::vector<b::ModulePartReport> parts;
        JAGE_CHECK(b::package_module_table(local, pins, error) && b::install_module(pins, install, parts, error));
    }
    const auto reinstall = [&](const char* version, const char* content) {
        pin.set("version", j::Value(version));
        JAGE_CHECK(write(p::join(archives, "tiny"), content));
        archive.set("sha256", j::Value(jage::core::sha256(std::string_view(content)).hex()));
        b::ModuleTable pins;
        std::vector<b::ModulePartReport> parts;
        JAGE_CHECK(b::package_module_table(local, pins, error));
        const auto before = b::part_states(pins, home, false);
        JAGE_CHECK(before.size() == 1 && before.front().state == "update");
        JAGE_CHECK(b::install_module(pins, install, parts, error));
        std::string installed;
        JAGE_CHECK(p::read_text(p::join(home, "tools/packages/kit/other/tiny"), installed) && installed == content);
        const auto after = b::part_states(pins, home, false);
        JAGE_CHECK(after.size() == 1 && after.front().state == "installed" && after.front().installed_version == version);
    };
    reinstall("0.9", "y");
    reinstall("0.9", "z");
    const std::string target = p::join(home, "tools/packages/kit/sdk/tiny"), neighbour = p::join(home, "tools/packages/kit/other/tiny");
    JAGE_CHECK(p::exists(target) && p::exists(neighbour));
    std::vector<std::string> pruned;
    std::uint64_t bytes = 0;
    JAGE_CHECK(b::prune_modules(home, true, pruned, bytes, error) && pruned.empty());
    const auto removed = package_fixture::cli({"engine", "module", "remove", "package.kit", "--project", game, "--json"}, {{"JAGE_EXPORT_HOME", home}});
    JAGE_CHECK(removed.exit_code == 0 && !p::exists(target) && p::exists(neighbour));
    const std::string runner = descriptor.substr(0, descriptor.size() - 1) +
        R"(,"build_steps":[{"name":"test","kind":"run","tool":"tool:sdk/make","args":[],"seconds":5,"outputs":[{"from":"result","to":"data","class":"data"}]}]})";
    JAGE_CHECK(write(p::join(kit, "package.json"), runner));
    JAGE_CHECK(a::read_package_descriptor(kit, d, error));
    {
        const jage::core::McpCallScope caller;
        JAGE_CHECK(a::read_package_descriptor(kit, d, error));
        std::vector<a::GamePackage> packages;
        JAGE_CHECK(a::read_packages(game, packages, error) && packages.size() == 1 && packages.front().build_steps.type() == j::Type::Array);
        const std::string another = p::join(temp.path(), "other-game");
        JAGE_CHECK(jage::scene::Project::create(another, "Game", error));
        JAGE_CHECK(package({"add", "../kit", "--project", another, "--json"}) != 0);
        JAGE_CHECK(!p::exists(p::join(another, "packages.lock.json")));
    }
    std::string invalid = descriptor;
    invalid.replace(invalid.find("packages/kit/sdk"), std::string("packages/kit/sdk").size(), "android-sdk/platform-tools");
    JAGE_CHECK(write(p::join(kit, "package.json"), invalid));
    JAGE_CHECK(!a::read_package_descriptor(kit, d, error) && error.find("packages/kit/") != std::string::npos);
    for (const char* field : {R"("rol":"client")", R"("role":"clients")", R"("platfoms":["linux"])", R"("platforms":"linux")", R"("storefront":"steem")"}) {
        invalid = descriptor.substr(0, descriptor.size() - 1) + R"(,"build_steps":[{"name":"test","kind":"write","to":"data","class":"data","text":"ok",)" + field + "}]}";
        JAGE_CHECK(write(p::join(kit, "package.json"), invalid));
        JAGE_CHECK(!a::read_package_descriptor(kit, d, error) && error.find("build_steps") != std::string::npos);
    }
    invalid = descriptor;
    const std::size_t at = invalid.find("tool:sdk/libClient.dylib");
    JAGE_CHECK(at != std::string::npos);
    invalid.replace(at, std::string("tool:sdk").size(), "tool:missing");
    JAGE_CHECK(write(p::join(kit, "package.json"), invalid));
    JAGE_CHECK(!a::read_package_descriptor(kit, d, error) && error.find("no file of a pinned tool part") != std::string::npos);
}

// A command whose closure a reader refuses writes nothing: an undeclared override exits 1 and leaves project.json and the lock as they were.
JAGE_TEST(package_project, a_closure_a_reader_refuses_writes_no_file) {
    const jage::test::TempDir temp("package-project-refused", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kitbase","version":"2.0.0","assets":"assets","licence":"proprietary"})"));
    JAGE_CHECK(write(p::join(kit, "assets/styles/theme.uss"), "Label {}"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(write(p::join(game, "assets/kitbase/styles/theme.uss"), "Label { color: red; }"));
    JAGE_CHECK(write(p::join(game, "assets/kitbase/extra.png"), "not declared"));
    const std::string g = game;
    const auto before = files_of(game);
    JAGE_CHECK(package({"add", "../kit", "--override", "styles/theme.uss", "--project", g, "--dry-run"}) == 1);
    JAGE_CHECK(package({"add", "../kit", "--override", "styles/theme.uss", "--project", g}) == 1);
    JAGE_CHECK(changed(before, files_of(game)).empty());
    JAGE_CHECK(!p::exists(p::join(game, "packages.lock.json")));
}

// The lock format is frozen: fixed rows give a fixed roots hash whatever the member order of a range, and a fixed closure fixed lock bytes.
JAGE_TEST(package_project, the_roots_hash_and_the_lock_text_have_fixed_bytes) {
    const j::Value rows = parse(R"([{"name":"tools","git":"ssh://git@git.example.com/x/tools.git","rev":"v0.3.0","subfolder":"package"},
        {"name":"sf-audio","range":{"below":"2.0.0","from":"1.2.0"},"feed":"https://feed.example/jage"},{"name":"kitbase","path":"../Base.Kit","prefix":"base","overrides":["a.uss"]}])");
    const std::string roots = "034f902b5ed1d7609a3d75fc0a39bfd8e24762c266c71f2c158e6c54b493722b";
    std::string error;
    JAGE_CHECK(a::check_dependency_rows(rows, error));
    JAGE_CHECK(a::package_roots_hash(rows) == roots);
    JAGE_CHECK(!a::check_dependency_rows(parse(R"([{"name":"a","range":{"from":"1.0.0","below":"2.0.0","pin":"x"}}])"), error) && error.find("needs a range") != std::string::npos);
    a::LockedPackage base, audio, tools;
    base.name = "kitbase"; base.version = "2.0.0"; base.source = "path"; base.path = "../Base.Kit"; base.has_engine = true; base.engine = {"0.1.0", "1.0.0"};
    base.dependencies = {{"sf-audio", {"1.2.0", "2.0.0"}}};
    audio.name = "sf-audio"; audio.version = "1.2.0"; audio.source = "feed"; audio.cls = "licensed"; audio.location = "https://feed.example/jage"; audio.file = "sf-audio-1.2.0.jagepackage";
    audio.sha256 = std::string(64, 'a'); audio.size = 18340211; audio.tree = std::string(64, 'b'); audio.prefix = "audio"; audio.abi_layouts = {"00000000000000ab"};
    tools.name = "tools"; tools.version = "0.3.0"; tools.source = "git"; tools.git = "ssh://git@git.example.com/x/tools.git"; tools.rev = "v0.3.0"; tools.subfolder = "package";
    tools.commit = std::string(40, 'c'); tools.tree = std::string(64, 'd');
    a::PackageLock lock;
    lock.roots = roots;
    lock.order = {"sf-audio", "kitbase", "tools"};
    lock.packages = {base, audio, tools};
    const std::string text = a::write_package_lock(lock);
    JAGE_CHECK(text == R"({
  "format": "jage-package-lock",
  "version": 1,
  "roots": "034f902b5ed1d7609a3d75fc0a39bfd8e24762c266c71f2c158e6c54b493722b",
  "order": [
    "sf-audio",
    "kitbase",
    "tools"
  ],
  "packages": [
    {
      "name": "kitbase",
      "version": "2.0.0",
      "source": "path",
      "path": "../Base.Kit",
      "engine": {
        "compatible": {
          "from": "0.1.0",
          "below": "1.0.0"
        },
        "abi_layouts": []
      },
      "dependencies": [
        {
          "name": "sf-audio",
          "range": {
            "from": "1.2.0",
            "below": "2.0.0"
          }
        }
      ]
    },
    {
      "name": "sf-audio",
      "version": "1.2.0",
      "source": "feed",
      "class": "licensed",
      "location": "https://feed.example/jage",
      "file": "sf-audio-1.2.0.jagepackage",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "size": 18340211,
      "tree": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "prefix": "audio",
      "engine": {
        "abi_layouts": [
          "00000000000000ab"
        ]
      }
    },
    {
      "name": "tools",
      "version": "0.3.0",
      "source": "git",
      "git": "ssh://git@git.example.com/x/tools.git",
      "rev": "v0.3.0",
      "subfolder": "package",
      "commit": "cccccccccccccccccccccccccccccccccccccccc",
      "tree": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"
    }
  ]
}
)");
    a::PackageLock back;
    JAGE_CHECK(a::parse_package_lock(text, back, error) && a::write_package_lock(back) == text);
    // a hash that would become a path segment, and an order that puts a package before its dependency, are refused
    std::string bad = text;
    bad.replace(bad.find(std::string(40, 'c')), 40, "../../x");
    JAGE_CHECK(!a::parse_package_lock(bad, back, error) && error.find("a commit 40 or 64") != std::string::npos);
    bad = text;
    const std::string ordered = "\"sf-audio\",\n    \"kitbase\"", reversed = "\"kitbase\",\n    \"sf-audio\"";
    bad.replace(bad.find(ordered), ordered.size(), reversed);
    JAGE_CHECK(!a::parse_package_lock(bad, back, error) && error.find("kitbase stands before its dependency sf-audio") != std::string::npos);
}

JAGE_TEST(package_project, a_paused_reader_keeps_the_blob_and_only_received_bytes_restart_its_limit) {
    constexpr std::int64_t s = 1'000'000'000;
    b::detail::GitReadWatch watch(0);
    JAGE_CHECK(!watch.stopped(1200 * s, true, false));
    JAGE_CHECK(!watch.stopped(1201 * s, true, true));
    for (int i = 1; i <= 120; ++i) JAGE_CHECK(!watch.stopped((1201 + i) * s, true, false));
    JAGE_CHECK(watch.stopped(1321 * s + 1, true, false));
    JAGE_CHECK(!watch.stopped(1322 * s, false, true) && watch.stopped(1323 * s, false, false));
}

// A git row comes from the previous lock while URL, rev and subfolder hold; a changed rev is fetched, and a source that is not there is refused.
JAGE_TEST(package_project, a_git_row_is_kept_from_the_lock_until_its_rev_changes) {
    const jage::test::GitIsolation isolated;
    const jage::test::TempDir temp("package-project-git", false);
    const std::string store = p::join(temp.path(), "store"), game = p::join(temp.path(), "game"), commit(40, 'c'), url = file_url(p::join(temp.path(), "no-repository"));
    const pf::EnvVar cache_var("JAGE_USER_CACHE_DIR", p::join(temp.path(), "user-cache"));
    std::string previous_store;
    const bool had = p::get_env("JAGE_PACKAGES_DIR", previous_store);
    JAGE_CHECK(p::set_env("JAGE_PACKAGES_DIR", store));
    const std::string entry = p::join(store, "_git/tools/" + commit);
    JAGE_CHECK(write(p::join(entry, "package.json"), R"({"name":"tools","version":"0.3.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(entry, "assets/tool.txt"), "tool"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    j::Value doc = parse(text_of(p::join(game, "project.json")));
    const j::Value rows = parse(R"([{"name":"tools","git":")" + url + R"(","rev":"v0.3.0","subfolder":"package"}])");
    doc.set("dependencies", rows);
    JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write(doc)));
    a::LockedPackage tools;
    tools.name = "tools"; tools.version = "0.3.0"; tools.source = "git"; tools.git = url; tools.rev = "v0.3.0"; tools.subfolder = "package";
    tools.commit = commit; tools.tree = std::string(64, 'd');
    a::PackageLock lock;
    lock.roots = a::package_roots_hash(rows);
    lock.order = {"tools"};
    lock.packages = {tools};
    const std::string lock_text = a::write_package_lock(lock);
    JAGE_CHECK(p::write_text(p::join(game, "packages.lock.json"), lock_text));
    const std::string g = game;
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(text_of(p::join(game, "packages.lock.json")) == lock_text);
    doc.set("dependencies", parse(R"([{"name":"tools","git":")" + url + R"(","rev":"v0.4.0","subfolder":"package"}])"));
    JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write(doc)));
    JAGE_CHECK(package({"resolve", "--project", g}) == 1);
    JAGE_CHECK(text_of(p::join(game, "packages.lock.json")) == lock_text);
    JAGE_CHECK(had ? p::set_env("JAGE_PACKAGES_DIR", previous_store) : p::unset_env("JAGE_PACKAGES_DIR"));
}

// A git source locks its commit and tree, a moved tag waits for update; refusals of the source or its content never repeat a secret.
JAGE_TEST(package_project, a_git_source_is_locked_to_its_commit) {
    const jage::test::GitIsolation isolated;
    FeedGame f("package-project-git-source", false);
    const std::string cache = p::join(f.dir, "user-cache"), repo = p::join(f.dir, "tools-repo"), url = file_url(repo), g = f.game;
    const pf::EnvVar cache_var("JAGE_USER_CACHE_DIR", cache);
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}, {"JAGE_USER_CACHE_DIR", cache}, {"JAGE_BATCH", "1"}};
    const std::string descriptor = R"({"name":"tools","version":"0.3.0","licence":"MIT","assets":"assets","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})";
    JAGE_CHECK(p::create_directories(repo) && git(repo, {"init", "-q"}));
    JAGE_CHECK(write(p::join(repo, "package/package.json"), descriptor) && write(p::join(repo, "package/assets/tools/tool.txt"), "first\r\n") &&
               write(p::join(repo, "package/.notes"), "left out") && write(p::join(repo, "readme.txt"), "outside the subfolder"));
    std::string first, second;
    JAGE_CHECK(git(repo, {"add", "-A"}) && git(repo, {"commit", "-q", "-m", "first"}) && git(repo, {"tag", "v0.3.0"}) && git(repo, {"rev-parse", "HEAD"}, &first));
    JAGE_CHECK(package({"add", "--git", url, "--rev", "v0.3.0", "--subfolder", "package", "--project", g}) == 0);
    const a::LockedPackage locked_first = locked(g, "tools");
    b::PackageFolder folder;
    std::string error;
    JAGE_CHECK(b::read_package_folder(p::join(repo, "package"), folder, error));
    JAGE_CHECK(locked_first.source == "git" && locked_first.commit == first && locked_first.rev == "v0.3.0" && locked_first.subfolder == "package" && locked_first.tree == folder.tree);
    const std::string entry = p::join(f.store, "_git/tools/" + first);
    JAGE_CHECK(text_of(p::join(entry, "assets/tools/tool.txt")) == "first\r\n" && !p::exists(p::join(entry, ".notes")) && !p::exists(p::join(entry, "readme.txt")));
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 1 && read[0].source == "git" && read[0].version == "0.3.0");

    // the tag moves: resolve and restore keep the locked commit, update takes the new one
    JAGE_CHECK(write(p::join(repo, "package/assets/tools/tool.txt"), "second") && git(repo, {"commit", "-q", "-a", "-m", "second"}) && git(repo, {"tag", "-f", "v0.3.0"}) &&
               git(repo, {"rev-parse", "HEAD"}, &second) && second != first);
    const std::string lock_text = text_of(p::join(g, "packages.lock.json"));
    JAGE_CHECK(package({"resolve", "--project", g}) == 0 && text_of(p::join(g, "packages.lock.json")) == lock_text);
    JAGE_CHECK(p::remove_directory(entry) && package({"restore", "--project", g}) == 0 && text_of(p::join(g, "packages.lock.json")) == lock_text);
    JAGE_CHECK(text_of(p::join(entry, "assets/tools/tool.txt")) == "first\r\n");
    JAGE_CHECK(package({"verify", "--project", g}) == 0);
    const p::ProcessResult updated_git = pf::cli({"package", "update", "tools", "--project", g, "--progress"}, env);
    JAGE_CHECK(updated_git.exit_code == 0 && pf::has(updated_git.stdout_text, "\"step\":\"fetch " + url + "\"") && pf::has(updated_git.stdout_text, "\"ok\":true"));
    JAGE_CHECK(locked(g, "tools").commit == second && text_of(p::join(f.store, "_git/tools/" + second + "/assets/tools/tool.txt")) == "second");

    // refused before git runs, or for what the commit holds; the lock stays as it is
    JAGE_CHECK(git(repo, {"checkout", "-q", "-b", "lfs"}));
    JAGE_CHECK(write(p::join(repo, "package/assets/tools/big.bin"), "version https://git-lfs.github.com/spec/v1\noid sha256:" + std::string(64, 'a') + "\nsize 12\n"));
    JAGE_CHECK(git(repo, {"add", "-A"}) && git(repo, {"commit", "-q", "-m", "lfs"}));
    const std::string updated = text_of(p::join(g, "packages.lock.json"));
    const auto refused = [&](std::initializer_list<std::string_view> args, std::string_view words, std::string_view never = {}) {
        const p::ProcessResult r = pf::cli(args, env);
        const std::string all = r.stdout_text + r.stderr_text;
        const bool ok = r.exit_code == 1 && pf::has(r.stdout_text, words) && (never.empty() || all.find(never) == std::string::npos) && text_of(p::join(g, "packages.lock.json")) == updated;
        if (!ok) std::printf("    exit %d: %s\n", r.exit_code, all.c_str());
        return ok;
    };
    JAGE_CHECK(refused({"package", "add", "--git", url, "--rev", "lfs", "--subfolder", "package", "--project", g}, "assets/tools/big.bin is a Git LFS pointer"));
    JAGE_CHECK(refused({"package", "add", "--git", url, "--rev", "HEAD", "--subfolder", "package", "--project", g}, "assets/tools/big.bin is a Git LFS pointer"));
    JAGE_CHECK(refused({"package", "add", "--git", url, "--rev", "FETCH_HEAD", "--project", g}, "names no pseudo ref other than HEAD"));
    JAGE_CHECK(refused({"package", "add", "--git", "file:///no-repository-here", "--project", g}, "does not appear to be a git repository"));
    JAGE_CHECK(refused({"package", "add", "--git", "ext::true", "--project", g}, "a git source is https://, ssh://, file:// or user@host:path"));
    JAGE_CHECK(refused({"package", "add", "--git", url, "--rev", "--upload-pack=true", "--project", g}, "rev goes with git and is text without a leading -"));
    JAGE_CHECK(refused({"package", "add", "--git", "https://s3cret-token@example.invalid/tools.git", "--project", g}, "an https git source names no user", "s3cret-token"));
    JAGE_CHECK(refused({"package", "add", "--git", "ssh://git:s3cret-password@example.invalid/tools.git", "--project", g}, "a git source holds no password", "s3cret-password"));
}

// Bug: an MCP call checked the folder of a file:// source, and git went on to a repository elsewhere from there.
JAGE_TEST(package_project, a_git_source_leads_to_no_repository_outside_the_folders_of_an_mcp_call) {
    const jage::test::GitIsolation isolated;
    FeedGame f("package-project-git-reach", false);
    const pf::EnvVar cache_var("JAGE_USER_CACHE_DIR", p::join(f.dir, "user-cache"));
    const std::string outside = p::join(f.dir, "outside"), in = p::join(f.dir, "in");
    const std::string descriptor = R"({"name":"tools","version":"0.3.0","licence":"MIT","assets":"assets","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})";
    const auto repository = [&](const std::string& dir) {
        return p::create_directories(dir) && git(dir, {"init", "-q"}) && write(p::join(dir, "package.json"), descriptor) && write(p::join(dir, "assets/tools/tool.txt"), dir) && git(dir, {"add", "-A"}) &&
               git(dir, {"commit", "-q", "-m", "first"});
    };
    std::string commit;
    JAGE_CHECK(repository(outside) && repository(p::join(in, "own")) && git(outside, {"rev-parse", "HEAD"}, &commit));
    const std::string there = p::join(outside, ".git"), objects = p::join(there, "objects");
    const auto made = [&](const std::string& name) { const std::string dir = p::join(in, name); JAGE_CHECK(p::create_directories(dir)); return dir; };
    // an empty repository inside whose branch names the commit outside
    const auto naming = [&](const std::string& name) {
        const std::string dir = made(name);
        JAGE_CHECK(git(dir, {"init", "-q"}) && write(p::join(dir, ".git/refs/heads/main"), commit + "\n"));
        return p::join(dir, ".git");
    };
    JAGE_CHECK(write(p::join(made("file"), ".git"), "gitdir: " + there + "\n"));
    JAGE_CHECK(write(p::join(in, "plain"), "gitdir: " + there + "\n"));
    JAGE_CHECK(p::create_directory_link(there, p::join(made("link"), ".git")));
    JAGE_CHECK(write(p::join(made("common"), ".git/HEAD"), "ref: refs/heads/main\n") && write(p::join(in, "common/.git/commondir"), there + "\n"));
    JAGE_CHECK(write(p::join(naming("alternate"), "objects/info/alternates"), objects + "\n"));
    const std::string linked = naming("objects");
    JAGE_CHECK(p::remove_directory(p::join(linked, "objects")) && p::create_directory_link(objects, p::join(linked, "objects")));
    const std::string pack = naming("folder"), part = commit.substr(0, 2);
    JAGE_CHECK(p::create_directory_link(p::join(objects, part), p::join(pack, "objects/" + part)));
    // a repository inside whose config sends git elsewhere: a partial clone an older git completes while it serves, and a file of its own
    const auto configured = [&](const std::string& name, const std::string& file, const std::string& text) {
        const std::string dir = p::join(in, name);
        std::string before;
        JAGE_CHECK(repository(dir));
        (void)p::read_text(p::join(dir, ".git/" + file), before);
        JAGE_CHECK(write(p::join(dir, ".git/" + file), before + text));
    };
    configured("promisor", "config", "[remote \"Far\"]\n\turl = " + file_url(outside) + "\n\tPromisor = true\n");
    configured("partial", "config", "[Extensions]\n\tpartialClone = far\n");
    configured("worktree-config", "config.worktree", "[remote \"far\"]\n\tpromisor = true\n");
    configured("include", "config", "[include]\n\tpath = " + p::join(outside, ".git/config") + "\n");
    configured("include-if", "config", "[includeIf \"gitdir:/\"]\n\tpath = " + p::join(outside, ".git/config") + "\n");
    // git 2.54 reads the refs of such an address from the folder it names; an extension of a later git may name a place too
    configured("ref-storage", "config", "[core]\n\trepositoryFormatVersion = 1\n[extensions]\n\trefStorage = reftable://" + there + "\n");
    configured("extension", "config", "[extensions]\n\tlaterGit = " + there + "\n");
    configured("known", "config", "[extensions]\n\tpreciousObjects = true\n\tworktreeConfig = true\n");
    const std::string grafts = p::join(in, "info");
    JAGE_CHECK(repository(grafts) && p::remove_directory(p::join(grafts, ".git/info")) && p::create_directory_link(p::join(there, "info"), p::join(grafts, ".git/info")));
    JAGE_CHECK(repository(p::join(in, "grafts")) && write(p::join(outside, "grafts"), commit + "\n") && p::create_directories(p::join(in, "grafts/.git/info")));
    JAGE_CHECK(p::create_symlink(p::join(outside, "grafts"), p::join(in, "grafts/.git/info/grafts")));
    const std::string exclude = p::join(in, "exclude/.git/info/exclude");
    JAGE_CHECK(repository(p::join(in, "exclude")) && p::create_directories(p::parent_path(exclude)) && (!p::exists(exclude) || p::remove_file(exclude)) && p::create_symlink(p::join(outside, "package.json"), exclude));
    // what git writes itself for a repository inside: a .git file, a worktree's common folder, a shared clone's alternate
    const std::string own = p::join(in, "own"), moved = p::join(in, "moved"), tree = p::join(in, "tree");
    JAGE_CHECK(git(own, {"init", "-q", "--separate-git-dir", moved}) && git(own, {"worktree", "add", "-q", "--detach", tree}) && git(in, {"clone", "-q", "--shared", own, "shared"}));
    // beside the folder itself, where git looks last
    JAGE_CHECK(git(f.dir, {"clone", "-q", "--bare", outside, "in.git"}));

    const auto fetched = [&](const std::string& path, const std::vector<std::string>& folders, const std::vector<std::string>& read, std::string& error) {
        const p::ConfinementScope call(p::Confinement{folders, read});
        a::LockedPackage row;
        return b::fetch_git_package("", file_url(path), "", "", true, row, error);
    };
    std::string error;
    for (const char* name : {"file", "plain", "link", "common", "alternate", "objects", "folder", "promisor", "partial", "worktree-config", "include", "include-if", "ref-storage", "extension", "info", "grafts", ""}) {
        const std::string path = *name == 0 ? in : p::join(in, name);
        const bool refused = !fetched(path, {in}, {}, error);
        if (!refused || !pf::has(error, "opens a repository this MCP server may not read")) std::printf("    %s: %s\n", *name == 0 ? "in.git" : name, refused ? error.c_str() : "fetched");
        JAGE_CHECK(refused && pf::has(error, "opens a repository this MCP server may not read"));
    }
    JAGE_CHECK(!fetched(p::join(in, "ref-storage"), {in}, {}, error) && pf::has(error, "extensions.refstorage"));
    JAGE_CHECK(!fetched(p::join(in, "extension"), {in}, {}, error) && pf::has(error, "extensions.latergit"));
    for (const char* name : {"own", "tree", "shared", "known", "exclude"}) {
        const bool ok = fetched(p::join(in, name), {in}, {}, error);
        if (!ok) std::printf("    %s: %s\n", name, error.c_str());
        JAGE_CHECK(ok);
    }
    // a folder the call may only read is a source too; a person's own command follows git
    JAGE_CHECK(!fetched(outside, {in}, {}, error) && pf::has(error, "lies outside") && fetched(p::join(in, "file"), {in}, {outside}, error));
    JAGE_CHECK(!fetched(p::join(in, "promisor"), {in}, {outside}, error) && pf::has(error, "remote.Far.promisor"));  // also where the call may read the folder beside
    a::LockedPackage row;
    JAGE_CHECK(b::fetch_git_package("", file_url(p::join(in, "file")), "", "", true, row, error) && row.name == "tools");
}

// Every file below `dir` with the hash of its bytes, in name order: equal texts mean an untouched folder.
static std::string bytes_below(const std::string& dir) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(dir, entries)) return "unlisted " + dir;
    std::string text;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(dir, e.name);
        std::vector<std::uint8_t> bytes;
        text += e.directory ? bytes_below(path) : path + ' ' + (p::read_file(path, bytes) ? jage::core::sha256(bytes).hex() : std::string("unreadable")) + '\n';
    }
    return text;
}

// A package update a git hook or rebase --exec runs, with the caller's GIT_DIR, GIT_WORK_TREE and GIT_INDEX_FILE, fetches into its
// mirror over the user's ssh command and reads or writes nothing of the caller's repository, its core.sshCommand included.
JAGE_TEST(package_project, a_git_source_fetched_from_a_hook_leaves_the_callers_repository_untouched) {
    const jage::test::GitIsolation isolated;
    FeedGame f("package-project-git-hook", false);
    const std::string cache = p::join(f.dir, "user-cache"), repo = p::join(f.dir, "tools-repo"), caller = p::join(f.dir, "caller"), caller_git = p::join(caller, ".git");
    const pf::EnvVar cache_var("JAGE_USER_CACHE_DIR", cache);
    const auto shell_path = [](std::string path) { std::ranges::replace(path, '\\', '/'); return "'" + path + "'"; };
    const std::string user_ssh = p::join(f.dir, "user-ssh.sh"), caller_ssh = p::join(f.dir, "caller-ssh.sh"), leaked = p::join(caller_git, "leaked");
    JAGE_CHECK(write(user_ssh, "for a; do [ \"$a\" = -G ] && exit 1; done\nexec git upload-pack " + shell_path(repo) + "\n") &&
               write(caller_ssh, "echo leaked >> " + shell_path(leaked) + "\nexit 1\n"));
    const std::string descriptor = R"({"name":"tools","version":"0.3.0","licence":"MIT","assets":"assets","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})";
    std::string first, second;
    JAGE_CHECK(p::create_directories(repo) && git(repo, {"init", "-q"}) && write(p::join(repo, "package/package.json"), descriptor) &&
               write(p::join(repo, "package/assets/tools/tool.txt"), "first") && git(repo, {"add", "-A"}) && git(repo, {"commit", "-q", "-m", "first"}) &&
               git(repo, {"tag", "v0.3.0"}) && git(repo, {"rev-parse", "HEAD"}, &first));
    JAGE_CHECK(git(repo, {"config", "--global", "core.sshCommand", "sh " + shell_path(user_ssh)}));
    JAGE_CHECK(p::create_directories(caller) && git(caller, {"init", "-q"}) && write(p::join(caller, "work.txt"), "caller") && git(caller, {"add", "-A"}) &&
               git(caller, {"commit", "-q", "-m", "caller"}) && git(caller, {"config", "core.sshCommand", "sh " + shell_path(caller_ssh)}));
    const std::string url = "ssh://git@jage-test.invalid/tools.git";
    JAGE_CHECK(package({"add", "--git", url, "--rev", "v0.3.0", "--subfolder", "package", "--project", f.game}) == 0 && locked(f.game, "tools").commit == first);
    JAGE_CHECK(write(p::join(repo, "package/assets/tools/tool.txt"), "second") && git(repo, {"commit", "-q", "-a", "-m", "second"}) && git(repo, {"tag", "-f", "v0.3.0"}) &&
               git(repo, {"rev-parse", "HEAD"}, &second) && second != first);
    const std::string before = bytes_below(caller_git);
    JAGE_CHECK(before.find("index ") != std::string::npos && before.find("config ") != std::string::npos);
    int updated = -1;
    {
        const pf::EnvVar dir("GIT_DIR", caller_git), tree("GIT_WORK_TREE", caller), index("GIT_INDEX_FILE", p::join(caller_git, "index"));
        updated = package({"update", "tools", "--project", f.game});
    }
    const std::string after = bytes_below(caller_git);
    if (after != before) std::printf("    the caller's repository changed:\n--- before\n%s--- after\n%s", before.c_str(), after.c_str());
    JAGE_CHECK(after == before && !p::exists(leaked));
    JAGE_CHECK(updated == 0 && locked(f.game, "tools").commit == second && text_of(p::join(f.store, "_git/tools/" + second + "/assets/tools/tool.txt")) == "second");
}

// A tree name that climbs out of the store on Windows is refused before any file of the commit is written.
JAGE_TEST(package_project, a_git_name_no_system_holds_is_refused_before_a_file_is_written) {
    const jage::test::GitIsolation isolated;
    FeedGame f("package-project-git-name", false);
    const std::string cache = p::join(f.dir, "user-cache"), repo = p::join(f.dir, "name-repo"), url = file_url(repo), g = f.game;
    const pf::EnvVar cache_var("JAGE_USER_CACHE_DIR", cache);
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}, {"JAGE_USER_CACHE_DIR", cache}, {"JAGE_BATCH", "1"}};
    JAGE_CHECK(p::create_directories(repo) && git(repo, {"init", "-q"}));
    JAGE_CHECK(write(p::join(repo, "package.json"), R"({"name":"tools","version":"0.3.0","licence":"MIT","assets":"assets"})") && write(p::join(repo, "assets/tools/tool.txt"), "tool"));
    std::string descriptor, assets_tree, tree, commit;
    JAGE_CHECK(git(repo, {"add", "-A"}) && git(repo, {"commit", "-q", "-m", "base"}) && git(repo, {"rev-parse", "HEAD:package.json"}, &descriptor) &&
               git(repo, {"rev-parse", "HEAD:assets"}, &assets_tree));
    const std::string climbing = "a\\..\\..\\..\\escape.txt";
    const std::string listing = "100644 blob " + descriptor + "\tpackage.json\n040000 tree " + assets_tree + "\tassets\n100644 blob " + descriptor + "\t" + climbing + "\n";
    JAGE_CHECK(git(repo, {"mktree"}, &tree, listing) && git(repo, {"commit-tree", tree, "-m", "climbing name"}, &commit) && git(repo, {"branch", "climbing", commit}));
    const p::ProcessResult r = pf::cli({"package", "add", "--git", url, "--rev", "climbing", "--project", g}, env);
    const bool named = r.exit_code == 1 && pf::has(r.stdout_text, "the git source " + url + ": the name " + climbing + " is no path every system can hold");
    if (!named) std::printf("    exit %d: %s%s\n", r.exit_code, r.stdout_text.c_str(), r.stderr_text.c_str());
    JAGE_CHECK(named);
    for (const std::string& above : {p::join(f.store, "_git"), f.store, f.dir}) JAGE_CHECK(!p::exists(p::join(above, "escape.txt")));
    JAGE_CHECK(!p::exists(p::join(g, "packages.lock.json")));
}

// A second writer of one project is refused naming the first's command and process, and a reader goes on (manual 45, "One writer").
JAGE_TEST(package_project, a_second_writer_of_one_project_is_refused_naming_the_first) {
    const jage::test::TempDir temp("package-project-writers", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.4.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(kit, "assets/note.txt"), "kit"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    // the first writer, as another process holds it: the lock file below the project's cache with its command and process as the note
    const std::string lock_file = p::join(game, "cache/packages/write.lock");
    JAGE_CHECK(p::create_directories(p::parent_path(lock_file)));
    p::FileLock first;
    JAGE_CHECK(first.acquire(lock_file) && first.write_note("jage package update, process 4242"));
    const auto before = files_of(game);
    j::Value out;
    std::string sentence;
    const std::vector<std::string> add{"add", "../kit", "--project", game};
    for (const std::vector<std::string>& writer : {add, std::vector<std::string>{"resolve", "--project", game}, std::vector<std::string>{"migrate", "--project", game}}) {
        sentence.clear();
        JAGE_CHECK(b::package_command_json(writer, out, sentence) == 1);
        JAGE_CHECK(sentence.find("another writer of the project runs on " + game + ": jage package update, process 4242") != std::string::npos);
        if (sentence.find("process 4242") == std::string::npos) std::printf("    %s: %s\n", writer[0].c_str(), sentence.c_str());
    }
    // a writer in another process: the refusal is the last line, and under --progress the last record
    const std::string sentence_of_first = "another writer of the project runs on " + game + ": jage package update, process 4242; run this again when it ends";
    const p::ProcessResult text = pf::cli({"package", "add", "../kit", "--project", game}, {});
    JAGE_CHECK(text.exit_code == 1 && last_line(text.stdout_text) == sentence_of_first);
    const p::ProcessResult records = pf::cli({"package", "add", "../kit", "--project", game, "--progress"}, {});
    const j::Value last = parse(last_line(records.stdout_text));
    JAGE_CHECK(records.exit_code == 1 && last.find("ok") != nullptr && !last.find("ok")->as_bool() && last.find("error") != nullptr && last.find("error")->as_string() == sentence_of_first);
    JAGE_CHECK(changed(before, files_of(game)).empty());
    // a reader and a dry run write nothing and take no lock
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"list", "--project", game}, out, sentence) == 0);
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../kit", "--project", game, "--dry-run"}, out, sentence) == 0);
    // once the first is done the second writes, and leaves the lock free behind it
    first.release();
    JAGE_CHECK(b::package_command_json(add, out, sentence) == 0);
    JAGE_CHECK(locked(game, "kit").version == "1.4.0");
    p::FileLock after;
    JAGE_CHECK(after.acquire(lock_file));
}

// remove --progress writes the step records and the answer as its last record; a reader that is gone stops it before a file is written.
JAGE_TEST(package_project, remove_with_progress_writes_records_and_a_gone_reader_stops_it_before_any_write) {
    const jage::test::TempDir temp("package-project-remove-progress", false);
    const std::string kit = p::join(temp.path(), "kit"), audio = p::join(temp.path(), "audio"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.4.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(kit, "assets/note.txt"), "kit"));
    JAGE_CHECK(write(p::join(audio, "package.json"), R"({"name":"sf-audio","version":"1.2.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(audio, "assets/tone.txt"), "tone"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    j::Value out;
    std::string sentence;
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../kit", "--project", game}, out, sentence) == 0);
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../audio", "--project", game}, out, sentence) == 0);

    // cancelled at its first step, an install of the new lock: nothing written
    auto before = files_of(game);
    int code = -1;
    {
        const ReaderGone gone;
        JAGE_CHECK(gone.ok());
        code = package({"remove", "sf-audio", "--project", game, "--progress"});
    }
    JAGE_CHECK(code == 1);
    JAGE_CHECK(changed(before, files_of(game)).empty() && locked(game, "sf-audio").version == "1.2.0");

    // read to the end: install, write and scan assets, then the answer with the object of --json
    const p::ProcessResult records = pf::cli({"package", "remove", "sf-audio", "--project", game, "--progress"}, {});
    JAGE_CHECK(records.exit_code == 0);
    JAGE_CHECK(pf::has(records.stdout_text, R"({"progress":{"step":"install kit 1.4.0","done":0,"total":1}})"));
    JAGE_CHECK(pf::has(records.stdout_text, R"({"progress":{"step":"write","done":0,"total":0}})"));
    JAGE_CHECK(pf::has(records.stdout_text, R"({"progress":{"step":"scan assets","done":0,"total":0}})"));
    const j::Value last = parse(last_line(records.stdout_text));
    const j::Value* result = last.find("result");
    JAGE_CHECK(last.find("ok") != nullptr && last.find("ok")->as_bool() && last.find("seconds") != nullptr && result != nullptr);
    JAGE_CHECK(result != nullptr && result->find("packages") != nullptr && result->find("packages")->as_array().size() == 1 && result->find("lock")->as_string() == "written");
    JAGE_CHECK(locked(game, "sf-audio").version.empty() && locked(game, "kit").version == "1.4.0");

    // the last package, linked: the new lock installs nothing, and the step before the first write is still a point to stop at, links.json kept
    JAGE_CHECK(write(p::join(temp.path(), "kit-dev/package.json"), R"({"name":"kit","version":"1.5.0-dev","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(temp.path(), "kit-dev/assets/note.txt"), "kit in development"));
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"link", "kit", p::join(temp.path(), "kit-dev"), "--project", game}, out, sentence) == 0);
    const std::string links = p::join(game, "cache/packages/links.json"), links_before = text_of(links);
    JAGE_CHECK(links_before.find("kit-dev") != std::string::npos);
    before = files_of(game);
    {
        const ReaderGone gone;
        code = package({"remove", "kit", "--project", game, "--progress"});
    }
    JAGE_CHECK(code == 1);
    JAGE_CHECK(changed(before, files_of(game)).empty() && locked(game, "kit").version == "1.4.0");
    JAGE_CHECK(text_of(links) == links_before);
}

// A lock file or a lock folder that is a link out of the project is refused before anything is written, and what it names keeps its bytes.
JAGE_TEST(package_project, a_link_at_the_project_lock_is_refused_and_its_target_unchanged) {
    const jage::test::TempDir temp("package-project-lock-link", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game"), outside = p::join(temp.path(), "outside");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.4.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(kit, "assets/note.txt"), "kit"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(write(p::join(outside, "profile.txt"), "a user's own file\n"));
    JAGE_CHECK(p::create_directories(p::join(game, "cache/packages")));
    JAGE_CHECK(p::create_symlink(p::join(outside, "profile.txt"), p::join(game, "cache/packages/write.lock")));
    const auto before = files_of(game);
    j::Value out;
    std::string sentence;
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../kit", "--project", game}, out, sentence) == 1);
    JAGE_CHECK(sentence.find("write.lock is a link") != std::string::npos);
    JAGE_CHECK(text_of(p::join(outside, "profile.txt")) == "a user's own file\n" && changed(before, files_of(game)).empty());
    // the lock itself follows no link either
    p::FileLock through;
    JAGE_CHECK(!through.acquire(p::join(game, "cache/packages/write.lock")) && text_of(p::join(outside, "profile.txt")) == "a user's own file\n");
    // the lock's folder as a link that leaves the project (cache/ itself may lie outside, manual 11)
    JAGE_CHECK(p::remove_directory(p::join(game, "cache/packages")) && p::create_directories(p::join(outside, "packages")));
    JAGE_CHECK(p::create_directory_link(p::join(outside, "packages"), p::join(game, "cache/packages")));
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../kit", "--project", game}, out, sentence) == 1);
    JAGE_CHECK(sentence.find("is a link that leaves the project") != std::string::npos && !p::exists(p::join(outside, "packages/write.lock")));
    // cache/ itself linked out of the project (manual 11): the lock lies in its target and the change goes through
    const std::string other_game = p::join(temp.path(), "other-game"), other_cache = p::join(outside, "other-cache");
    JAGE_CHECK(jage::scene::Project::create(other_game, "Other", error) && p::remove_directory(p::join(other_game, "cache")) && p::create_directories(other_cache));
    JAGE_CHECK(p::create_directory_link(other_cache, p::join(other_game, "cache")));
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../kit", "--project", other_game}, out, sentence) == 0);
    JAGE_CHECK(locked(other_game, "kit").version == "1.4.0" && p::exists(p::join(other_cache, "packages/write.lock")));
}

// A link serves a folder in place of the lock, changes no tracked file, is named by a build and refused by a release build, and leaves with unlink.
JAGE_TEST(package_project, a_link_serves_development_and_never_a_release) {
    FeedGame f("package-project-link", false);
    const std::string g = f.game, kit = p::join(f.repo, "kit"), dev = p::join(f.dir, "kit-dev"), needy = p::join(f.dir, "kit-needs");
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}, {"JAGE_BATCH", "1"}};
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets"})") && write(p::join(kit, "assets/kit/k.txt"), "locked"));
    JAGE_CHECK(write(p::join(dev, "package.json"), R"({"name":"kit","version":"1.1.0-dev","licence":"MIT","assets":"assets"})") && write(p::join(dev, "assets/kit/k.txt"), "linked") &&
               write(p::join(dev, "assets/kit/dev.txt"), "only in the linked folder"));
    JAGE_CHECK(write(p::join(needy, "package.json"), R"({"name":"kit","version":"1.2.0","licence":"MIT","assets":"assets","dependencies":)" + std::string(kNeedsGlyphs) + "}") &&
               write(p::join(needy, "assets/kit/k.txt"), "needs glyphs"));
    JAGE_CHECK(package({"add", "../kit", "--project", g}) == 0);
    const auto before = files_of(g);
    std::string error;
    JAGE_CHECK(b::check_release_packages(g, error));

    JAGE_CHECK(package({"link", "kit", dev, "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(g)).empty());
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 1 && read[0].version == "1.1.0-dev");
    const bool dev_file = std::ranges::any_of(read[0].files, [](const auto& file) { return file.first.ends_with("dev.txt"); });
    JAGE_CHECK(dev_file);
    const p::ProcessResult listed = pf::cli({"package", "list", "--project", g, "--json"}, env);
    const j::Value list = parse(listed.stdout_text);
    const j::Value* packages = list.find("packages");
    JAGE_CHECK(listed.exit_code == 0 && packages != nullptr && packages->as_array().size() == 1);
    const j::Value& row = packages->as_array()[0];
    JAGE_CHECK(row.find("state")->as_string() == "linked" && row.find("linked_version")->as_string() == "1.1.0-dev" && row.find("version")->as_string() == "1.0.0");

    // a build names the link; a release build refuses it
    const std::string runtime = p::join(f.dir, "runtime");
    JAGE_CHECK(write(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") && write(p::join(runtime, "jage-player"), "stand-in"));
    b::BuildOptions o;
    o.project = g;
    o.platform = b::host_platform();
    o.out = p::join(f.dir, "out");
    o.runtime = runtime;
    b::BuildResult built;
    std::string why;
    const bool ok = b::build_project(o, built, why);
    if (!ok) std::printf("    the build stopped: %s\n", why.c_str());
    // play reads the packages through the same read_packages as this build, which packs the linked folder's file
    b::Pack pack;
    JAGE_CHECK(ok && pack.open(p::join(b::layout_directory(o.out), "packs/kit.jagepack"), error) && pack.find(jage::core::sha256(std::string_view("only in the linked folder"))) != nullptr);
    const bool named = std::ranges::any_of(built.warnings, [](const std::string& w) { return w.starts_with("package kit is linked: 1.1.0-dev from "); });
    if (!named) std::printf("    the build's warnings name no link (%zu warnings; %s)\n", built.warnings.size(), why.c_str());
    JAGE_CHECK(named);
    JAGE_CHECK(!b::check_release_packages(g, error) && pf::has(error, "package kit is linked to ") && pf::has(error, "jage package unlink kit"));

    // the linked folder's dependencies must be in the lock as it is
    const p::ProcessResult needs = pf::cli({"package", "link", "kit", needy, "--project", g}, env);
    JAGE_CHECK(needs.exit_code == 1 && pf::has(needs.stdout_text, "the linked folder of kit needs glyphs 1.0.0..2.0.0, which the lock does not hold: add it to the project or unlink"));
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 1 && read[0].version == "1.1.0-dev");

    JAGE_CHECK(package({"unlink", "kit", "--project", g}) == 0);
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 1 && read[0].version == "1.0.0" && b::check_release_packages(g, error));
    JAGE_CHECK(changed(before, files_of(g)).empty());
}

#if !defined(_WIN32)
// Bug: the folder a link led to was used with the backslash of its name read as a separator, another place than the one checked.
JAGE_TEST(package_project, a_link_to_a_folder_with_a_backslash_in_its_name_is_used_as_that_folder) {
    FeedGame f("package-project-backslash", false);
    const std::string g = f.game, real = p::resolved_path(f.dir), kit = p::join(f.repo, "kit"), dev = real + "/dev\\kit", wrong = real + "/dev/kit";
    const std::string link = p::join(f.repo, "linked"), feed = real + "/feeds\\own", feed_link = p::join(f.repo, "feed");
    const auto descriptor = [](const char* version, const char* more) { return std::string(R"({"name":"kit","version":")") + version + R"(","licence":"MIT","assets":"assets")" + more + "}"; };
    JAGE_CHECK(write(p::join(kit, "package.json"), descriptor("1.0.0", "")) && write(p::join(kit, "assets/kit/k.txt"), "locked"));
    JAGE_CHECK(p::create_directories(dev) && p::write_text(dev + "/package.json", descriptor("1.1.0", "")) && write(p::join(wrong, "package.json"), descriptor("9.9.9", "")));
    for (const std::string& folder : {dev, wrong}) JAGE_CHECK(p::create_directories(folder + "/assets/kit") && p::write_text(folder + "/assets/kit/k.txt", "linked"));
    JAGE_CHECK(p::create_symlink(dev, link) && package({"add", "../kit", "--project", g}) == 0);
    std::string error;
    std::vector<a::GamePackage> read;
    JAGE_CHECK(package({"link", "kit", link, "--project", g}) == 0 && a::read_packages(g, read, error) && read.size() == 1);
    if (!read.empty()) std::printf("    linked: %s %s\n", read[0].version.c_str(), read[0].folder.c_str());
    JAGE_CHECK(read.size() == 1 && read[0].version == "1.1.0" && read[0].folder == dev);
    // MSBuild reads that backslash as a separator, so a linked folder with C# is refused by name
    JAGE_CHECK(p::create_directories(dev + "/source") && p::write_text(dev + "/source/Kit.csproj", "<Project Sdk=\"Microsoft.NET.Sdk\" />") &&
               p::write_text(dev + "/package.json", descriptor("1.1.0", R"(,"project":"source/Kit.csproj")")));
    JAGE_CHECK(!a::read_packages(g, read, error) && pf::has(error, "which MSBuild reads as a special character"));
    JAGE_CHECK(package({"unlink", "kit", "--project", g}) == 0);

    // a feed's folder
    JAGE_CHECK(p::create_directories(feed) && p::create_symlink(feed, feed_link));
    JAGE_CHECK(b::feed_location(feed_link) == feed);
    JAGE_CHECK(pf::publish(feed_link, {pf::pack(f.dir, "tone", "1.0.0")}, f.home) && package({"add", "tone", "--from", feed_link, "--project", g}) == 0);
    JAGE_CHECK(!p::exists(real + "/feeds/own"));
}
#endif

// A lock a merge left with conflict markers is stale for list and no previous lock for resolve; a lock of another format version is refused.
JAGE_TEST(package_project, an_unreadable_lock_is_stale_and_resolve_writes_it_again) {
    const jage::test::TempDir temp("package-project-conflict", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(kit, "assets/a.txt"), "a"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    const std::string g = game;
    JAGE_CHECK(package({"add", "../kit", "--project", g}) == 0);
    const std::string lock_text = text_of(p::join(game, "packages.lock.json"));
    JAGE_CHECK(p::write_text(p::join(game, "packages.lock.json"), "<<<<<<< ours\n" + lock_text + "=======\n" + lock_text + ">>>>>>> theirs\n"));
    std::vector<a::GamePackage> read;
    JAGE_CHECK(!a::read_packages(game, read, error) && error.find("run jage package resolve") != std::string::npos);
    JAGE_CHECK(package({"list", "--project", g, "--json"}) == 0);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(text_of(p::join(game, "packages.lock.json")) == lock_text);
    std::string other = lock_text;
    other.replace(other.find("\"version\": 1"), 12, "\"version\": 2");
    JAGE_CHECK(p::write_text(p::join(game, "packages.lock.json"), other));
    JAGE_CHECK(package({"resolve", "--project", g}) == 1);
}

// A packages row of before keeps a version text that is no SemVer, and a key of the format this engine does not read is a warning there.
JAGE_TEST(package_project, a_row_of_before_keeps_its_version_text_and_warns_on_an_unread_key) {
    const jage::test::TempDir temp("package-project-before", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0_b","project":"source/Kit.csproj","assets":"assets","licence":"MIT","notices":"NOTICE.txt"})"));
    JAGE_CHECK(write(p::join(kit, "source/Kit.csproj"), "<Project />"));
    JAGE_CHECK(write(p::join(kit, "assets/a.txt"), "a"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    j::Value doc = parse(text_of(p::join(game, "project.json")));
    doc.set("packages", parse(R"([{"name":"kit","version":"1.0_b","prefix":"kitbase","path":"../kit"}])"));
    JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write(doc)));
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(game, read, error) && read.size() == 1 && read[0].version == "1.0_b");
    const std::vector<std::string> warnings = a::package_unknown_keys(game);
    JAGE_CHECK(std::ranges::count_if(warnings, [](const std::string& w) { return w.find("notices") != std::string::npos; }) == 1);
    const std::string g = game;
    JAGE_CHECK(package({"migrate", "--project", g}) == 1);
}

// The stale check over 20 path packages: its time per call is written to the log (target under 1 ms).
JAGE_TEST(package_project, the_stale_check_of_twenty_path_packages_has_its_measured_time) {
    const jage::test::TempDir temp("package-project-stale-time", false);
    const std::string game = p::join(temp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    j::Array rows;
    for (int i = 0; i < 20; ++i) {
        const std::string name = "p" + std::to_string(10 + i), folder = p::join(temp.path(), name);
        const std::string needs = i == 0 ? std::string() : R"(,"dependencies":[{"name":"p)" + std::to_string(9 + i) + R"(","range":{"from":"1.0.0","below":"2.0.0"}}])";
        JAGE_CHECK(write(p::join(folder, "package.json"), R"({"name":")" + name + R"(","version":"1.0.0","assets":"assets","licence":"MIT")" + needs + "}"));
        JAGE_CHECK(write(p::join(folder, "assets/a.txt"), name));
        rows.emplace_back(j::Object{{"name", j::Value(name)}, {"path", j::Value("../" + name)}});
    }
    j::Value doc = parse(text_of(p::join(game, "project.json")));
    doc.set("dependencies", j::Value(rows));
    JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write(doc)));
    JAGE_CHECK(package({"resolve", "--project", game}) == 0);
    a::ProjectPackages declared;
    JAGE_CHECK(a::read_project_packages(game, declared, error) && declared.has_lock && declared.lock.packages.size() == 20);
    const a::PackageEngine engine = a::running_package_engine();
    constexpr int kCalls = 200;
    bool current = true;
    const std::int64_t start = p::monotonic_ns();
    for (int i = 0; i < kCalls; ++i) current = a::package_lock_current(game, declared.rows, declared.lock, engine, error) && current;
    const double ms = static_cast<double>(p::monotonic_ns() - start) / 1e6 / kCalls;
    JAGE_CHECK(current);
    jage::core::emit(jage::core::Severity::Info, "build", "package_project: the stale check of 20 path packages took " + std::to_string(ms) + " ms per call over " + std::to_string(kCalls) + " calls");
}

namespace {
std::string replaced(std::string text, std::string_view from, std::string_view to) {
    const std::size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}
// Programs restore must never start: each leaves a marker when started.
std::string stand_ins(const std::string& dir, const std::string& marker) {
    for (const char* name : {"dotnet", "cmake", "msbuild"}) {
#if defined(_WIN32)
        JAGE_CHECK(write(p::join(dir, std::string(name) + ".cmd"), "@echo " + std::string(name) + ">> \"" + marker + "\"\r\n@exit /b 1\r\n"));
#else
        JAGE_CHECK(write(p::join(dir, name), "#!/bin/sh\nset -eu\necho " + std::string(name) + " >> '" + marker + "'\nexit 1\n") && p::set_executable(p::join(dir, name)));
#endif
    }
    std::string path;
    (void)p::get_env("PATH", path);
#if defined(_WIN32)
    return dir + ";" + path;
#else
    return dir + ":" + path;
#endif
}
}  // namespace

// Feed rows: add by name, update of a row and of a transitive package, resolve and remove change the row and the lock and nothing else;
// a feed inside the repository is read where the lock names it, without being configured.
JAGE_TEST(package_project, commands_change_only_what_they_name_with_feed_rows) {
    FeedGame f("package-project-feed-rows", true);
    const std::string& g = f.game;
    JAGE_CHECK(f.publish("glyphs", "1.0.0") && f.publish("ui", "1.0.0", kNeedsGlyphs));
    auto before = files_of(g);
    JAGE_CHECK(package({"add", "ui", "--from", f.feed, "--project", g, "--dry-run"}) == 0);
    JAGE_CHECK(changed(before, files_of(g)).empty());
    JAGE_CHECK(package({"add", "ui", "--from", f.feed, "--project", g}) == 0);
    auto after = files_of(g);
    JAGE_CHECK(changed(before, after) == (std::vector<std::string>{"packages.lock.json", "project.json"}));
    JAGE_CHECK(row_range(g, "ui") == "1.0.0..2.0.0" && row_range(g, "glyphs").empty());
    JAGE_CHECK(locked(g, "ui").version == "1.0.0" && locked(g, "ui").location == "../feeds/local" && locked(g, "glyphs").version == "1.0.0");
    JAGE_CHECK(p::is_directory(a::locked_package_folder(g, locked(g, "ui"))) && p::is_directory(a::locked_package_folder(g, locked(g, "glyphs"))));
    JAGE_CHECK(package({"add", "ui", "--project", g}) == 1);

    JAGE_CHECK(f.publish("glyphs", "1.1.0") && f.publish("ui", "1.1.0", kNeedsGlyphs));
    before = files_of(g);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(g)).empty());
    JAGE_CHECK(package({"update", "glyphs", "--project", g, "--dry-run"}) == 0);
    JAGE_CHECK(changed(before, files_of(g)).empty());
    // the transitive glyphs: the lock alone, read from the feed inside the repository without --from
    JAGE_CHECK(package({"update", "glyphs", "--project", g}) == 0);
    after = files_of(g);
    JAGE_CHECK(changed(before, after) == (std::vector<std::string>{"packages.lock.json"}));
    JAGE_CHECK(locked(g, "glyphs").version == "1.1.0" && locked(g, "ui").version == "1.0.0");
    // the row ui: its range and the lock, glyphs keeps its version
    before = after;
    JAGE_CHECK(package({"update", "ui", "--project", g}) == 0);
    after = files_of(g);
    JAGE_CHECK(changed(before, after) == (std::vector<std::string>{"packages.lock.json", "project.json"}));
    JAGE_CHECK(row_range(g, "ui") == "1.1.0..2.0.0" && locked(g, "ui").version == "1.1.0" && locked(g, "glyphs").version == "1.1.0");
    // --to locks exactly its version, also one below the newest; a --to outside the row's range is refused naming the range
    JAGE_CHECK(f.publish("ui", "1.2.0", kNeedsGlyphs) && f.publish("ui", "1.3.0", kNeedsGlyphs) && f.publish("ui", "2.0.0", kNeedsGlyphs));
    JAGE_CHECK(package({"update", "ui", "--to", "1.2.0", "--project", g}) == 0);
    JAGE_CHECK(row_range(g, "ui") == "1.2.0..2.0.0" && locked(g, "ui").version == "1.2.0");
    before = files_of(g);
    const p::ProcessResult below_from = pf::cli({"package", "update", "ui", "--to", "1.1.0", "--project", g}, {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}});
    JAGE_CHECK(below_from.exit_code == 1 && pf::has(below_from.stdout_text, "inside the row's range 1.2.0..2.0.0"));
    JAGE_CHECK(changed(before, files_of(g)).empty() && locked(g, "ui").version == "1.2.0");
    // a new major crosses below
    JAGE_CHECK(package({"update", "ui", "--project", g}) == 0);
    JAGE_CHECK(row_range(g, "ui") == "2.0.0..3.0.0" && locked(g, "ui").version == "2.0.0");
    before = files_of(g);
    JAGE_CHECK(package({"update", "glyphs", "--to", "1.1.0", "--project", g}) == 1);
    JAGE_CHECK(package({"update", "ui", "--to", "9.0.0", "--project", g}) == 1);
    JAGE_CHECK(package({"update", "--to", "1.0.0", "--project", g}) == 2);
    JAGE_CHECK(changed(before, files_of(g)).empty());
    JAGE_CHECK(package({"remove", "ui", "--project", g}) == 0);
    JAGE_CHECK(row_range(g, "ui").empty() && locked(g, "ui").name.empty() && locked(g, "glyphs").name.empty());
}

// The text answer says where a feed package came from, also for a folder feed outside the repository, whose lock location is empty.
JAGE_TEST(package_project, the_text_answer_names_a_folder_feed_outside_the_repository) {
    FeedGame f("package-project-outside-feed", false);
    JAGE_CHECK(f.publish("ui", "1.0.0"));
    const std::vector<std::pair<std::string, std::string>> env{{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}};
    const p::ProcessResult added = pf::cli({"package", "add", "ui", "--from", f.feed, "--project", f.game}, env);
    JAGE_CHECK(added.exit_code == 0 && locked(f.game, "ui").location.empty());
    JAGE_CHECK(pf::has(added.stdout_text, "ui 1.0.0 feed ok prefix ui at a folder feed outside the project's repository\n"));
    const p::ProcessResult listed = pf::cli({"package", "list", "--project", f.game}, env);
    JAGE_CHECK(listed.exit_code == 0 && pf::has(listed.stdout_text, "ui 1.0.0 feed ok prefix ui at a folder feed outside the project's repository\n"));
    // --json keeps the lock's empty location
    const p::ProcessResult json = pf::cli({"package", "list", "--project", f.game, "--json"}, env);
    JAGE_CHECK(json.exit_code == 0 && pf::has(json.stdout_text, "\"location\": \"\""));
}

// A row of before without a path becomes a range row when a feed holds its version; one that none holds is refused and nothing is written.
JAGE_TEST(package_project, a_row_without_a_path_migrates_to_the_feed_that_holds_it) {
    FeedGame f("package-project-migrate", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("glyphs", "1.0.0"));
    JAGE_CHECK(write(p::join(f.store, "glyphs/1.0.0/package.json"), R"({"name":"glyphs","version":"1.0.0","licence":"MIT","assets":"assets"})") &&
               write(p::join(f.store, "glyphs/1.0.0/assets/glyphs/note.txt"), "glyphs 1.0.0"));
    JAGE_CHECK(write(p::join(f.store, "tone/2.0.0/package.json"), R"({"name":"tone","version":"2.0.0","licence":"MIT","assets":"assets"})") &&
               write(p::join(f.store, "tone/2.0.0/assets/tone/note.txt"), "tone"));
    j::Value doc = parse(text_of(p::join(g, "project.json")));
    doc.set("packages", parse(R"([{"name":"glyphs","version":"1.0.0"},{"name":"tone","version":"2.0.0"}])"));
    JAGE_CHECK(p::write_text(p::join(g, "project.json"), j::write(doc)));
    JAGE_CHECK(b::add_feed_source(f.home, b::FeedSource{"local", f.feed, {}, {}}, error));
    auto before = files_of(g);
    const p::ProcessResult refused = pf::cli({"package", "migrate", "--project", g}, {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}});
    JAGE_CHECK(refused.exit_code == 1 && pf::has(refused.stdout_text, "the row tone 2.0.0 has no path") && pf::has(refused.stdout_text, "jage export feeds add"));
    JAGE_CHECK(changed(before, files_of(g)).empty());

    doc.set("packages", parse(R"([{"name":"glyphs","version":"1.0.0"}])"));
    JAGE_CHECK(p::write_text(p::join(g, "project.json"), j::write(doc)));
    // Bug: project files that a broken-off listing did not name kept their old references beside a lock that was written
    JAGE_CHECK(write(p::join(g, "source/One.txt"), "x") && write(p::join(g, "source/Two.txt"), "x"));
    before = files_of(g);
    j::Value answer;
    std::string sentence;
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/game/source"); });
    const int cut = b::package_command_json(std::vector<std::string>{"migrate", "--project", g}, answer, sentence);
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n", sentence.c_str());
    JAGE_CHECK(cut == 1 && pf::has(sentence, "/game/source to its end") && changed(before, files_of(g)).empty());
    before = files_of(g);
    JAGE_CHECK(package({"migrate", "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(g)) == (std::vector<std::string>{"packages.lock.json", "project.json"}));
    JAGE_CHECK(row_range(g, "glyphs") == "1.0.0..2.0.0" && parse(text_of(p::join(g, "project.json"))).find("packages") == nullptr);
    JAGE_CHECK(locked(g, "glyphs").source == "feed" && locked(g, "glyphs").version == "1.0.0");
    JAGE_CHECK(p::is_directory(a::locked_package_folder(g, locked(g, "glyphs"))));
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 1 && read[0].name == "glyphs");
}

// A lock restores the same trees into another home's empty store; other bytes under a locked name are refused; a lock naming a stand-in server
// that is not configured makes no request to it and is refused naming that feed; restore starts no MSBuild, CMake or dotnet.
JAGE_TEST(package_project, a_lock_restores_the_same_trees_and_dials_no_address_of_its_own) {
    FeedGame f("package-project-restore", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("glyphs", "1.0.0") && f.publish("ui", "1.0.0", kNeedsGlyphs));
    JAGE_CHECK(b::add_feed_source(f.home, b::FeedSource{"local", f.feed, {}, {}}, error));
    JAGE_CHECK(package({"add", "ui", "--project", g}) == 0);
    const a::LockedPackage ui = locked(g, "ui"), glyphs = locked(g, "glyphs");
    JAGE_CHECK(ui.version == "1.0.0" && ui.location.empty() && glyphs.version == "1.0.0");
    const std::string first_ui = a::locked_package_folder(g, ui), first_glyphs = a::locked_package_folder(g, glyphs);
    const auto ui_tree = tree_of(first_ui), glyphs_tree = tree_of(first_glyphs);
    JAGE_CHECK(!ui_tree.empty() && !glyphs_tree.empty());
    const std::string marker = p::join(f.dir, "started.txt"), path = stand_ins(p::join(f.dir, "stand-ins"), marker);

    const std::string home2 = p::join(f.dir, "home2"), store2 = p::join(f.dir, "store2");
    JAGE_CHECK(b::add_feed_source(home2, b::FeedSource{"local", f.feed, {}, {}}, error));
    auto before = files_of(g);
    const std::int64_t started = p::monotonic_ns();
    const p::ProcessResult restored = pf::cli({"package", "restore", "--project", g, "--json"}, {{"JAGE_EXPORT_HOME", home2}, {"JAGE_PACKAGES_DIR", store2}, {"PATH", path}});
    std::printf("    restore of 2 packages into an empty store, the process included: %.1f ms\n", static_cast<double>(p::monotonic_ns() - started) / 1e6);
    JAGE_CHECK(restored.exit_code == 0 && pf::has(restored.stdout_text, "\"current\"") && pf::has(restored.stdout_text, "\"development\""));
    JAGE_CHECK(changed(before, files_of(g)).empty());
    {
        const pf::EnvVar s("JAGE_PACKAGES_DIR", store2);
        JAGE_CHECK(a::locked_package_folder(g, ui) != first_ui && tree_of(a::locked_package_folder(g, ui)) == ui_tree && tree_of(a::locked_package_folder(g, glyphs)) == glyphs_tree);
    }
    // restoring into an empty store with an unreachable --from feed still restores from the reachable feed and notes the unreachable one
    {
        std::string refused_url;
        {
            p::TcpListener gone;
            JAGE_CHECK(gone.listen("127.0.0.1", 0));
            refused_url = "http://127.0.0.1:" + std::to_string(gone.port());
        }
        const std::string token = p::join(f.dir, "restore.token"), home_unreach = p::join(f.dir, "home-unreach"), store_unreach = p::join(f.dir, "store-unreach");
        JAGE_CHECK(p::write_text(token, "fixture-token\n") && p::set_owner_only(token));
        const p::ProcessResult with_unreach = pf::cli({"package", "restore", "--project", g, "--from", f.feed, "--from", refused_url, "--token-file", token, "--json"},
                                                      {{"JAGE_EXPORT_HOME", home_unreach}, {"JAGE_PACKAGES_DIR", store_unreach}, {"PATH", path}});
        JAGE_CHECK(with_unreach.exit_code == 0 && pf::has(with_unreach.stdout_text, "the feed " + refused_url + " is not reachable: the feed service " + refused_url + " does not answer"));
    }
    const p::ProcessResult offline = pf::cli({"package", "restore", "--project", g, "--offline"}, {{"JAGE_EXPORT_HOME", home2}, {"JAGE_PACKAGES_DIR", p::join(f.dir, "store-offline")}, {"PATH", path}});
    JAGE_CHECK(offline.exit_code == 1 && pf::has(offline.stdout_text, "misses 2 packages") && pf::has(offline.stdout_text, "--offline reads no feed"));

    // a feed that holds ui 1.0.0 with other bytes
    const std::string other_feed = p::join(f.dir, "other-feed"), home3 = p::join(f.dir, "home3"), store3 = p::join(f.dir, "store3");
    JAGE_CHECK(pf::publish(other_feed, {pf::pack(p::join(f.dir, "other"), "ui", "1.0.0", kNeedsGlyphs, "other bytes")}, home3));
    JAGE_CHECK(b::add_feed_source(home3, b::FeedSource{"other", other_feed, {}, {}}, error));
    const p::ProcessResult other = pf::cli({"package", "restore", "--project", g}, {{"JAGE_EXPORT_HOME", home3}, {"JAGE_PACKAGES_DIR", store3}, {"PATH", path}});
    JAGE_CHECK(other.exit_code == 1 && pf::has(other.stdout_text, "holds ui 1.0.0 with other bytes"));
    {
        const pf::EnvVar s("JAGE_PACKAGES_DIR", store3);
        JAGE_CHECK(!p::is_directory(a::locked_package_folder(g, ui)));
    }

    // the lock names a stand-in server no configuration names
    namespace http = jage::assets::http;
    http::Server stand_in;
    JAGE_CHECK(stand_in.listen("127.0.0.1", 0, nullptr, error));
    std::atomic<int> requests{0};
    std::atomic<bool> stop{false};
    const std::string url = "http://127.0.0.1:" + std::to_string(stand_in.port());
    {
        jage::test::Thread serving([&] { stand_in.run([&](const http::Request&, http::Response& r) { ++requests; r.status = 404; }, {}, {}, [&] { return stop.load(); }); });
        j::Value doc = parse(text_of(p::join(g, "project.json")));
        for (j::Value& row : doc.find("dependencies")->as_array()) row.set("feed", j::Value(url));
        JAGE_CHECK(p::write_text(p::join(g, "project.json"), j::write(doc)));
        JAGE_CHECK(edit_lock(g, [&](a::PackageLock& lock) {
            lock.roots = a::package_roots_hash(*doc.find("dependencies"));
            for (a::LockedPackage& l : lock.packages) l.location = url;
        }));
        const std::string home4 = p::join(f.dir, "home4");
        const p::ProcessResult dialled = pf::cli({"package", "restore", "--project", g}, {{"JAGE_EXPORT_HOME", home4}, {"JAGE_PACKAGES_DIR", p::join(f.dir, "store4")}, {"PATH", path}});
        JAGE_CHECK(dialled.exit_code == 1 && pf::has(dialled.stdout_text, "the feed " + url + " is not configured: jage export feeds add"));
        stop = true;
    }
    JAGE_CHECK(requests.load() == 0);
    JAGE_CHECK(!p::exists(marker));
}

// The readers of build, play and script build refuse a stale lock by each of the four rules, naming resolve, and jage build and jage play end with that
// sentence; a current lock reads no feed; two engines of two patch versions resolve the same lock bytes.
JAGE_TEST(package_project, a_stale_lock_stops_a_build_and_a_current_one_needs_no_feed) {
    FeedGame f("package-project-stale", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("glyphs", "1.0.0") && f.publish("ui", "1.0.0", kNeedsGlyphs));
    const std::string kit = p::join(f.repo, "kit"), kit_descriptor = R"({"name":"kit","version":"1.0.0","assets":"assets","licence":"MIT"})";
    JAGE_CHECK(write(p::join(kit, "package.json"), kit_descriptor) && write(p::join(kit, "assets/kit/k.txt"), "k"));
    JAGE_CHECK(package({"add", "ui", "--from", f.feed, "--project", g}) == 0 && package({"add", "../kit", "--project", g}) == 0);
    std::vector<a::GamePackage> read;
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 3);
    const std::string lock_file = p::join(g, "packages.lock.json"), lock_text = text_of(lock_file), project_text = text_of(p::join(g, "project.json"));
    const auto stale = [&](std::string_view words) {
        std::vector<a::GamePackage> none;
        std::string why;
        const bool refused = !a::read_packages(g, none, why) && why.find(words) != std::string::npos && why.ends_with("run jage package resolve");
        if (!refused) std::printf("    expected \"%s\": %s\n", std::string(words).c_str(), why.c_str());
        return refused;
    };
    JAGE_CHECK(p::write_text(p::join(g, "project.json"), replaced(project_text, "\"2.0.0\"", "\"3.0.0\"")));
    JAGE_CHECK(stale("project.json's dependencies changed"));
    {
        // jage build and jage play themselves end with the reader's sentence, not with an asset database that did not open
        const std::string runtime = p::join(f.dir, "runtime");
        JAGE_CHECK(write(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") && write(p::join(runtime, "jage-player"), "stand-in"));
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}, {"JAGE_BATCH", "1"}};
        const p::ProcessResult built = pf::cli({"build", g, "--platform", b::host_platform(), "--out", p::join(f.dir, "out"), "--runtime", runtime}, env);
        std::string last = built.stdout_text;
        while (!last.empty() && (last.back() == '\n' || last.back() == '\r')) last.pop_back();
        last = last.substr(last.find_last_of('\n') == std::string::npos ? 0 : last.find_last_of('\n') + 1);
        if (built.exit_code != 1 || !last.ends_with("run jage package resolve")) std::printf("    jage build exits %d, last line: %s\n", built.exit_code, last.c_str());
        JAGE_CHECK(built.exit_code == 1 && pf::has(last, "project.json's dependencies changed") && last.ends_with("run jage package resolve"));
        const p::ProcessResult played = pf::cli({"play", g, "--headless", "--frames", "1"}, env);
        const std::string said = played.stdout_text + played.stderr_text;
        if (played.exit_code == 0 || pf::has(said, "asset database at") || !pf::has(said, "run jage package resolve")) std::printf("    jage play exits %d: %s\n", played.exit_code, said.substr(0, 600).c_str());
        JAGE_CHECK(played.exit_code != 0 && !pf::has(said, "asset database at") && pf::has(said, "run jage package resolve"));
    }
    JAGE_CHECK(p::write_text(p::join(g, "project.json"), project_text));
    JAGE_CHECK(write(p::join(kit, "package.json"), replaced(kit_descriptor, "1.0.0", "1.1.0")));
    JAGE_CHECK(stale("the path package kit is 1.1.0 now"));
    JAGE_CHECK(write(p::join(kit, "package.json"), kit_descriptor));
    JAGE_CHECK(edit_lock(g, [](a::PackageLock& lock) {
        for (a::LockedPackage& l : lock.packages) if (l.name == "ui") l.engine = {"900.0.0", "901.0.0"};
    }));
    JAGE_CHECK(stale("ui 1.0.0 is for engine"));
    JAGE_CHECK(p::write_text(lock_file, lock_text));
    JAGE_CHECK(edit_lock(g, [](a::PackageLock& lock) {
        for (a::LockedPackage& l : lock.packages) if (l.name == "ui") l.abi_layouts = {"00000000deadbeef"};
    }));
    JAGE_CHECK(stale("holds modules for other gameplay ABI layouts"));
    JAGE_CHECK(p::write_text(lock_file, lock_text));

    // two engines of two patch versions: one lock
    b::PackageFeedIndex index;
    bool present = false;
    JAGE_CHECK(b::read_package_feed(f.feed, {}, f.home, index, present, error) && present);
    const j::Value rows = parse(R"([{"name":"ui","range":{"from":"1.0.0","below":"2.0.0"}}])");
    const auto lock_for = [&](std::string_view version) {
        b::ResolveInput in;
        b::PackageRoot root;
        root.name = "ui";
        root.source = "range";
        root.range = {"1.0.0", "2.0.0"};
        in.roots = {root};
        in.roots_hash = a::package_roots_hash(rows);
        in.engine = {std::string(version), a::running_package_engine().layout};
        for (const b::PackageFeedEntry& e : index.packages) {
            b::PackageCandidate c;
            c.package.name = e.name; c.package.version = e.version; c.package.source = "feed"; c.package.cls = e.access; c.package.file = e.file; c.package.sha256 = e.sha256;
            c.package.tree = e.tree; c.package.prefix = e.prefix; c.package.size = static_cast<std::int64_t>(e.size); c.package.has_engine = true; c.package.engine = e.compatible;
            c.package.abi_layouts = e.abi_layouts; c.package.dependencies = e.dependencies;
            in.index.push_back(std::move(c));
        }
        a::PackageLock lock;
        std::string why;
        return b::resolve_packages(in, lock, why) && lock.packages.size() == 2 ? a::write_package_lock(lock) : "refused: " + why;
    };
    const std::string one = lock_for("0.4.1"), two = lock_for("0.4.2");
    JAGE_CHECK(!one.starts_with("refused") && one == two);

    // a current lock: no feed configured, the feed gone
    JAGE_CHECK(p::remove_directory(f.feed));
    JAGE_CHECK(a::read_packages(g, read, error) && read.size() == 3);
    const auto before = files_of(g);
    JAGE_CHECK(package({"resolve", "--project", g}) == 0 && package({"restore", "--project", g}) == 0);
    JAGE_CHECK(changed(before, files_of(g)).empty());
}

namespace {
// build.ninja of the build tree this test was built in, searched upward for a subproject build.
std::string build_ninja() {
    for (std::string at = JAGE_TEST_BINARY_ROOT;;) {
        if (std::string text; p::read_text(p::join(at, "build.ninja"), text)) {
            std::erase(text, '\r');
            return text;
        }
        const std::string up(p::parent_path(at));
        if (up.empty() || up == at) return {};
        at = up;
    }
}
}  // namespace

// No player's link line names the package manager's library; a --release build of locked packages needs the registered verifier,
// which refuses a development-signed package.
JAGE_TEST(package_project, no_player_links_the_package_manager) {
    const std::string ninja = build_ninja();
    JAGE_CHECK(!ninja.empty());
    int players = 0;
    for (std::size_t at = ninja.find("\nbuild "); at != std::string::npos; at = ninja.find("\nbuild ", at + 1)) {
        const std::size_t end = ninja.find("\n\n", at + 1);
        const std::string block = ninja.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
        const std::string output = block.substr(6, block.find_first_of(" :|\n", 6) - 6);
        std::string stem = output.substr(output.find_last_of("/\\") == std::string::npos ? 0 : output.find_last_of("/\\") + 1);
        if (stem.ends_with(".exe")) stem.resize(stem.size() - 4);
        const bool player = stem == "jage-player" || stem == "jage-player-drill";
        if (!player || block.find("_EXECUTABLE_LINKER") == std::string::npos) continue;
        ++players;
        const bool clean = block.find("jage_export_feed") == std::string::npos && block.find("package_commands") == std::string::npos;
        if (!clean) std::printf("    %s links the package manager\n", output.c_str());
        JAGE_CHECK(clean);
    }
    std::printf("    player link lines read: %d\n", players);
    JAGE_CHECK(players >= 1);

    FeedGame f("package-project-release", false);
    std::string error;
    JAGE_CHECK(b::check_release_packages(f.game, error));
    JAGE_CHECK(f.publish("glyphs", "1.0.0"));
    JAGE_CHECK(package({"add", "glyphs", "--from", f.feed, "--project", f.game}) == 0);
    JAGE_CHECK(!b::check_release_packages(f.game, error) && pf::has(error, "is signed with the development key of the class public"));
    // build_project runs the check for --release and for any build that signs with a release key
    const std::string runtime = p::join(f.dir, "runtime");
    JAGE_CHECK(write(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") && write(p::join(runtime, "jage-player"), "stand-in"));
    for (const bool flag : {true, false}) {
        b::BuildOptions o;
        o.project = f.game;
        o.platform = b::host_platform();
        o.out = p::join(f.dir, flag ? "out-flag" : "out-key");
        o.runtime = runtime;
        o.signing_key = std::string(64, '7');
        o.release = flag;
        b::BuildResult built;
        std::string why;
        const bool refused = !b::build_project(o, built, why) && pf::has(why, "is signed with the development key of the class public");
        if (!refused) std::printf("    build_project with %s: %s\n", flag ? "--release" : "a release key alone", why.c_str());
        JAGE_CHECK(refused);
    }
    const b::PackageVerifier registered = b::package_verifier();
    JAGE_CHECK(registered != nullptr);
    b::set_package_verifier(nullptr);
    JAGE_CHECK(!b::check_release_packages(f.game, error) && pf::has(error, "no package verifier"));
    b::set_package_verifier(registered);
}

// One run installs a vendor class's package with its --key-file and a public package with the engine's key; an archive of another
// class than the lock records is refused.
JAGE_TEST(package_project, one_restore_installs_packages_of_two_classes_each_with_its_own_key) {
    FeedGame f("package-project-classes", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("ui", "1.0.0"));
    const std::string seed(64, '7'), vendor_feed = p::join(f.dir, "acme-feed"), key_file = p::join(f.dir, "acme.json");
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key) && p::write_text(key_file, b::write_export_key_file(b::ExportKey{"nda:acme", key.public_hex(), false})));
    {
        const pf::EnvVar signing("JAGE_PACKAGE_SIGNING_KEY", seed);
        const std::vector<std::string> archives{pf::pack(p::join(f.dir, "acme"), "kit", "1.0.0", "[]", {}, "nda:acme", seed)};
        b::PublishResult published;
        const bool ok = b::publish_packages(vendor_feed, archives, key_file, f.home, published, error);
        if (!ok) std::printf("    publish nda:acme: %s\n", error.c_str());
        JAGE_CHECK(ok);
    }
    JAGE_CHECK(package({"add", "ui", "--from", f.feed, "--project", g}) == 0);
    JAGE_CHECK(package({"add", "kit", "--from", vendor_feed, "--key-file", key_file, "--project", g}) == 0);
    JAGE_CHECK(locked(g, "kit").cls == "nda:acme" && locked(g, "ui").cls == "public");
    const std::vector<std::pair<std::string, std::string>> fresh = {{"JAGE_EXPORT_HOME", p::join(f.dir, "home2")}, {"JAGE_PACKAGES_DIR", p::join(f.dir, "store2")}};
    const p::ProcessResult restored = pf::cli({"package", "restore", "--project", g, "--from", f.feed, "--from", vendor_feed, "--key-file", key_file, "--json"}, fresh);
    if (restored.exit_code != 0) std::printf("    restore: %s\n", restored.stdout_text.c_str());
    JAGE_CHECK(restored.exit_code == 0 && pf::has(restored.stdout_text, "\"vendor\"") && pf::has(restored.stdout_text, "\"development\""));

    // the lock records ui as a licensed package: the public archive under that name is refused, nothing is installed
    JAGE_CHECK(edit_lock(g, [](a::PackageLock& lock) {
        for (a::LockedPackage& l : lock.packages) if (l.name == "ui") l.cls = "licensed";
    }));
    const p::ProcessResult other = pf::cli({"package", "restore", "--project", g, "--from", f.feed, "--from", vendor_feed, "--key-file", key_file},
                                           {{"JAGE_EXPORT_HOME", p::join(f.dir, "home3")}, {"JAGE_PACKAGES_DIR", p::join(f.dir, "store3")}});
    JAGE_CHECK(other.exit_code == 1 && pf::has(other.stdout_text, "is a package of the class public, and the lock and the feed's index record ui 1.0.0 as one of licensed"));
}

// list names the key that signed each feed package's store entry; unverified where it does not verify or is another's; unsigned for a folder or a link.
JAGE_TEST(package_project, list_names_the_signing_of_each_store_entry) {
    FeedGame f("package-project-list-signing", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("ui", "1.0.0"));
    const std::string seed(64, '7'), vendor_feed = p::join(f.dir, "acme-feed"), key_file = p::join(f.dir, "acme.json");
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key) && p::write_text(key_file, b::write_export_key_file(b::ExportKey{"nda:acme", key.public_hex(), false})));
    {
        const pf::EnvVar signing("JAGE_PACKAGE_SIGNING_KEY", seed);
        const std::vector<std::string> archives{pf::pack(p::join(f.dir, "acme"), "kit", "1.0.0", "[]", {}, "nda:acme", seed)};
        b::PublishResult published;
        JAGE_CHECK(b::publish_packages(vendor_feed, archives, key_file, f.home, published, error));
    }
    JAGE_CHECK(write(p::join(f.dir, "tools/package.json"), R"({"name":"tools","version":"1.0.0","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(f.dir, "tools/assets/note.txt"), "tools"));
    j::Value added;
    std::string sentence;
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "ui", "--from", f.feed, "--project", g}, added, sentence) == 0);
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "kit", "--from", vendor_feed, "--key-file", key_file, "--project", g}, added, sentence) == 0);
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"add", "../../tools", "--project", g}, added, sentence) == 0);
    const auto signing_of = [&](std::string_view name) {
        j::Value out;
        std::string sentence;
        if (b::package_command_json(std::vector<std::string>{"list", "--project", g}, out, sentence) != 0 || out.find("packages") == nullptr) return std::string("no answer: ") + sentence;
        for (const j::Value& entry : out.find("packages")->as_array())
            if (entry.find("name")->as_string() == name) return entry.find("signing")->as_string();
        return std::string("not listed");
    };
    JAGE_CHECK(signing_of("ui") == "development");
    JAGE_CHECK(signing_of("kit") == "vendor");
    JAGE_CHECK(signing_of("tools") == "unsigned");
    // a home without the vendor's key: kit's manifest does not verify there
    {
        const pf::EnvVar other_home("JAGE_EXPORT_HOME", p::join(f.dir, "home-without-keys"));
        JAGE_CHECK(signing_of("kit") == "unverified");
        JAGE_CHECK(signing_of("ui") == "development");
    }
    // a linked package runs the linked folder's code, which nothing signed
    JAGE_CHECK(write(p::join(f.dir, "ui-dev/package.json"), R"({"name":"ui","version":"1.1.0-dev","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(write(p::join(f.dir, "ui-dev/assets/note.txt"), "ui in development"));
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"link", "ui", p::join(f.dir, "ui-dev"), "--project", g}, added, sentence) == 0);
    JAGE_CHECK(signing_of("ui") == "unsigned");
    JAGE_CHECK(b::package_command_json(std::vector<std::string>{"unlink", "ui", "--project", g}, added, sentence) == 0);
    JAGE_CHECK(signing_of("ui") == "development");
    // ui's entry as a link to its own entry moved aside, as install refuses it; then holding kit's validly signed entry, another package's
    const std::string ui_entry = a::locked_package_folder(g, locked(g, "ui")), kit_entry = a::locked_package_folder(g, locked(g, "kit")), aside = ui_entry + ".aside";
    JAGE_CHECK(p::rename(ui_entry, aside) && p::create_symlink(aside, ui_entry));
    JAGE_CHECK(signing_of("ui") == "unverified");
    JAGE_CHECK(p::remove_directory(ui_entry) && p::rename(aside, ui_entry) && signing_of("ui") == "development");
    JAGE_CHECK(p::remove_directory(ui_entry) && p::rename(kit_entry, ui_entry));
    JAGE_CHECK(signing_of("ui") == "unverified");
    // a store entry that is not there
    JAGE_CHECK(p::remove_directory(f.store));
    JAGE_CHECK(signing_of("ui") == "unverified");
}

// What a command reads: a row's feed outside the repository that is not configured is refused, through .. and as an absolute folder;
// an older package index of a configured folder is refused when a command meets it; --offline installs from the store and from <home>/downloads and reads no feed, even one that would refuse.
JAGE_TEST(package_project, the_feeds_a_command_reads_are_checked) {
    FeedGame f("package-project-reads", false);
    const std::string& g = f.game;
    std::string error;
    JAGE_CHECK(f.publish("glyphs", "1.0.0"));
    JAGE_CHECK(b::add_feed_source(f.home, b::FeedSource{"local", f.feed, {}, {}}, error));
    JAGE_CHECK(package({"add", "glyphs", "--project", g}) == 0);
    const std::string project_text = text_of(p::join(g, "project.json"));
    const std::string elsewhere = p::join(f.dir, "elsewhere");
    JAGE_CHECK(p::create_directories(elsewhere));
    for (const std::string& pin : {std::string("../../elsewhere"), elsewhere}) {
        j::Value doc = parse(project_text);
        for (j::Value& row : doc.find("dependencies")->as_array()) row.set("feed", j::Value(pin));
        JAGE_CHECK(p::write_text(p::join(g, "project.json"), j::write(doc)));
        const p::ProcessResult pinned = pf::cli({"package", "update", "glyphs", "--project", g}, {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}});
        if (pinned.exit_code != 1 || !pf::has(pinned.stdout_text, "is not configured")) std::printf("    pin %s: %s\n", pin.c_str(), pinned.stdout_text.c_str());
        JAGE_CHECK(pinned.exit_code == 1 && pf::has(pinned.stdout_text, "is not configured: jage export feeds add"));
    }
    JAGE_CHECK(p::write_text(p::join(g, "project.json"), project_text));

    // generation 1 kept aside; update reads generation 2; generation 1 served again is a downgrade
    const std::string index_one = text_of(p::join(f.feed, "packages.json")), signature_one = text_of(p::join(f.feed, "packages.sig"));
    JAGE_CHECK(f.publish("glyphs", "1.1.0"));
    JAGE_CHECK(package({"update", "glyphs", "--project", g}) == 0 && locked(g, "glyphs").version == "1.1.0");
    const std::string index_two = text_of(p::join(f.feed, "packages.json")), signature_two = text_of(p::join(f.feed, "packages.sig"));
    JAGE_CHECK(p::write_text(p::join(f.feed, "packages.json"), index_one) && p::write_text(p::join(f.feed, "packages.sig"), signature_one));
    const p::ProcessResult older = pf::cli({"package", "update", "glyphs", "--project", g, "--dry-run"}, {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", f.store}});
    JAGE_CHECK(older.exit_code == 1 && pf::has(older.stdout_text, "at generation 1, and this user has read generation 2"));

    // --offline: the store is full and the feed's index does not verify, so only a read of it would refuse
    JAGE_CHECK(p::write_text(p::join(f.feed, "packages.json"), index_two + " "));
    JAGE_CHECK(package({"update", "glyphs", "--project", g, "--dry-run"}) == 1);
    JAGE_CHECK(package({"restore", "--project", g, "--offline"}) == 0);
    // an empty store and the archive in <home>/downloads
    const a::LockedPackage glyphs = locked(g, "glyphs");
    std::vector<std::uint8_t> archive;
    JAGE_CHECK(p::read_file(p::join(f.feed, glyphs.file), archive) && p::create_directories(p::join(f.home, "downloads")) &&
               p::write_file(p::join(f.home, "downloads/" + glyphs.file), archive));
    const std::string empty_store = p::join(f.dir, "store-empty");
    const p::ProcessResult downloaded = pf::cli({"package", "restore", "--project", g, "--offline", "--json"}, {{"JAGE_EXPORT_HOME", f.home}, {"JAGE_PACKAGES_DIR", empty_store}});
    JAGE_CHECK(downloaded.exit_code == 0 && pf::has(downloaded.stdout_text, "\"development\""));
    const pf::EnvVar s("JAGE_PACKAGES_DIR", empty_store);
    JAGE_CHECK(p::is_directory(a::locked_package_folder(g, glyphs)));
}

namespace {
// The items of the props file's item group whose condition holds `key`.
std::string props_group(const std::string& props, std::string_view key) {
    for (std::size_t at = props.find("<ItemGroup Condition="); at != std::string::npos; at = props.find("<ItemGroup Condition=", at + 1)) {
        const std::size_t open_end = props.find('>', at), end = props.find("</ItemGroup>", at);
        if (props.substr(at, open_end - at).find(key) != std::string::npos) return props.substr(open_end, end - open_end);
    }
    return {};
}
// A package folder packed for the public class and published to the game's feed.
bool publish_folder(FeedGame& g, const std::string& folder, const std::string& archive) {
    b::PackagePackOptions o;
    o.folder = folder;
    o.out = p::join(g.dir, archive + std::string(b::kArchiveNames.package_ending));
    o.signing_key = pf::development_seed("public");
    b::PackagePackResult r;
    std::string error;
    if (!b::pack_package(o, r, error)) { std::printf("    pack %s: %s\n", folder.c_str(), error.c_str()); return false; }
    return pf::publish(g.feed, {o.out}, g.home);
}
// `jage package add` of a folder beside the game: its exit code, and its sentence where it printed one.
bool adds(const std::string& game, const std::string& path, int exit_code, std::string_view words = {}) {
    const p::ProcessResult r = pf::cli({"package", "add", path, "--project", game}, {});
    if (r.exit_code != exit_code) { std::printf("    add %s: exit %d\n%s%s\n", path.c_str(), r.exit_code, r.stdout_text.c_str(), r.stderr_text.c_str()); return false; }
    return words.empty() || pf::has(r.stdout_text + r.stderr_text, words);
}
}  // namespace

// A package project reached only through a package of assets alone is referenced by the game's project and by the package project above
// it; the game's tests project gets every assembly of the closure (manual 45, "C# of a package").
JAGE_TEST(package_project, a_project_behind_a_package_of_assets_alone_is_referenced) {
    FeedGame g("package-project-behind-assets", false);
    const std::string kit = p::join(g.dir, "src/kit"), app = p::join(g.dir, "app");
    JAGE_CHECK(write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","project":"source/Kit.csproj","assemblies":["lib/KitTools.dll"],)"
                                                   R"("engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})"));
    JAGE_CHECK(write(p::join(kit, "source/Kit.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />") && write(p::join(kit, "lib/KitTools.dll"), "il"));
    JAGE_CHECK(publish_folder(g, kit, "kit-1.0.0"));
    JAGE_CHECK(g.publish("content", "1.0.0", R"([{"name":"kit","range":{"from":"1.0.0","below":"2.0.0"}}])"));
    JAGE_CHECK(write(p::join(app, "package.json"), R"({"name":"app","version":"1.0.0","licence":"MIT","project":"source/App.csproj",)"
                                                   R"("dependencies":[{"name":"content","range":{"from":"1.0.0","below":"2.0.0"}}]})"));
    JAGE_CHECK(write(p::join(app, "source/App.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />"));
    JAGE_CHECK(package({"add", "../../app", "--from", g.feed, "--project", g.game}) == 0);
    const std::string props = text_of(p::join(g.game, "cache/code/Jage.Packages.props"));
    const std::string kit_project = "<ProjectReference Include=\"$(JagePackageStore)/kit/1.0.0+";
    const std::string game_group = props_group(props, "'$(_JagePackagesGame)' == 'true'\"");
    JAGE_CHECK(pf::has(game_group, kit_project) && pf::has(game_group, "app/source/App.csproj\" />"));
    JAGE_CHECK(pf::has(props_group(props, "$(_JagePackagesTests)"), "<Reference Include=\"KitTools\"><HintPath>$(JagePackageStore)/kit/1.0.0+"));
    const std::size_t app_path = props.find("/app/source/App.csproj'))</");
    const std::size_t open = app_path == std::string::npos ? app_path : props.rfind("<_JagePackage", app_path);
    JAGE_CHECK(open != std::string::npos);
    if (open == std::string::npos) return;
    const std::string app_group = props_group(props, "$(" + props.substr(open + 1, props.find('>', open) - open - 1) + ")");
    JAGE_CHECK(pf::has(app_group, kit_project) && pf::has(app_group, "<Reference Include=\"KitTools\">"));
}

// What MSBuild reads as more than a character is refused in every path the props file would name; a package of assets alone may hold it.
JAGE_TEST(package_project, a_path_msbuild_reads_otherwise_is_refused_by_name) {
    const jage::test::TempDir temp("package-project-special", false);
    const std::string game = p::join(temp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    for (const char c : std::string_view(";%$@'")) {
        const std::string folder = std::string("kit") + c + "x";
        JAGE_CHECK(write(p::join(temp.path(), folder + "/package.json"), R"({"name":"odd","version":"1.0.0","licence":"MIT","project":"source/Odd.csproj"})"));
        JAGE_CHECK(write(p::join(temp.path(), folder + "/source/Odd.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />"));
        JAGE_CHECK(adds(game, "../" + folder, 1, "../" + folder + "/source/Odd.csproj holds " + std::string(1, c) + ", which MSBuild reads as a special character"));
    }
    JAGE_CHECK(write(p::join(temp.path(), "art;x/package.json"), R"({"name":"art","version":"1.0.0","licence":"MIT","assets":"assets"})"));
    JAGE_CHECK(write(p::join(temp.path(), "art;x/assets/a.txt"), "a"));
    JAGE_CHECK(adds(game, "../art;x", 0));
}

// The names C# of a closure puts into one output folder clash nowhere: assemblies of two packages, an assembly and a project's output, the
// engine's assemblies, two project files of one name; pack refuses the same in one package, and an assembly may end in .DLL.
JAGE_TEST(package_project, names_a_closure_puts_into_one_output_folder_are_refused) {
    const jage::test::TempDir temp("package-project-code-names", false);
    const std::string dir = temp.path(), game = p::join(dir, "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error) && write(p::join(game, "source/Game.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />"));
    const auto folder = [&](const std::string& name, std::string_view keys, std::initializer_list<std::string_view> files) {
        const std::string f = p::join(dir, name);
        JAGE_CHECK(write(p::join(f, "package.json"), R"({"name":")" + name + R"(","version":"1.0.0","licence":"MIT",)" + std::string(keys) + "}"));
        for (const std::string_view file : files) JAGE_CHECK(write(p::join(f, std::string(file)), file.ends_with(".csproj") ? "<Project Sdk=\"Microsoft.NET.Sdk\" />" : "il"));
        return f;
    };
    (void)folder("base", R"("project":"source/Base.csproj","assemblies":["lib/Shared.dll"],"tests":"tests/Tests.csproj")", {"source/Base.csproj", "lib/Shared.dll", "tests/Tests.csproj"});
    JAGE_CHECK(adds(game, "../base", 0));
    (void)folder("twin", R"("assemblies":["lib/shared.dll"])", {"lib/shared.dll"});
    JAGE_CHECK(adds(game, "../twin", 1, "packages base and twin both bring the assembly shared.dll"));
    (void)folder("built", R"("project":"source/Shared.csproj")", {"source/Shared.csproj"});
    JAGE_CHECK(adds(game, "../built", 1, "package base and package built's project both bring the assembly Shared.dll"));
    (void)folder("engine", R"("assemblies":["lib/Jage.Runtime.dll"])", {"lib/Jage.Runtime.dll"});
    JAGE_CHECK(adds(game, "../engine", 1, "package engine brings the assembly Jage.Runtime.dll, which is the engine's"));
    (void)folder("probe", R"("assets":"assets","tests":"checks/Tests.csproj")", {"assets/a.txt", "checks/Tests.csproj"});
    JAGE_CHECK(adds(game, "../probe", 1, "package base's tests project and package probe's tests project both have a project file named Tests.csproj"));
    (void)folder("named", R"("project":"source/Game.csproj")", {"source/Game.csproj"});
    JAGE_CHECK(adds(game, "../named", 1, "the game's project and package named's project both have a project file named Game.csproj"));
    (void)folder("upper", R"("assemblies":["lib/Upper.DLL"])", {"lib/Upper.DLL"});
    JAGE_CHECK(adds(game, "../upper", 0) && pf::has(text_of(p::join(game, "cache/code/Jage.Packages.props")), "<Reference Include=\"Upper\"><HintPath>"));

    const auto packs = [&](const std::string& f, std::string_view words) {
        b::PackagePackOptions o;
        o.folder = f;
        o.out = f + std::string(b::kArchiveNames.package_ending);
        o.signing_key = pf::development_seed("public");
        b::PackagePackResult r;
        std::string why;
        return !b::pack_package(o, r, why) && pf::has(why, words);
    };
    const std::string engine_range = R"("engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}},)";
    JAGE_CHECK(packs(folder("folded", engine_range + R"("assemblies":["a/Kit.dll","b/kit.dll"])", {"a/Kit.dll", "b/kit.dll"}), "package folded: assemblies names two files called kit.dll"));
    JAGE_CHECK(packs(folder("beside", engine_range + R"("project":"source/Kit.csproj","assemblies":["lib/Kit.dll"])", {"source/Kit.csproj", "lib/Kit.dll"}),
                     "package beside's project and package beside both bring the assembly Kit.dll"));
    JAGE_CHECK(packs(folder("runtime", engine_range + R"("assemblies":["lib/Jage.Testing.dll"])", {"lib/Jage.Testing.dll"}), "which is the engine's"));
}
