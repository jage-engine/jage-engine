// The parts of an engine (manual 01, "Engine parts"): a feed's core, parts and full package, a part fetched once, damaged, cut off, refused and shared between engines.
// The engines are stand-ins the test writes; keys and tokens are made by the test.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/build/archive_names.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/engine_app.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/command.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/text_layout.hpp"

#include "package_fixture.hpp"
#include "package_internal.hpp"

extern int (*ways_back)();

namespace b = jage::build;
namespace p = jage::platform;

namespace {
// The engine names resolved paths, and the temp root may be a link (/tmp on macOS).
class RealTempDir {
public:
    explicit RealTempDir(std::string_view tag) : dir_(tag, false), root_(p::resolved_path(p::parent_path(dir_.path()))) {
        root_ = root_.empty() ? dir_.path() : p::join(root_, p::file_name(dir_.path()));
    }
    [[nodiscard]] const std::string& path() const { return root_; }
    [[nodiscard]] std::string child(std::string_view relative) const { return p::join(root_, relative); }

private:
    jage::test::TempDir dir_;
    std::string root_;
};


using Names = std::vector<std::string>;

#if defined(_WIN32)
const std::string kExe = ".exe";
#else
const std::string kExe;
#endif
const std::string kSystem(jage::core::build_platform());
constexpr std::string_view kFirst = "a1b2c3d4e5f6", kSecond = "0f9e8d7c6b5a";
constexpr std::size_t kSdkBytes = 6u << 20;

bool has(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }
std::string dev_seed() { return jage::core::sha256("JAGE development export package key of the public class; published in the engine source").hex(); }

bool step(bool ok, const std::string& error) {
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    return ok;
}

// bytes no deflate shortens, the same for one seed
std::string noise(std::size_t size, std::uint32_t seed) {
    std::string s(size, '\0');
    for (char& c : s) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        c = static_cast<char>(seed >> 11);
    }
    return s;
}

// what cmake --install writes, in small: one file or more of the core and of each part; its jage is the stand-in engine
std::string make_engine(const std::string& dir, std::string_view commit, const std::string& system = kSystem) {
    const std::string os = system.substr(0, system.find('-'));
    std::vector<std::uint8_t> program, launcher;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_ENGINE, program) && p::read_file(JAGE_LAUNCHER, launcher) && p::create_directories(p::join(dir, "bin")));
    for (const auto& [name, bytes] : {std::pair{"bin/jage", &program}, std::pair{"bin/jage-launcher", &launcher}})
        JAGE_CHECK(p::write_file(p::join(dir, name + kExe), *bytes) && p::set_executable(p::join(dir, name + kExe)));
    const std::pair<std::string, std::string> files[] = {
        {std::string(b::kEngineIdentity), R"({"format": "jage-engine", "version": ")" + b::engine_version_name() + R"(", "commit": ")" + std::string(commit) + R"(", "platform": ")" + os + R"(", "system": ")" +
                                              system + R"(", "profile": "editor"})" + "\n"},
        {"share/jage/standin.cfg", "commit=" + std::string(commit) + "\n"},
        {"share/jage/nuget/microsoft.net.illink.tasks.10.0.12.nupkg", "illink"},
        {"share/jage/nuget/runtime.linux-x64.microsoft.dotnet.ilcompiler.10.0.12.nupkg", "ilcompiler"},
        {"share/jage/character/human.charbase", "character base"},
        {"share/jage/dxc/libdxcompiler.so", "shader compiler for windows games"},
        {"share/jage/lld/lld", "linker for linux games"},
        {"share/jage/fonts/NotoSans-Regular.ttf", "latin"},
        {"share/jage/fonts/NotoSansJP-Regular.otf", "japanese"},
        {"player/runtime/runtime.json", R"({"platform": ")" + os + R"(", "graphics": "metal"})" + "\n"},
        {"player/runtimes/crate/runtime.json", R"({"platform": "crate"})" "\n"},
        {"dotnet/dotnet" + kExe, noise(kSdkBytes, 7)},
        {"dotnet/sdk/10.0.401/.version", "10.0.401\n"},
    };
    for (const auto& [name, text] : files) {
        const std::string path = p::join(dir, name);
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, text));
    }
    JAGE_CHECK(p::set_executable(p::join(dir, "dotnet/dotnet" + kExe)));
    return dir;
}

bool pack(const std::string& root, const std::string& feed, std::vector<b::EngineArchive>& archives, const std::string& symbols = {}, std::uint32_t keep = 0) {
    b::EnginePackOptions o;
    o.root = root;
    o.feed = feed;
    o.symbols = symbols;
    o.keep = keep;
    o.signing_key = dev_seed();
    b::ExportPackResult r;
    std::string error;
    archives.clear();
    return step(b::pack_engine(o, r, error, &archives), error);
}

const b::EngineArchive& archive_of(const std::vector<b::EngineArchive>& archives, std::string_view part) {
    const auto it = std::find_if(archives.begin(), archives.end(), [&](const b::EngineArchive& a) { return a.part == part; });
    JAGE_CHECK(it != archives.end());
    return it != archives.end() ? *it : archives.front();
}

bool install(const std::string& from, const std::string& home, b::InstalledEngine& x, const Names& components = {}, bool full = false, std::string_view commit = {}) {
    b::EngineInstallOptions o;
    o.from = from;
    o.home = home;
    o.components = components;
    o.full = full;
    o.commit = commit;
    std::string error;
    return step(b::install_engine(o, x, error), error);
}

bool fetch(const std::string& home, std::string_view part, b::EnginePartResult& r, std::string& error, const std::string& archive = {}, std::string_view commit = {}) {
    b::EnginePartOptions o;
    o.home = home;
    o.part = part;
    o.archive = archive;
    o.commit = commit;
    return b::install_engine_part(o, r, error);
}

Names part_names(const b::InstalledEngine& x, bool installed) {
    Names out;
    for (const b::EnginePart& e : b::engine_parts(x)) if (e.installed == installed) out.push_back(e.name);
    return out;
}

bool verified(const std::string& home, std::string_view commit) {
    b::InstalledEngine x;
    Names mismatches;
    std::string error;
    const bool ok = b::verify_engine(home, commit, x, mismatches, error);
    for (const std::string& m : mismatches) std::printf("    %s\n", m.c_str());
    return ok && mismatches.empty();
}

const Names kParts{"aot", "character", "dotnet", "dxil", "fonts-cjk", "lld", "player"};

// the installed stand-in `engine` run with the package home and the parts mode a test gives it
std::string run_engine(const std::string& folder, const std::string& home, const Names& args, const std::string& mode = {}, const std::string& call_folder = {}) {
    const std::vector<std::string_view> views(args.begin(), args.end());
    std::vector<std::pair<std::string, std::string>> environment = {{"JAGE_EXPORT_HOME", home}, {std::string(b::kEnginePartsVariable), mode}};
    if (!call_folder.empty()) environment.emplace_back(std::string(p::kConfineVariable), p::confinement_value({{call_folder}, {}, false, {}}));  // as a child of an MCP call
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::join(folder, "bin/jage" + kExe), views, r, {}, environment));
    return r.stdout_text;
}

// what jage engine verify, doctor's rows and the C# toolchain say of this program's own engine
int say_ways_back() {
    const std::string_view verify[] = {"verify"};
    const int code = jage::core::run_command(*jage::core::find_command("engine"), verify);
    std::printf("exit %d\n", code);
    std::vector<jage::core::Finding> found;
    for (const jage::core::DoctorCheck& c : jage::core::doctor_checks())
        if (c.id == "install" || c.id == "dotnet") c.check(jage::build::doctor_scope({}, {}, true), found);
    for (const jage::core::Finding& f : found)
        if (f.id == "install.engine" || f.id == "dotnet.sdk") std::printf("%s: %s\n", f.id.c_str(), f.fix.c_str());
    jage::core::set_engine_part_provider({&jage::build::running_engine_lacks, &jage::build::fetch_part_for_command, &jage::build::part_repair});
    jage::scripting::Toolchain t;
    std::string error;
    std::printf("toolchain=%d %s\n", jage::scripting::need_toolchain(t, error) ? 1 : 0, error.c_str());
    return 0;
}
[[maybe_unused]] const bool ways_back_set = (ways_back = &say_ways_back, true);

// a feed service with one account over the loopback, serving a public feed folder
struct Service {
    std::string dir, token;
    b::FeedService service;
    std::atomic<bool> stop{false};
    std::unique_ptr<jage::test::Thread> thread;
    bool ok = false;

    Service(const std::string& where, const std::string& feed) : dir(where) {
        const std::string state = p::join(dir, "state");
        const std::int64_t now = p::wall_ns() / 1000000000;
        std::int64_t expires = 0;
        std::string error;
        b::FeedServiceConfig c;
        c.state = state;
        c.feeds = {{"public", feed}};
        c.workers = 2;
        ok = step(b::change_feed_account(state, b::FeedAccountChange::Add, "guest", {}, "operator", now, error) &&
                      b::change_feed_account(state, b::FeedAccountChange::Grant, "guest", "public", "operator", now, error) &&
                      b::issue_feed_token(state, "guest", 1, "operator", now, token, expires, error) && service.start(c, "127.0.0.1", 0, error),
                  error);
        if (ok) thread = std::make_unique<jage::test::Thread>([this] { service.serve(stop); });
    }
    ~Service() {
        stop = true;
        if (thread) thread->join();
    }
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;
    std::string token_file(const std::string& name, const std::string& text) const {
        const std::string file = p::join(dir, name);
        const std::vector<std::uint8_t> bytes(text.begin(), text.end());
        (void)p::remove_file(file);
        JAGE_CHECK(p::create_private(file, bytes));
        return file;
    }
};

// a relay in front of a service that ends the first `cuts` answers above 1 MB after 1 MB of them, and keeps each request's head
struct CuttingRelay {
    p::TcpListener listener;
    std::uint16_t to = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> cuts{0};
    std::vector<std::string> heads;  // read after the relay ended
    std::unique_ptr<jage::test::Thread> thread;

    CuttingRelay(std::uint16_t service, int first_cuts) : to(service), cuts(first_cuts) {
        JAGE_CHECK(listener.listen("127.0.0.1", 0));
        thread = std::make_unique<jage::test::Thread>([this] {
            while (!stop.load()) {
                p::TcpStream client;
                if (listener.accept(client, 50)) relay(client);
            }
        });
    }
    ~CuttingRelay() { end(); }
    CuttingRelay(const CuttingRelay&) = delete;
    CuttingRelay& operator=(const CuttingRelay&) = delete;
    void end() {
        stop = true;
        if (thread) thread->join();
        thread.reset();
    }
    void relay(p::TcpStream& client) {
        client.set_timeout(5000);
        std::string head;
        std::uint8_t buf[4096];
        while (head.find("\r\n\r\n") == std::string::npos) {
            const std::ptrdiff_t n = client.recv_some(buf);
            if (n <= 0) return;
            head.append(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
        }
        heads.push_back(head);
        // one request per connection, so the answer ends with it
        p::TcpStream server;
        if (!server.connect("127.0.0.1", to, 5000)) return;
        server.set_timeout(5000);
        head.insert(head.find("\r\n") + 2, "Connection: close\r\n");
        if (!server.send_all(head)) return;
        std::size_t sent = 0;
        for (std::ptrdiff_t n = 0; (n = server.recv_some(buf)) > 0; sent += static_cast<std::size_t>(n)) {
            if (sent >= (1u << 20) && cuts.fetch_sub(1) > 0) return;
            if (!client.send_all(std::string_view(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n)))) return;
        }
    }
};

struct Reports final : b::ProgressSink {
    std::vector<std::uint64_t> done;
    std::uint64_t total = 0, stop_above = 0;  // 0: never
    bool report(std::string_view what, std::uint64_t d, std::uint64_t t) override {
        if (!what.starts_with("download")) return true;
        done.push_back(d);
        total = t;
        return stop_above == 0 || d < stop_above;
    }
};

}  // namespace

JAGE_TEST(engine_parts, a_feed_holds_the_core_each_part_and_the_full_package_and_an_engine_from_before_the_parts_sees_the_full_one_alone) {
    const RealTempDir tmp("engine-parts-feed");
    const std::string feed = tmp.child("feed"), first = make_engine(tmp.child("first"), kFirst);
    JAGE_CHECK(p::create_directories(tmp.child("debug")) && p::write_text(tmp.child("debug/jage-player.pdb"), "debug data"));
    std::vector<b::EngineArchive> one, two;
    if (!pack(first, feed, one, tmp.child("debug"))) return;
    std::vector<b::FeedEntry> entries;
    std::string error;
    if (!step(b::read_feed(feed, entries, error), error)) return;
    Names listed, plain;
    for (const b::FeedEntry& e : entries) {
        JAGE_CHECK(e.kind == "engine" && p::exists(p::join(feed, e.file)));
        listed.push_back(e.platform);
        if (e.platform == kSystem) plain.push_back(e.file);
    }
    std::sort(listed.begin(), listed.end());
    Names expected{kSystem, kSystem + "-core"};
    for (const std::string& part : kParts) expected.push_back(kSystem + "-" + part);
    std::sort(expected.begin(), expected.end());
    JAGE_CHECK(listed == expected);
    // what an engine or a game's CI from before the parts picks: kind engine of its own system, the full package under the name it always had
    const std::string version = b::engine_version_name() + "+" + std::string(kFirst) + ".jageexport";
    JAGE_CHECK((plain == Names{"engine-" + kSystem + "-" + version}));
    // the debug files lie beside the packages and no index names them
    const std::string symbols = p::join(feed, "engine-symbols-" + kSystem + "-" + version);
    JAGE_CHECK(p::exists(symbols) && archive_of(one, "symbols").file == p::file_name(symbols));
    // the full package holds every file, the core only its own
    b::ZipTree full, core;
    JAGE_CHECK(full.open(p::join(feed, plain[0]), "", error) && core.open(p::join(feed, archive_of(one, "core").file), "", error));
    p::FileInfo info;
    for (const char* file : {"engine/dotnet/sdk/10.0.401/.version", "engine/player/runtimes/crate/runtime.json", "engine/share/jage/fonts/NotoSansJP-Regular.otf"}) JAGE_CHECK(full.stat(file, info) && !core.stat(file, info));
    for (const char* file : {"engine/share/jage/nuget/microsoft.net.illink.tasks.10.0.12.nupkg", "engine/share/jage/fonts/NotoSans-Regular.ttf"}) JAGE_CHECK(full.stat(file, info) && core.stat(file, info));

    // the next night: a part whose content is the same is the same file, listed for both engines
    if (!pack(make_engine(tmp.child("second"), kSecond), feed, two)) return;
    for (const std::string& part : kParts) JAGE_CHECK(archive_of(one, part).file == archive_of(two, part).file);
    JAGE_CHECK(archive_of(one, "core").file != archive_of(two, "core").file);
    // with only the newest engine kept the shared parts stay, the older core, full package and debug files go
    if (!pack(tmp.child("second"), feed, two, {}, 1) || !step(b::read_feed(feed, entries, error), error)) return;
    const bool released = b::engine_version_name().find('-') == std::string::npos;  // a feed keeps every release, and an engine built on a release tag packs one
    JAGE_CHECK(entries.size() == (kParts.size() + 2) * (released ? 2 : 1) && std::all_of(entries.begin(), entries.end(), [&](const b::FeedEntry& e) { return released || e.engine_commit == kSecond; }));
    for (const std::string& part : kParts) JAGE_CHECK(p::exists(p::join(feed, archive_of(two, part).file)));
    for (const std::string& older : {p::join(feed, archive_of(one, "core").file), p::join(feed, plain[0]), symbols}) JAGE_CHECK(p::exists(older) == released);
}

// a release signs the programs of a package it took from a feed and cuts its parts again from the changed files
JAGE_TEST(engine_parts, a_manifest_that_already_lists_files_and_parts_is_written_with_the_new_ones_alone) {
    const RealTempDir tmp("engine-parts-again");
    const std::string root = make_engine(tmp.child("root"), kFirst), feed = tmp.child("feed");
    b::EnginePackOptions o;
    o.root = root;
    o.feed = tmp.child("night");
    o.signing_key = dev_seed();
    b::ExportPackResult night, released;
    std::string error, signing;
    if (!step(b::pack_engine(o, night, error), error)) return;
    b::ExportManifest m = night.manifest;
    JAGE_CHECK(!m.files.empty() && m.parts.size() == kParts.size());
    JAGE_CHECK(p::write_text(p::join(root, "dotnet/dotnet" + kExe), noise(kSdkBytes, 11)));
    std::vector<b::detail::PackageSource> sources;
    for (const b::ExportFile& f : night.manifest.files) sources.push_back(b::detail::PackageSource{f.path, p::join(root, std::string_view(f.path).substr(std::string_view("engine/").size())), f.component, f.executable});
    b::SigningKey key;
    o.feed = feed;
    JAGE_CHECK(p::create_directories(feed) && b::detail::package_signing_key(m.access, o.signing_key, key, signing, error));
    std::vector<b::EngineArchive> archives;
    if (!step(b::detail::write_engine_archives(m, std::move(sources), key, o, released, &archives, error), error)) return;
    JAGE_CHECK(m.files.size() == night.manifest.files.size() && m.parts.size() == night.manifest.parts.size());
    for (std::size_t i = 0; i < m.parts.size() && i < night.manifest.parts.size(); ++i) JAGE_CHECK((m.parts[i].file != night.manifest.parts[i].file) == (m.parts[i].name == "dotnet"));
    b::InstalledEngine x;
    if (!install(feed, tmp.child("home"), x, {"dotnet"})) return;
    std::vector<std::string> mismatches;
    JAGE_CHECK(step(b::verify_engine_folder(x.folder, kFirst, x, mismatches, error), error) && mismatches.empty());
}

JAGE_TEST(engine_parts, the_nights_archives_of_two_engines_go_into_one_feed_that_keeps_an_unchanged_part_once) {
    const RealTempDir tmp("engine-parts-add");
    const std::string feed = tmp.child("feed");
    std::vector<b::EngineArchive> archives;
    std::vector<b::FeedEntry> added, entries;
    std::string error;
    const auto night = [&](const std::string& name, std::string_view commit) {
        JAGE_CHECK(p::create_directories(tmp.child("debug")) && p::write_text(tmp.child("debug/jage-player.pdb"), "debug data"));
        Names out;
        if (!pack(make_engine(tmp.child(name), commit), tmp.child(name + "-feed"), archives, tmp.child("debug"))) return out;
        for (const b::EngineArchive& a : archives) out.push_back(p::join(tmp.child(name + "-feed"), a.file));
        // as a workflow's shell names them
        std::sort(out.begin(), out.end());
        return out;
    };
    const Names first = night("first", kFirst), second = night("second", kSecond);
    if (first.size() != kParts.size() + 3 || second.size() != first.size()) { JAGE_CHECK(false); return; }
    // a part names no engine and carries no signature: alone it is refused
    const std::string part = p::join(tmp.child("second-feed"), archive_of(archives, "dotnet").file);
    JAGE_CHECK(!b::add_to_feed(feed, Names{part}, {}, 7, added, error) && has(error, "add it together with its engine's core or full package"));
    if (!step(b::add_to_feed(feed, first, {}, 7, added, error), error)) return;
    JAGE_CHECK(added.size() == kParts.size() + 2 && std::none_of(added.begin(), added.end(), [](const b::FeedEntry& e) { return has(e.file, "engine-symbols-"); }));
    // the second night without the files of the parts the feed holds already
    Names changed;
    for (const std::string& file : second) if (!has(file, "engine-part-")) changed.push_back(file);
    if (!step(b::add_to_feed(feed, changed, {}, 7, added, error) && b::read_feed(feed, entries, error), error)) return;
    JAGE_CHECK(entries.size() == 2 * (kParts.size() + 2));
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(feed, files));
    JAGE_CHECK(std::count_if(files.begin(), files.end(), [](const p::FileInfo& f) { return f.name.starts_with("engine-part-"); }) == static_cast<std::ptrdiff_t>(kParts.size()));
    JAGE_CHECK(std::count_if(files.begin(), files.end(), [](const p::FileInfo& f) { return f.name.starts_with("engine-symbols-"); }) == 2);
    b::InstalledEngine x;
    if (!install(feed, tmp.child("home"), x, {"dotnet"}, false, kFirst)) return;
    JAGE_CHECK((part_names(x, true) == Names{"dotnet"}) && verified(tmp.child("home"), kFirst));
    // a core whose part is nowhere is refused, so no reader is offered a part that does not download
    JAGE_CHECK(!b::add_to_feed(tmp.child("empty"), changed, {}, 7, added, error) && has(error, "which neither this call nor the feed holds"));
}

JAGE_TEST(engine_parts, two_systems_that_share_a_part_byte_for_byte_each_get_it_from_a_feed_filled_in_one_call) {
    const RealTempDir tmp("engine-parts-systems");
    const std::string feed = tmp.child("feed"), home = tmp.child("home"), other = kSystem == "linux-x86_64" ? "windows-x86_64" : "linux-x86_64", other_home = tmp.child("other-home");
    Names files;
    std::vector<b::EngineArchive> parts, cores;
    for (const std::string& system : {kSystem, other}) {
        std::vector<b::EngineArchive> archives;
        if (!pack(make_engine(tmp.child(system), kFirst, system), tmp.child(system + "-feed"), archives)) return;
        for (const b::EngineArchive& a : archives) files.push_back(p::join(tmp.child(system + "-feed"), a.file));
        parts.push_back(archive_of(archives, "character"));
        cores.push_back(archive_of(archives, "core"));
    }
    JAGE_CHECK(parts[0].sha256 == parts[1].sha256 && parts[0].file != parts[1].file);
    std::vector<b::FeedEntry> added;
    std::string error;
    if (!step(b::add_to_feed(feed, files, {}, 7, added, error), error)) return;
    JAGE_CHECK(added.size() == files.size() && p::exists(p::join(feed, parts[0].file)) && p::exists(p::join(feed, parts[1].file)));
    b::InstalledEngine x;
    if (!install(feed, home, x, {"character"}, false, kFirst)) return;
    JAGE_CHECK((part_names(x, true) == Names{"character"}) && verified(home, kFirst));

    // this machine installs its own system's core only, so the other one's is laid out by hand and takes the part from the feed
    const std::string engine = p::join(other_home, std::string(kFirst) + "/engine");
    b::ZipTree core;
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(engine))) && p::rename(tmp.child(other), engine) && p::remove_directory(p::join(engine, "share/jage/character")));
    if (!step(core.open(p::join(feed, cores[1].file), "", error), error)) return;
    for (const std::string_view name : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(core.read(std::string(name), bytes) && p::write_file(p::join(engine, name), bytes));
    }
    b::EnginePartOptions o;
    o.home = other_home;
    o.commit = kFirst;
    o.part = "character";
    o.sources = {b::FeedSource{.name = {}, .location = feed, .token_file = {}, .pin = {}}};
    b::EnginePartResult r;
    if (!step(b::install_engine_part(o, r, error), error)) return;
    JAGE_CHECK(r.engine.manifest.system == other && r.from == feed && p::exists(p::join(engine, "share/jage/character/human.charbase")) && verified(other_home, kFirst));
}

JAGE_TEST(engine_parts, a_core_installs_alone_and_a_part_is_fetched_once_repaired_when_damaged_and_removed) {
    const RealTempDir tmp("engine-parts-install");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(feed, home, x)) return;
    // the core alone starts and verifies; every part is offered with its download size
    JAGE_CHECK(part_names(x, false) == kParts && part_names(x, true).empty() && x.current && verified(home, kFirst));
    for (const b::EnginePart& e : b::engine_parts(x)) JAGE_CHECK(e.download == archive_of(archives, e.name).size && e.bytes > 0);
    JAGE_CHECK(!p::exists(p::join(x.folder, "dotnet")) && p::exists(p::join(x.folder, "share/jage/nuget/microsoft.net.illink.tasks.10.0.12.nupkg")));
    JAGE_CHECK(has(run_engine(x.folder, home, {"version"}), std::string(kFirst)));

    // fetched from the feed the engine came from, without naming it again
    b::EnginePartResult r;
    std::string error;
    const std::string sdk = p::join(x.folder, "dotnet/dotnet" + kExe), version = p::join(x.folder, "dotnet/sdk/10.0.401/.version");
    if (!step(fetch(home, "dotnet", r, error), error)) return;
    JAGE_CHECK(r.from == p::normalize(feed) && r.part.installed && (part_names(r.engine, true) == Names{"dotnet"}) && verified(home, kFirst));
    JAGE_CHECK(p::exists(version) && (b::host_platform() == "windows" || p::is_executable(sdk)));
    if (!step(fetch(home, "dotnet", r, error), error)) return;
    JAGE_CHECK(r.from.empty());
    // a file of it damaged: verify names it, and the same command brings the part again
    JAGE_CHECK(p::write_text(version, "10.0.402\n") && !verified(home, kFirst));
    if (!step(fetch(home, "dotnet", r, error), error)) return;
    std::string text;
    JAGE_CHECK(!r.from.empty() && p::read_text(version, text) && text == "10.0.401\n" && verified(home, kFirst));
    // a part whose files lie between the core's: only they come and go
    if (!step(fetch(home, "fonts-cjk", r, error), error)) return;
    JAGE_CHECK(p::exists(p::join(x.folder, "share/jage/fonts/NotoSansJP-Regular.otf")) && verified(home, kFirst));
    if (!step(b::remove_engine_part(home, kFirst, "fonts-cjk", r, error), error)) return;
    JAGE_CHECK(!p::exists(p::join(x.folder, "share/jage/fonts/NotoSansJP-Regular.otf")) && p::exists(p::join(x.folder, "share/jage/fonts/NotoSans-Regular.ttf")) && verified(home, kFirst));
    JAGE_CHECK(!b::remove_engine_part(home, kFirst, "fonts-cjk", r, error) && has(error, "does not hold the part fonts-cjk"));
    JAGE_CHECK(!fetch(home, "sounds", r, error) && has(error, "has no part sounds; its parts are aot, character, dotnet, dxil, fonts-cjk, lld, player"));

    // the feed is gone, as on a machine without a network: the refusal names the size and the way without one, and the engine stays as it was
    JAGE_CHECK(p::rename(feed, tmp.child("elsewhere")));
    const b::EngineArchive& aot = archive_of(archives, "aot");
    JAGE_CHECK(!fetch(home, "aot", r, error) && has(error, "the part aot (the NativeAOT packs, which make a game's native library, " + b::download_size(aot.size) + ")") &&
               has(error, "jage engine part install aot --from") && has(error, aot.file) && verified(home, kFirst));
    // its archive carried over by hand, and a damaged copy of it refused
    const std::string carried = p::join(tmp.child("elsewhere"), aot.file), damaged = tmp.child("damaged.jageexport");
    b::ZipTree tree;
    std::vector<b::ZipEntry> entry(1);
    entry[0].name = "engine/share/jage/nuget/runtime.linux-x64.microsoft.dotnet.ilcompiler.10.0.12.nupkg";
    entry[0].data = {'o', 't', 'h', 'e', 'r'};
    std::vector<std::uint8_t> zip;
    JAGE_CHECK(b::write_zip(entry, zip, error) && p::write_file(damaged, zip));
    JAGE_CHECK(!fetch(home, "aot", r, error, damaged) && has(error, "is refused") && (part_names(r.engine, true) == Names{"dotnet"}) && verified(home, kFirst));
    if (!step(fetch(home, "aot", r, error, carried), error)) return;
    JAGE_CHECK((part_names(r.engine, true) == Names{"aot", "dotnet"}) && verified(home, kFirst));
    // the engine's full package gives any of its parts
    if (!step(fetch(home, "player", r, error, p::join(tmp.child("elsewhere"), archive_of(archives, "").file)), error)) return;
    JAGE_CHECK(p::exists(p::join(x.folder, "player/runtime/runtime.json")) && verified(home, kFirst));
}

JAGE_TEST(engine_parts, two_engines_side_by_side_share_a_part_that_is_the_same_and_the_full_package_needs_no_feed) {
    const RealTempDir tmp("engine-parts-twins");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> one, two;
    const std::string second = make_engine(tmp.child("second"), kSecond);
    JAGE_CHECK(p::write_text(p::join(second, "share/jage/character/human.charbase"), "another character base"));
    if (!pack(make_engine(tmp.child("first"), kFirst), feed, one) || !pack(second, feed, two)) return;
    b::InstalledEngine a, c;
    b::EnginePartResult r;
    std::string error;
    if (!install(feed, home, a, {"dotnet", "character"}, false, kFirst) || !install(feed, home, c, {}, false, kSecond)) return;
    JAGE_CHECK((part_names(a, true) == Names{"character", "dotnet"}) && part_names(c, true).empty() && a.current && !c.current);
    // no feed any more: the same part comes from the engine beside it, another one does not
    JAGE_CHECK(p::rename(feed, tmp.child("elsewhere")));
    if (!step(fetch(home, "dotnet", r, error, {}, kSecond), error)) return;
    JAGE_CHECK(r.from == a.folder && (part_names(r.engine, true) == Names{"dotnet"}) && verified(home, kSecond) && verified(home, kFirst));
    JAGE_CHECK(!fetch(home, "character", r, error, {}, kSecond) && has(error, "is not installed and does not download"));
    // each keeps its own: one engine's part removed leaves the other's
    JAGE_CHECK(b::remove_engine_part(home, kFirst, "dotnet", r, error) && !p::exists(p::join(a.folder, "dotnet")) && p::exists(p::join(c.folder, "dotnet")) && verified(home, kFirst) && verified(home, kSecond));

    // the full package on a machine without a network: every part is there, the players of other platforms with them
    const std::string offline = tmp.child("offline"), archive = p::join(tmp.child("elsewhere"), archive_of(one, "").file);
    if (!install(archive, offline, a)) return;
    JAGE_CHECK(part_names(a, true) == kParts && p::exists(p::join(a.folder, "player/runtimes/crate/runtime.json")) && verified(offline, kFirst));
    // --full takes it from a feed instead of the core
    const std::string whole = tmp.child("whole");
    if (!install(tmp.child("elsewhere"), whole, a, {}, true, kFirst)) return;
    JAGE_CHECK(part_names(a, true) == kParts && p::exists(p::join(a.folder, "player/runtimes/crate/runtime.json")));
}

JAGE_TEST(engine_parts, a_full_package_unpacked_by_hand_verifies_and_knows_its_parts_without_a_home) {
    const RealTempDir tmp("engine-parts-hand");
    const std::string feed = tmp.child("feed"), nowhere = tmp.child("nowhere"), hand = tmp.child("JAGE Engine");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(p::join(feed, archive_of(archives, "").file), tmp.child("home"), x)) return;
    // the archive holds its signed manifest beside the folder engine, where an unzip leaves it
    const std::string engine = p::join(hand, "engine");
    JAGE_CHECK(p::create_directories(hand) && p::rename(x.folder, engine));
    for (const std::string_view f : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) JAGE_CHECK(p::rename(p::join(engine, f), p::join(hand, f)));
    const auto mismatches = [&] {
        Names out;
        std::string error;
        (void)step(b::verify_engine_folder(engine, kFirst, x, out, error), error);
        return out;
    };
    JAGE_CHECK(mismatches().empty() && part_names(x, true) == kParts);
    JAGE_CHECK(run_engine(engine, nowhere, {"need", "dotnet", "aot", "player"}, "ask") == "fetched=1 error=\nfetched=1 error=\nfetched=1 error=\n" && !p::exists(nowhere));
    // a part a person deletes is named, not taken for an engine without parts, and a changed file for damage
    JAGE_CHECK(p::remove_directory(p::join(engine, "dotnet")) && mismatches().empty());
    JAGE_CHECK(has(run_engine(engine, nowhere, {"need", "dotnet"}, "ask"), "this engine lacks its part dotnet ("));
    const std::string in_a_call = run_engine(engine, nowhere, {"need", "dotnet", "player"}, {}, tmp.child("feed"));
    if (!has(in_a_call, "this engine lacks its part dotnet (")) std::printf("    %s\n", in_a_call.c_str());
    JAGE_CHECK(has(in_a_call, "this engine lacks its part dotnet ("));
    JAGE_CHECK(p::write_text(p::join(engine, "share/jage/fonts/NotoSans-Regular.ttf"), "latim") && mismatches().size() == 1);
}

JAGE_TEST(engine_parts, a_damage_is_named_with_the_command_that_mends_it_also_in_an_engine_unpacked_by_hand) {
    const RealTempDir tmp("engine-parts-mend");
    const std::string feed = tmp.child("feed"), nowhere = tmp.child("nowhere"), hand = tmp.child("JAGE Engine"), home = tmp.child("home"), engine = p::join(hand, "engine");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(p::join(feed, archive_of(archives, "").file), home, x)) return;
    const auto advice = [&](const std::string& folder) {
        Names mismatches;
        std::string error;
        (void)step(b::verify_engine_folder(folder, kFirst, x, mismatches, error), error);
        return mismatches.empty() ? std::string("whole") : b::detail::repair_advice(home, x, mismatches);
    };
    const std::string part = "fetch the damaged part again: jage engine part install dotnet --commit " + std::string(kFirst), sdk = "dotnet/sdk/10.0.401/.version", core = "share/jage/standin.cfg";
    JAGE_CHECK(advice(x.folder) == "whole" && p::write_text(p::join(x.folder, sdk), "11.0.401\n") && advice(x.folder) == part);
    JAGE_CHECK(p::write_text(p::join(x.folder, core), "commit=other\n") && has(advice(x.folder), "jage engine install --from ") && has(advice(x.folder), std::string(kFirst)));
    if (!install(p::join(feed, archive_of(archives, "").file), home, x)) return;
    JAGE_CHECK(p::create_directories(hand) && p::rename(x.folder, engine));
    for (const std::string_view f : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) JAGE_CHECK(p::rename(p::join(engine, f), p::join(hand, f)));
    // the command names the commit of an engine no home holds: the running one
    JAGE_CHECK(p::write_text(p::join(engine, sdk), "11.0.401\n") && advice(engine) == part);
    const std::string out = run_engine(engine, nowhere, {"own-parts", std::string(kFirst), p::join(feed, archive_of(archives, "dotnet").file)}, "ask");
    if (!has(out, "\ninstall=1 \n")) std::printf("    %s\n", out.c_str());
    JAGE_CHECK(has(out, "\ninstall=1 \n") && advice(engine) == "whole");
    JAGE_CHECK(p::write_text(p::join(engine, "dotnet/added.txt"), "added") && advice(engine) == "delete the files the manifest does not name" && p::remove_file(p::join(engine, "dotnet/added.txt")));
    JAGE_CHECK(p::write_text(p::join(engine, core), "commit=other\n") && advice(engine) == "unpack the engine's package again into an empty folder");
}

JAGE_TEST(engine_parts, two_that_need_one_part_download_it_once_and_a_folder_nobody_may_write_or_move_downloads_nothing) {
    const RealTempDir tmp("engine-parts-once");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    Service s(tmp.child("service"), feed);
    if (!s.ok) return;
    CuttingRelay relay(s.service.port(), 0);
    b::FeedSource source;
    b::InstalledEngine x;
    std::string error;
    if (!step(b::resolve_feed(home, "http://127.0.0.1:" + std::to_string(relay.listener.port()), s.token_file("guest.token", s.token), {}, source, error) &&
                  b::install_engine_from_feed(home, source, {}, x, error), error)) return;
#if !defined(_WIN32)
    b::EnginePartResult r;
    JAGE_CHECK(p::set_file_mode(x.folder, 0555));
    // root writes everywhere
    if (!p::writable(x.folder)) JAGE_CHECK(!fetch(home, "character", r, error) && has(error, " cannot be installed: this user may not write into " + x.folder));
    JAGE_CHECK(p::set_file_mode(x.folder, 0755));
#endif
    std::array<std::string, 2> errors;
    std::array<bool, 2> came{};
    {
        std::vector<std::unique_ptr<jage::test::Thread>> both;
        for (std::size_t i = 0; i < 2; ++i)
            both.push_back(std::make_unique<jage::test::Thread>([&, i] {
                b::EnginePartResult mine;
                came[i] = fetch(home, "dotnet", mine, errors[i]);
            }));
        for (const auto& t : both) t->join();
    }
    for (std::size_t i = 0; i < 2; ++i) (void)step(came[i], errors[i]);
    // a damaged part a program uses: the refusal names the way out before a byte is asked for, and the part mends once it is free
    const std::string sdk = p::join(x.folder, "dotnet"), damaged = p::join(sdk, "sdk/10.0.401/.version");
    b::EnginePartResult again;
    JAGE_CHECK(p::write_text(damaged, "changed\n"));
#if defined(_WIN32)
    std::FILE* const open_file = std::fopen(damaged.c_str(), "rb");
    const bool stays = open_file != nullptr;
#else
    JAGE_CHECK(p::set_file_mode(sdk, 0555));
    const bool stays = !p::writable(sdk);
#endif
    if (stays) JAGE_CHECK(!fetch(home, "dotnet", again, error) && has(error, " cannot be replaced: " + sdk + " does not move (") && error.ends_with("Close JAGE and run jage engine part install dotnet --commit " + std::string(kFirst)));
#if defined(_WIN32)
    if (open_file != nullptr) (void)std::fclose(open_file);
#else
    JAGE_CHECK(p::set_file_mode(sdk, 0755));
#endif
    std::string text;
    JAGE_CHECK(p::read_text(damaged, text) && text == "changed\n" && step(fetch(home, "dotnet", again, error), error) && p::read_text(damaged, text) && text == "10.0.401\n");
    relay.end();
    const auto asked = [&](std::string_view part) { return std::count_if(relay.heads.begin(), relay.heads.end(), [&](const std::string& head) { return has(head, archive_of(archives, part).file); }); };
    JAGE_CHECK(asked("dotnet") == 2 && asked("character") == 0 && verified(home, kFirst));
}

// The check lists the engine's top folder, which a call could not look at: every engine outside the package home failed it.
JAGE_TEST(engine_parts, an_engine_unpacked_by_hand_verifies_inside_a_call_and_keeps_its_parts) {
    const jage::test::TempDir tmp("engine-parts-call", false);
    const std::string feed = tmp.child("feed"), hand = tmp.child("JAGE Engine"), engine = p::join(hand, "engine"), project = tmp.child("project");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), b::engine_commit_name()), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(p::join(feed, archive_of(archives, "").file), tmp.child("home"), x)) return;
    JAGE_CHECK(p::create_directories(project) && p::create_directories(hand) && p::rename(x.folder, engine));
    for (const std::string_view f : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) JAGE_CHECK(p::rename(p::join(engine, f), p::join(hand, f)));
    const std::string out = run_engine(engine, tmp.child("nowhere"), {"own-parts"}, "ask", project);
    if (!has(out, "verifies=1 packaged=1 mismatches=0 error=\n") || !has(out, "\nremove=0 ")) std::printf("    %s\n", out.c_str());
    JAGE_CHECK(has(out, "verifies=1 packaged=1 mismatches=0 error=\n") && has(out, "\nremove=0 ") && p::exists(p::join(engine, "dotnet")) && !p::exists(tmp.child("nowhere")));
}

JAGE_TEST(engine_parts, an_engine_complete_inside_an_app_verifies_by_the_apps_signature_and_its_parts_stay) {
    const RealTempDir tmp("engine-parts-app");
    const std::string feed = tmp.child("feed"), nowhere = tmp.child("nowhere"), app = tmp.child("JAGE.app"), resources = p::join(app, "Contents/Resources"), engine = p::join(resources, "engine"), commit = b::engine_commit_name();
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), commit), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(p::join(feed, archive_of(archives, "").file), tmp.child("home"), x)) return;
    const std::string list = jage::core::json::write(b::engine_json(x)), listed = p::join(resources, b::kEngineAppParts);
    JAGE_CHECK(p::create_directories(resources) && p::create_directories(p::join(app, "Contents/MacOS")) && p::rename(x.folder, engine));
    for (const std::string_view f : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) JAGE_CHECK(p::remove_file(p::join(engine, f)));
    // without the list beside it the folder is an engine nothing vouches for
    JAGE_CHECK(b::engine_app(engine).empty() && has(run_engine(engine, nowhere, {"own-parts"}), "packaged=0"));
    JAGE_CHECK(p::write_text(listed, list) && b::engine_app(engine) == p::normalize(app) && b::engine_app(tmp.child("elsewhere/engine")).empty());
    const std::string kept = " lies complete in " + p::normalize(app) + ", which its signature keeps as it is: no part of it is installed or removed\n";
    std::string out = run_engine(engine, nowhere, {"own-parts"}, "ask");
    JAGE_CHECK(has(out, "found=1 commit=" + commit + " aot=1 character=1 dotnet=1 dxil=1 fonts-cjk=1 lld=1 player=1\n"));
    JAGE_CHECK(has(out, "install=0 engine ") && has(out, "remove=0 engine ") && out.find(kept) != out.rfind(kept));
    JAGE_CHECK(run_engine(engine, nowhere, {"need", "dotnet"}, "ask") == "fetched=1 error=\n" && p::exists(p::join(engine, "dotnet")));
    // only the app's signature proves it: unsigned is refused, signed passes, a changed file is named
    JAGE_CHECK(has(out, "verifies=0 packaged=1"));
#if defined(__APPLE__)
    std::vector<std::uint8_t> program;
    JAGE_CHECK(p::read_file(JAGE_LAUNCHER, program) && p::write_file(p::join(app, "Contents/MacOS/JAGE"), program) && p::set_executable(p::join(app, "Contents/MacOS/JAGE")));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>JAGE</string>"
                                                                  "<key>CFBundleIdentifier</key><string>io.jage.test</string><key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n"));
    std::vector<std::uint8_t> tests;
    JAGE_CHECK(p::read_file(p::executable_path(), tests) && p::write_file(p::join(engine, "bin/jage-tests"), tests) && p::set_executable(p::join(engine, "bin/jage-tests")));
    for (const char* file : {"csharp/bin/Jage.Game.targets", "csharp/bin/Jage.Runtime.dll", "csharp/bin/Jage.Analyzers.dll", "csharp/bin/Directory.Build.props", "csharp/NuGet.config"})
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(engine, file)))) && p::write_text(p::join(engine, file), "stand-in"));
    b::codesign::Request q;
    q.path = app;
    q.kind = b::codesign::Kind::AppleBundle;
    q.identity = b::codesign::kAdHoc;
    b::codesign::Report report;
    std::string error;
    if (!step(b::codesign::sign(q, report, error), error)) return;
    JAGE_CHECK(has(run_engine(engine, nowhere, {"own-parts"}), "verifies=1 packaged=1 mismatches=0 error=\n"));
    JAGE_CHECK(p::write_text(p::join(engine, "share/jage/fonts/NotoSans-Regular.ttf"), "latim"));
    out = run_engine(engine, nowhere, {"own-parts"});
    JAGE_CHECK(has(out, "verifies=0 packaged=1") && has(out, "NotoSans-Regular.ttf"));
    // the way back is a new download of the app: no command changes a file its signature covers
    const std::string again = "download JAGE again and put it in place of " + p::normalize(app);
    JAGE_CHECK(p::rename(p::join(engine, "dotnet"), tmp.child("dotnet")));
    const std::string_view asked[] = {"ways-back"};
    const std::pair<std::string, std::string> environment[] = {{"JAGE_EXPORT_HOME", nowhere}, {"JAGE_DOTNET_ROOT", tmp.child("nothing")}, {std::string(b::kEnginePartsVariable), std::string()}};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::join(engine, "bin/jage-tests"), asked, r, {}, environment));
    JAGE_CHECK(has(r.stdout_text, "\n" + again + "\nexit 1\n") && has(r.stdout_text, "install.engine: " + again + "\n"));
    if (jage::scripting::built_with_csharp()) JAGE_CHECK(has(r.stdout_text, "dotnet.sdk: " + again + "; or set JAGE_DOTNET_ROOT") && has(r.stdout_text, "toolchain=0 no .NET SDK ") && has(r.stdout_text, "(the engine's part dotnet: " + again + ")"));
    JAGE_CHECK(!has(r.stdout_text, "jage engine"));
#endif
}

#if defined(__APPLE__)
// manual 01, "The engine as one zip": the maker takes a complete engine only, leaves its manifest out and writes the list its app is read by
JAGE_TEST(engine_parts, the_app_of_a_packaged_engine_holds_its_parts_list_and_verifies_once_signed) {
    const RealTempDir tmp("engine-parts-made-app");
    const std::string feed = tmp.child("feed"), nowhere = tmp.child("nowhere"), commit = b::engine_commit_name();
    std::vector<b::EngineArchive> archives;
    std::vector<std::uint8_t> program;
    std::string error, made, install_folder = make_engine(tmp.child("install"), commit);
    JAGE_CHECK(p::read_file(JAGE_LAUNCHER, program) && p::write_file(p::join(install_folder, "bin/jage-app"), program) && p::set_executable(p::join(install_folder, "bin/jage-app")));
    if (!pack(install_folder, feed, archives)) return;
    b::InstalledEngine x;
    if (!install(p::join(feed, archive_of(archives, "").file), tmp.child("home"), x)) return;
    if (!step(b::make_engine_app(x.folder, tmp.child("out"), made, error), error)) return;
    const std::string engine = p::join(made, "Contents/Resources/engine");
    std::string list;
    JAGE_CHECK(p::read_text(p::join(made, "Contents/Resources/engine-parts.json"), list) && !has(list, x.folder) && b::engine_app(engine) == p::normalize(made));
    JAGE_CHECK(!p::exists(p::join(engine, b::kArchiveNames.manifest)) && !p::exists(p::join(engine, b::kArchiveNames.signature)));
    b::codesign::Request q;
    q.path = made;
    q.kind = b::codesign::Kind::AppleBundle;
    q.identity = b::codesign::kAdHoc;
    b::codesign::Report report;
    if (!step(b::codesign::sign(q, report, error), error)) return;
    const std::string out = run_engine(engine, nowhere, {"own-parts"}, "ask");
    JAGE_CHECK(has(out, "found=1 commit=" + commit) && has(out, "verifies=1 packaged=1 mismatches=0 error=\n"));
    // an engine that lacks a part, or whose file changed, becomes no app
    JAGE_CHECK(p::remove_directory(p::join(x.folder, "dotnet")) && !b::make_engine_app(x.folder, tmp.child("other"), made, error) && has(error, "lacks its part dotnet"));
}
#endif

JAGE_TEST(engine_parts, a_download_that_is_cut_off_or_stopped_continues_where_it_ended) {
    const RealTempDir tmp("engine-parts-resume");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    Service s(tmp.child("service"), feed);
    if (!s.ok) return;
    CuttingRelay relay(s.service.port(), 2);
    b::FeedSource source;
    std::string error;
    if (!step(b::resolve_feed(home, "http://127.0.0.1:" + std::to_string(relay.listener.port()), s.token_file("guest.token", s.token), {}, source, error), error)) return;
    b::InstalledEngine x;
    if (!step(b::install_engine_from_feed(home, source, {}, x, error), error)) return;
    // the SDK's 6 MB, the connection cut twice after 1 MB: two more requests, each for the rest
    b::EnginePartOptions o;
    o.home = home;
    o.part = "dotnet";
    Reports reports;
    o.progress = &reports;
    b::EnginePartResult r;
    relay.cuts = 2;
    if (!step(b::install_engine_part(o, r, error), error)) return;
    const std::uint64_t size = archive_of(archives, "dotnet").size;
    JAGE_CHECK(size > kSdkBytes && reports.total == size && !reports.done.empty() && reports.done.front() == 0 && reports.done.back() == size && std::is_sorted(reports.done.begin(), reports.done.end()));
    JAGE_CHECK(verified(home, kFirst));
    // stopped by the person: nothing is installed, and the next try asks for the rest alone
    if (!step(b::remove_engine_part(home, kFirst, "dotnet", r, error), error)) return;
    Reports stopping;
    stopping.stop_above = 2u << 20;
    o.progress = &stopping;
    JAGE_CHECK(!b::install_engine_part(o, r, error) && error == b::kProgressStopped && !p::exists(p::join(x.folder, "dotnet")) && verified(home, kFirst));
    o.progress = nullptr;
    if (!step(b::install_engine_part(o, r, error), error)) return;
    JAGE_CHECK(verified(home, kFirst));
    relay.end();
    Names ranges;
    for (const std::string& head : relay.heads) {
        if (!has(head, archive_of(archives, "dotnet").file)) continue;
        std::string lower = head;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
        const std::size_t at = lower.find("range: bytes=");
        ranges.push_back(at == std::string::npos ? std::string() : lower.substr(at + 13, lower.find("\r\n", at) - at - 13));
    }
    const auto from = [&](std::size_t i) { return i < ranges.size() ? std::strtoull(ranges[i].c_str(), nullptr, 10) : 0ull; };
    JAGE_CHECK(ranges.size() == 5 && ranges[0].empty() && from(1) > 500000 && from(2) > from(1) && ranges[3].empty() && from(4) > (1u << 20) && from(4) < size);
    if (ranges.size() != 5) for (const std::string& range : ranges) std::printf("    a request of the part: %s\n", range.empty() ? "whole" : range.c_str());
}

JAGE_TEST(engine_parts, a_feed_that_wants_an_access_code_says_so_in_one_sentence) {
    const RealTempDir tmp("engine-parts-access");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    Service s(tmp.child("service"), feed);
    if (!s.ok) return;
    const std::string url = "http://127.0.0.1:" + std::to_string(s.service.port()), token = s.token_file("guest.token", s.token);
    b::FeedSource source;
    b::InstalledEngine x;
    std::string error;
    if (!step(b::resolve_feed(home, url, token, {}, source, error) && b::install_engine_from_feed(home, source, {}, x, error), error)) return;
    const std::string wanted = "the part character (optional figure data, " + b::download_size(archive_of(archives, "character").size) + ") of engine ";
    const auto refusal = [&] {
        b::EnginePartResult r;
        std::string why;
        JAGE_CHECK(!fetch(home, "character", r, why));
        const bool one = why.starts_with(wanted) && has(why, " needs an access code for the feed " + url + ", which this machine does not have (") &&
                         why.ends_with("): ask the feed's operator for an access file and run jage engine part install character --access-file <file>") && !has(why, ". ");
        if (!one) std::printf("    %s\n", why.c_str());
        return one;
    };
    // the code's file is gone, then one the feed does not take
    JAGE_CHECK(p::remove_file(token) && refusal());
    (void)s.token_file("guest.token", std::string(64, 'b'));
    JAGE_CHECK(refusal());
    // the operator's new access file: the part comes, and the next one needs no naming of it
    b::FeedAccess access;
    access.feed = url;
    access.token = s.token;
    access.account = "guest";
    access.expires = p::wall_ns() / 1000000000 + 3600;
    b::EnginePartOptions o;
    o.home = home;
    o.part = "character";
    o.remember = true;
    o.sources.resize(1);
    b::EnginePartResult r;
    if (!step(b::feed_source_from_access(s.token_file("guest.jageaccess", b::write_feed_access(access)), {}, o.sources[0], error) && b::install_engine_part(o, r, error), error)) return;
    JAGE_CHECK(r.from == "guest" && verified(home, kFirst));
    JAGE_CHECK(step(fetch(home, "aot", r, error), error) && r.from == "guest" && verified(home, kFirst));
}

JAGE_TEST(engine_parts, a_command_names_a_part_and_its_size_before_it_fetches_it_and_asks_for_it_below_the_editor) {
    const RealTempDir tmp("engine-parts-need");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("install"), kFirst), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(feed, home, x)) return;
    const std::string text = "this engine lacks its part dotnet (the .NET SDK, which compiles a project's C#), a download of " + b::download_size(archive_of(archives, "dotnet").size);
    JAGE_CHECK(b::missing_part_of("schema check failed: " + text + ": fetching it once") == "dotnet" && b::missing_part_of("schema check failed").empty());
    // below the editor nothing is fetched: the line names the part, its size and the command
    std::string out = run_engine(x.folder, home, {"need", "dotnet"}, "ask");
    JAGE_CHECK(out == "fetched=0 error=" + text + ": jage engine part install dotnet fetches it\n");
    JAGE_CHECK(!p::exists(p::join(x.folder, "dotnet")));
    // nor by a child of an MCP call: neither on the side nor when it asks for the part, without --allow
    const std::string project = tmp.child("project");
    JAGE_CHECK(p::create_directories(project));
    out = run_engine(x.folder, home, {"need", "dotnet"}, {}, project);
    if (!out.ends_with("jage engine part install dotnet fetches it\n")) std::printf("    %s\n", out.c_str());
    JAGE_CHECK(out == "fetched=0 error=" + text + ": jage engine part install dotnet fetches it\n");
    out = run_engine(x.folder, home, {"own-parts", std::string(kFirst), p::join(feed, archive_of(archives, "dotnet").file)}, {}, project);
    if (!has(out, "--allow ")) std::printf("    %s\n", out.c_str());
    JAGE_CHECK(has(out, "install=0 " + p::normalize(home) + " lies outside the folders this MCP server may use: start it with --allow "));
    JAGE_CHECK(!p::exists(p::join(x.folder, "dotnet")));
    // a command says it first, then fetches once; a second command finds it there and says nothing
    out = run_engine(x.folder, home, {"need", "dotnet"});
    const std::size_t said = out.find("engine-part: " + text + ": fetching it once\n"), came = out.find("engine-part: dotnet is installed from " + p::normalize(feed) + "\n");
    JAGE_CHECK(said == 0 && came != std::string::npos && out.ends_with("fetched=1 error=\n") && p::exists(p::join(x.folder, "dotnet")));
    JAGE_CHECK(run_engine(x.folder, home, {"need", "dotnet"}) == "fetched=1 error=\n");
    // a part that did not come: the reason, and the second need of it in the same command asks no feed again
    JAGE_CHECK(p::rename(feed, tmp.child("elsewhere")));
    out = run_engine(x.folder, home, {"need", "aot", "aot"});
    const std::string refused = "fetched=0 error=the part aot (";
    const std::size_t again = out.find(refused, out.find(refused) + 1);
    JAGE_CHECK(out.starts_with("engine-part: this engine lacks its part aot (") && again != std::string::npos && out.find("fetching it once", out.find(refused)) == std::string::npos);
    // no part of an engine: nothing to fetch, no error
    JAGE_CHECK(run_engine(x.folder, home, {"need", "sounds"}) == "fetched=0 error=\n");
}

JAGE_TEST(engine_parts, the_font_table_names_the_part_a_face_is_packed_into) {
    for (const jage::ui::DefaultFace& f : jage::ui::default_faces()) {
        const std::string_view packed = b::engine_component("share/jage/fonts/" + std::string(f.file));
        if (packed != (f.part.empty() ? std::string_view("engine") : f.part)) std::printf("    %.*s is packed into %.*s\n", static_cast<int>(f.file.size()), f.file.data(), static_cast<int>(packed.size()), packed.data());
        JAGE_CHECK(packed == (f.part.empty() ? std::string_view("engine") : f.part));
        JAGE_CHECK(f.bold_file.empty() || b::engine_component("share/jage/fonts/" + std::string(f.bold_file)) == "engine");
    }
}

JAGE_TEST(engine_parts, an_update_brings_the_parts_the_engine_before_had) {
    const RealTempDir tmp("engine-parts-update");
    const std::string feed = tmp.child("feed"), home = tmp.child("home");
    std::vector<b::EngineArchive> archives;
    if (!pack(make_engine(tmp.child("first"), kFirst), feed, archives)) return;
    b::InstalledEngine x;
    if (!install(feed, home, x, {"player", "aot"})) return;
    if (!pack(make_engine(tmp.child("second"), kSecond), feed, archives)) return;
    b::EngineUpdateOptions o;
    o.home = home;
    o.sources.push_back(b::FeedSource{"night", feed, {}, {}});
    b::EngineUpdateResult r;
    std::string error;
    if (!step(b::update_engine(o, r, error), error)) return;
    b::InstalledEngine now;
    JAGE_CHECK(r.updated && b::find_engine(home, kSecond, now, error) && now.current && (part_names(now, true) == Names{"aot", "player"}) && verified(home, kSecond));
}
