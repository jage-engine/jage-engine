// The Build panel's platforms against a stand-in feed: folder feeds and a feed service on the loopback (manual 28, "The editor: Build panel"); keys are made here.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/build/player_list.hpp"
#include "jage/build/release_key.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "engine_parts.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "player_key_fixture.hpp"
#include "xcrun_fixture.hpp"

namespace b = jage::build;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

class Invented final : public b::Exporter {
public:
    Invented(std::string_view n, std::string_view d) : name_(n), display_(d) {}
    std::string_view name() const override { return name_; }
    std::string_view display_name() const override { return display_; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
private:
    std::string_view name_, display_;
};
const Invented crate("crate", "Crate"), kiln("kiln", "Kiln"), vat("vat", "Vat");

std::string dev_seed(std::string_view access) { return jage::core::sha256("JAGE development export package key of the " + std::string(access) + " class; published in the engine source").hex(); }
const std::string kVendorSeed = jage::core::sha256(std::string_view("the invented vendor acme's key, made by the panel test")).hex();

void pack(const std::string& dir, const std::string& platform_name, const std::string& feed, const std::string& access, const std::string& seed) {
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(dir));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), "{\"platform\": \"" + platform_name + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "jage-player"), "stand-in player of " + platform_name));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime-notices.json"), R"({"version": 1, "platform": ")" + platform_name + R"(", "entries": []})"));
    b::ExportPackOptions o;
    o.runtime = dir;
    o.feed = feed;
    o.access = access;
    o.signing_key = seed;
    b::ExportPackResult r;
    std::string error;
    JAGE_CHECK(b::pack_export(o, r, error));
}

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

std::string state_of(const j::Value& v, std::string_view platform_name) {
    const j::Value* list = v.find("platforms");
    if (list == nullptr) return "absent";
    for (const j::Value& row : list->as_array())
        if (row.find("platform")->as_string() == platform_name) return row.find("state")->as_string();
    return "absent";
}

std::string text_of(jage::ui::Element& root, std::string_view id) {
    const jage::ui::Element* e = root.find(id);
    return e == nullptr ? std::string("(no ") + std::string(id) + ")" : e->text();
}

void click(jage::ui::Element& root, std::string_view id) {
    jage::ui::Element* e = root.find(id);
    JAGE_CHECK(e != nullptr && e->on_click);
    if (e != nullptr && e->on_click) e->on_click(*e);
}

}  // namespace

JAGE_TEST(panels, the_build_panel_lists_each_platform_with_its_state_and_installs_and_removes_from_a_stand_in_feed) {
    const jage::test::TempDir dir_tmp_1("build-panel-feeds", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(b::register_exporter(crate) && b::register_exporter(kiln) && b::register_exporter(vat));
    const EnvVar home("JAGE_EXPORT_HOME", p::join(dir, "home"));
    const std::string pub = p::join(dir, "feeds/public"), lic = p::join(dir, "feeds/licensed"), ven = p::join(dir, "feeds/acme"), state = p::join(dir, "state");
    pack(p::join(dir, "rt/crate"), "crate", pub, "public", dev_seed("public"));
    pack(p::join(dir, "rt/kiln"), "kiln", lic, "licensed", dev_seed("licensed"));
    pack(p::join(dir, "rt/vat"), "vat", ven, "nda:acme", kVendorSeed);
    b::SigningKey vendor;
    const std::string key_file = p::join(dir, "acme-key.json");
    JAGE_CHECK(b::SigningKey::from_hex(kVendorSeed, vendor) && p::write_text(key_file, b::write_export_key_file(b::ExportKey{"nda:acme", vendor.public_hex(), false})));
    // the stand-in service: one account with the public class only, its token in a file
    std::string error, token;
    std::int64_t expires = 0;
    JAGE_CHECK(b::change_feed_account(state, b::FeedAccountChange::Add, "studio", {}, "operator", 1900000000, error));
    JAGE_CHECK(b::change_feed_account(state, b::FeedAccountChange::Grant, "studio", "public", "operator", 1900000000, error));
    JAGE_CHECK(b::issue_feed_token(state, "studio", 30, "operator", p::wall_ns() / 1000000000LL, token, expires, error));
    const std::string token_file = p::join(dir, "studio.token");
    const std::string token_text = token + "\n";
    JAGE_CHECK(p::create_private(token_file, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(token_text.data()), token_text.size())));
    b::FeedService service;
    b::FeedServiceConfig config;
    config.state = state;
    config.feeds = {{"public", pub}, {"licensed", lic}};
    config.workers = 2;
    JAGE_CHECK(service.start(config, "127.0.0.1", 0, error));
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    b::FeedSource svc;
    svc.name = "studio";
    svc.location = "http://127.0.0.1:" + std::to_string(service.port());
    svc.token_file = token_file;
    JAGE_CHECK(b::add_feed_source({}, svc, error));
    b::FeedSource folder;
    folder.name = "acme";
    folder.location = ven;
    JAGE_CHECK(b::add_feed_source({}, folder, error));

    const std::string root = p::join(dir, "project");
    JAGE_CHECK(jage::scene::Project::create(root, "panel", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    // the panel's first view is local: the invented platforms are not offered until the feeds are read
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    std::unique_ptr<jage::ui::Document> doc;
    jage::ui::Document* view = nullptr;
    const auto root_of = [&]() -> jage::ui::Element& { return view->root(); };
    // rebuilt only when the panel asks for it, as the editor's refresh does
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        view = doc.get();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-crate").starts_with("not-offered") && root_of().find("export-install-crate") == nullptr);
    click(root_of(), "export-check");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-crate") == "available, public, studio" && root_of().find("export-install-crate") != nullptr);
    JAGE_CHECK(text_of(root_of(), "export-state-kiln") == "needs-licence, licensed, studio" && root_of().find("export-install-kiln") == nullptr);
    // the vendor folder without its key: one row for the class, a key field, and vat as unknown as without the feed
    JAGE_CHECK(text_of(root_of(), "export-state-nda:acme") == "needs-key, nda:acme, acme" && root_of().find("export-key-nda:acme") != nullptr);
    JAGE_CHECK(text_of(root_of(), "export-state-vat") == "not-offered" && root_of().find("export-install-vat") == nullptr);
    // Install, then Remove, through the panel's buttons
    click(root_of(), "export-install-crate");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-crate").starts_with("installed, public") && root_of().find("export-remove-crate") != nullptr);
    std::vector<b::InstalledExport> installed;
    std::vector<std::string> problems;
    JAGE_CHECK(b::list_exports({}, installed, problems, error) && installed.size() == 1 && installed[0].manifest.platform == "crate");
    click(root_of(), "export-remove-crate");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-crate").starts_with("available") && b::list_exports({}, installed, problems, error) && installed.empty());
    // a key file that does not read is said on the panel and the class still asks for its key
    if (jage::ui::Element* field = root_of().find("export-key-nda:acme")) field->set_text(p::join(dir, "no-such-key.json"));
    click(root_of(), "export-use-key-nda:acme");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "build-action-error").find("no-such-key.json") != std::string::npos && root_of().find("export-key-nda:acme") != nullptr);
    // the key file entered in the class row: vat is listed and installs signed by the vendor's key
    if (jage::ui::Element* field = root_of().find("export-key-nda:acme")) field->set_text(key_file);
    click(root_of(), "export-use-key-nda:acme");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-vat") == "available, nda:acme, acme" && root_of().find("export-row-nda:acme") == nullptr);
    click(root_of(), "export-install-vat");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-vat").starts_with("installed, nda:acme") && b::list_exports({}, installed, problems, error) && installed.size() == 1 && installed[0].signing == "vendor");
    // a Remove that fails (the package went meanwhile) leaves its reason on the panel
    JAGE_CHECK(b::remove_export({}, "vat", error));
    click(root_of(), "export-remove-vat");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "build-action-error").find("no export package of vat") != std::string::npos);
    // Refresh goes back to the local view, which reads no feed
    click(root_of(), "build-refresh");
    rebuild();
    JAGE_CHECK(text_of(root_of(), "export-state-crate").starts_with("not-offered") && root_of().find("export-install-crate") == nullptr);

    // the commands are the panel's: their MCP tools are these, their CLI twins jage export available, install and remove
    const ed::CommandResult listed = s.run("export.platforms", j::Value(j::Object{}));
    JAGE_CHECK(listed.ok && state_of(listed.value, "crate") == "available" && state_of(listed.value, "kiln") == "needs-licence");
    JAGE_CHECK(!s.run("export.install", j::Value(j::Object{{"platform", j::Value("kiln")}})).ok);
    JAGE_CHECK(s.run("export.install", j::Value(j::Object{{"platform", j::Value("crate")}, {"feed", j::Value(pub)}})).ok);
    JAGE_CHECK(state_of(s.run("export.platforms", j::Value(j::Object{{"local", j::Value(true)}})).value, "crate") == "installed");
    ed::McpServer mcp(s, ed::ToolSurface::Full, {{p::join(dir, "home")}, {dir}}), reads_only(s, ed::ToolSurface::Full, {{}, {dir}});
    const std::string tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(tools.find("\"name\":\"export.platforms\"") != std::string::npos && tools.find("\"name\":\"export.install\"") != std::string::npos && tools.find("\"name\":\"export.remove\"") != std::string::npos);
    const std::string called = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"export.platforms","arguments":{"local":true}}})");
    JAGE_CHECK(called.find("installed") != std::string::npos && called.find("crate") != std::string::npos && called.find("\"isError\":true") == std::string::npos);
    JAGE_CHECK(s.run("export.remove", j::Value(j::Object{{"platform", j::Value("crate")}})).ok && !s.run("export.remove", j::Value(j::Object{{"platform", j::Value("crate")}})).ok);
    // jage doctor's twins: crate's missing runtime is a runnable finding, and doctor.fix installs it from the configured feeds
    const auto crate_finding = [](const j::Value& v) -> const j::Value* {
        const j::Value* list = v.find("findings");
        if (list == nullptr || list->type() != j::Type::Array) return nullptr;
        for (const j::Value& f : list->as_array()) if (f.find("id") != nullptr && f.find("id")->as_string() == "exports.crate") return &f;
        return nullptr;
    };
    const ed::CommandResult checked = s.run("doctor.run", j::Value(j::Object{{"platforms", j::Value(j::Array{j::Value("crate")})}}));
    const j::Value* missing = checked.ok ? crate_finding(checked.value) : nullptr;
    JAGE_CHECK(missing != nullptr && missing->find("severity")->as_string() == "warning" && missing->find("runnable")->type() == j::Type::Bool && missing->find("runnable")->as_bool());
    JAGE_CHECK(!s.run("doctor.fix", j::Value(j::Object{{"finding", j::Value("install.engine")}})).ok);
    const std::string fix_call = R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"doctor.fix","arguments":{"finding":"exports.crate","platforms":["crate"]}}})";
    const std::string refused_fix = reads_only.handle(fix_call);
    if (refused_fix.find("start it with --allow ") == std::string::npos) std::printf("    %s\n", refused_fix.c_str());
    JAGE_CHECK(refused_fix.find("\"isError\":true") != std::string::npos && refused_fix.find("start it with --allow ") != std::string::npos);
    const std::string fixed = mcp.handle(fix_call);
    if (fixed.find("\"isError\":true") != std::string::npos) std::printf("    %s\n", fixed.c_str());
    JAGE_CHECK(fixed.find("installed the export package crate") != std::string::npos && fixed.find("\"isError\":true") == std::string::npos);
    const ed::CommandResult rechecked = s.run("doctor.run", j::Value(j::Object{{"platforms", j::Value(j::Array{j::Value("crate")})}}));
    const j::Value* now = crate_finding(rechecked.value);
    JAGE_CHECK(now != nullptr && now->find("severity")->as_string() == "ok" && s.run("export.remove", j::Value(j::Object{{"platform", j::Value("crate")}})).ok);
    // the vendor's kept key is removed through the same command, as jage export remove --key does
    JAGE_CHECK(b::export_key_held({}, "nda:acme") && s.run("export.remove", j::Value(j::Object{{"key", j::Value("nda:acme")}})).ok && !b::export_key_held({}, "nda:acme"));
    // the CLI twin reads the same feeds and states (the invented platforms are this process's, so jage lists them as a feed offers them)
    p::ProcessResult out;
    const std::vector<std::string_view> args{"export", "available", "--json"};
    j::Value cli;
    j::ParseError perr;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, out) && j::parse(out.stdout_text, cli, perr));
    JAGE_CHECK(state_of(cli, "crate") == "available" && state_of(cli, "kiln") == "needs-licence");
    // an install from the configured feeds stops at a feed that refuses: a changed copy of the public feed first, the real one after it
    const std::string tampered = p::join(dir, "feeds/tampered");
    JAGE_CHECK(p::create_directories(tampered));
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(pub, files));
    for (const p::FileInfo& fi : files) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(pub, fi.name), bytes) && p::write_file(p::join(tampered, fi.name), bytes));
    }
    std::string index_text;
    JAGE_CHECK(p::read_text(p::join(tampered, "index.json"), index_text) && p::write_text(p::join(tampered, "index.json"), index_text + " "));
    std::vector<b::FeedSource> configured;
    JAGE_CHECK(b::read_feed_sources({}, configured, error));
    for (const b::FeedSource& c : configured) JAGE_CHECK(b::remove_feed_source({}, c.name, error));
    b::FeedSource first, second;
    first.name = "first";
    first.location = tampered;
    second.name = "second";
    second.location = pub;
    JAGE_CHECK(b::add_feed_source({}, first, error) && b::add_feed_source({}, second, error));
    const ed::CommandResult stopped = s.run("export.install", j::Value(j::Object{{"platform", j::Value("crate")}}));
    JAGE_CHECK(!stopped.ok && stopped.error.find("no other is asked") != std::string::npos && b::list_exports({}, installed, problems, error) && installed.empty());
    JAGE_CHECK(b::remove_feed_source({}, "first", error));
    // a listing with a problem fails as jage export available exits 1 without --json, and still answers its rows, through MCP too
    b::FeedSource gone;
    gone.name = "gone";
    gone.location = p::join(dir, "feeds/gone");
    JAGE_CHECK(p::create_directories(gone.location) && b::add_feed_source({}, gone, error) && p::remove_directory(gone.location));
    const ed::CommandResult troubled = s.run("export.platforms", j::Value(j::Object{}));
    JAGE_CHECK(!troubled.ok && state_of(troubled.value, "crate") == "available" && troubled.error.find("gone") != std::string::npos);
    const std::string answered = mcp.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"export.platforms","arguments":{}}})");
    JAGE_CHECK(answered.find("\"isError\":true") != std::string::npos && answered.find("available") != std::string::npos);
    stop = true;
    thread.join();
    b::unregister_exporter("crate");
    b::unregister_exporter("kiln");
    b::unregister_exporter("vat");
    (void)p::remove_directory(dir);
}

JAGE_TEST(panels, the_build_panel_builds_an_installed_plugins_platform_with_its_options_lists_packages_without_a_project_and_shows_what_failed) {
    const jage::test::TempDir dir_tmp_2("build-panel-plugin", false);
    const std::string& dir = dir_tmp_2.path();
    const EnvVar home("JAGE_EXPORT_HOME", p::join(dir, "home"));
    const std::string host = b::host_platform(), runtime = p::join(dir, "runtime"), plugin = p::join(dir, "plugin");
    // the parcel platform's package with its exporter plug-in, installed; nothing registers its exporter in this process
    JAGE_CHECK(p::create_directories(p::join(runtime, "shaders")) && p::create_directories(plugin));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"parcel\", \"commit\": \"" + b::engine_commit_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player of parcel") && p::write_text(p::join(runtime, "shaders/common.slang"), "// shader\n") && p::write_text(p::join(runtime, "shaders-list.txt"), "common\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "parcel", "entries": [{"name": "Parcel SDK", "feature": "", "text": "parcel licence\n"}]})"));
    std::vector<std::uint8_t> module;
    JAGE_CHECK(p::read_file(JAGE_TEST_PARCEL_PLUGIN, module) && p::write_file(p::join(plugin, std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN))), module));
    JAGE_CHECK(p::write_text(p::join(plugin, "parcel.json"), R"({"format": "jage-exporter-plugin", "interface": 1, "platform": "parcel", "display_name": "Parcel", "family": "console", "modules": {")" + host + R"(": ")" +
                                                                 std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN)) + R"("}, "tools": [{"name": "Parcel sealer", "version": "7", "purpose": "seals the image"}]})"));
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.signing_key = dev_seed("public");
    po.out = p::join(dir, "parcel.jageexport");
    po.exporter = p::join(plugin, "parcel.json");
    b::ExportPackResult packed;
    std::string error;
    JAGE_CHECK(b::pack_export(po, packed, error));
    b::ExportInstallOptions io;
    io.from = packed.archive;
    b::InstalledExport x;
    JAGE_CHECK(b::install_export(io, x, error) && b::find_exporter("parcel") == nullptr);

    // without a project the panel still lists the packages
    ed::Session bare;
    bare.autosave_enabled = false;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    panel->build(bare, doc->root());
    JAGE_CHECK(text_of(doc->root(), "export-state-parcel").starts_with("installed, public"));

    const std::string root = p::join(dir, "project");
    JAGE_CHECK(jage::scene::Project::create(root, "panel", error));
    const std::string project_path = p::join(root, "project.json");
    std::string project_text;
    j::Value project;
    j::ParseError parse_error;
    JAGE_CHECK(p::read_text(project_path, project_text) && j::parse(project_text, project, parse_error));
    project.set("stores", j::Value(j::Object{{"steam", j::Value(j::Object{})}, {"epic", j::Value(j::Object{})}}));
    JAGE_CHECK(p::write_text(project_path, j::write(project)));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    panel = ed::make_panel("build");
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    rebuild();
    // the installed plug-in's platform is a choice of the platform list, and chosen it shows its exporter's option
    jage::ui::Element* choice = doc->root().find("build-platform");
    JAGE_CHECK(choice != nullptr);
    if (choice == nullptr) return;
    const std::string choices = choice->attribute("choices");
    JAGE_CHECK(choices.find("parcel") != std::string::npos);
    std::size_t index = 0;
    for (std::size_t at = 0, i = 0; at <= choices.size(); ++i) {
        const std::size_t comma = std::min(choices.find(',', at), choices.size());
        if (choices.substr(at, comma - at) == "parcel") index = i;
        at = comma + 1;
    }
    choice->set_selected_index(index);
    choice->on_change(*choice);
    rebuild();
    jage::ui::Element* store = doc->root().find("build-storefront");
    JAGE_CHECK(store != nullptr && store->attribute("choices") == "steam,epic");
    if (store == nullptr) return;
    store->set_selected_index(1);
    store->on_change(*store);
    // Build without the option the plug-in needs: its refusal stays on the panel
    click(doc->root(), "build-run");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-action-error").find("needs --label") != std::string::npos);
    jage::ui::Element* label = doc->root().find("build-option-label");
    JAGE_CHECK(label != nullptr && label->on_text_changed);
    if (label == nullptr || !label->on_text_changed) return;
    label->set_text("panel");
    label->on_text_changed(*label);
    click(doc->root(), "build-run");
    rebuild();
    std::string image;
    if (doc->root().find("build-action-error") != nullptr) std::printf("    %s\n", text_of(doc->root(), "build-action-error").c_str());
    JAGE_CHECK(doc->root().find("build-action-error") == nullptr && p::read_text(p::join(root, "builds/parcel/epic/parcel.img"), image) && image.starts_with("panel\n"));
    JAGE_CHECK(doc->root().find("build-result") != nullptr && text_of(doc->root(), "build-result-text").find("Built parcel") != std::string::npos);
    JAGE_CHECK(doc->root().find("build-open-output") != nullptr);
    std::string manifest;
    j::Value layout;
    JAGE_CHECK(p::read_text(p::join(root, "builds/parcel/epic/image/data/manifest.json"), manifest) && j::parse(manifest, layout, parse_error));
    JAGE_CHECK(layout.find("identity") != nullptr && layout.find("identity")->find("storefront") != nullptr &&
               layout.find("identity")->find("storefront")->as_string() == "epic");
    // the twin takes the options by name and refuses one the exporter does not have
    JAGE_CHECK(!s.run("build.run", j::Value(j::Object{{"platform", j::Value("parcel")}, {"options", j::Value(j::Object{{"colour", j::Value("red")}})}})).ok);
    // the answer names the native libraries placed beside the player, none for a project without the setting
    const ed::CommandResult built = s.run("build.run", j::Value(j::Object{{"storefront", j::Value("steam")}, {"platform", j::Value("parcel")}, {"options", j::Value(j::Object{{"label", j::Value("twin")}})}}));
    JAGE_CHECK(p::read_text(p::join(root, "builds/parcel/steam/parcel.img"), image) && image.starts_with("twin\n"));
    JAGE_CHECK(p::read_text(p::join(root, "builds/parcel/epic/parcel.img"), image) && image.starts_with("panel\n"));
    const j::Value* native = built.ok ? built.value.find("native_libraries") : nullptr;
    JAGE_CHECK(native != nullptr && native->type() == j::Type::Array && native->as_array().empty());
    // and the NativeAOT key with its input lines, as jage build --json reports them: none for a project without C#
    const j::Value* key = built.ok ? built.value.find("native_key") : nullptr;
    const j::Value* inputs = built.ok ? built.value.find("native_inputs") : nullptr;
    JAGE_CHECK(key != nullptr && key->type() == j::Type::String && key->as_string().empty() && inputs != nullptr && inputs->type() == j::Type::Array && inputs->as_array().empty());
    // and the player's stored symbols as runtime_symbols, none for a runtime without them
    const j::Value* runtime_symbols = built.ok ? built.value.find("runtime_symbols") : nullptr;
    JAGE_CHECK(runtime_symbols != nullptr && runtime_symbols->type() == j::Type::Array && runtime_symbols->as_array().empty());
    (void)p::remove_directory(dir);
}

// A layout refused for a source the manifest does not list offers "List new sources" (asset.scan); another layout error offers nothing
JAGE_TEST(panels, a_csharp_game_for_another_system_is_a_test_build_and_the_panel_says_why) {
    const jage::test::TempDir tmp("panel-test-build", false);
    const std::string root = p::join(tmp.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "panel", error) && p::create_directories(p::join(root, "source")) && p::write_text(p::join(root, "source/Game.cs"), "class Game {}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    for (const char* target : {"macos", "windows", "linux"}) {
        auto doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        jage::ui::Element* choice = doc->root().find("build-platform");
        JAGE_CHECK(choice != nullptr);
        if (choice == nullptr) return;
        const std::string before = choice->attribute("choices").substr(0, choice->attribute("choices").find(target));
        choice->set_selected_index(static_cast<std::size_t>(std::count(before.begin(), before.end(), ',')));
        choice->on_change(*choice);
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        const jage::ui::Element* test = doc->root().find("build-test");
        // Linux links on macOS too; the others on their own system
        const bool released = target == b::host_platform() || (target == std::string_view("linux") && b::host_platform() == std::string_view("macos"));
        JAGE_CHECK(test != nullptr && test->checked() == (!released || !b::native_linker_missing(target, root).empty()) && test->enabled() == released);
        JAGE_CHECK(released ? doc->root().find("build-host") == nullptr : text_of(doc->root(), "build-host").find("build it on") != std::string::npos);
    }
}

// The developer's choice for Windows 10 stands in the Windows part with one line for its state; the switch writes the project's setting.
JAGE_TEST(panels, the_build_panel_shows_the_choice_for_windows_10) {
    const jage::test::TempDir tmp("panel-windows-10", false);
    const std::string root = p::join(tmp.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "panel", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto shown = [&](std::string_view platform) {
        panel->build(s, doc->root());
        jage::ui::Element* choice = doc->root().find("build-platform");
        const std::string choices = choice->attribute("choices"), before = choices.substr(0, choices.find(platform));
        choice->set_selected_index(static_cast<std::size_t>(std::count(before.begin(), before.end(), ',')));
        choice->on_change(*choice);
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        return doc->root().find("build-windows-10");
    };
    JAGE_CHECK(shown("macos") == nullptr && doc->root().find("build-windows-10-state") == nullptr);
    jage::ui::Element* toggle = shown("windows");
    JAGE_CHECK(toggle != nullptr && !toggle->checked() && doc->root().find("build-option-windows-10") == nullptr);
    if (toggle == nullptr) return;
    JAGE_CHECK(text_of(doc->root(), "build-windows-10-state") == "Runs on Windows 11. No file of Microsoft in the game.");
    toggle->set_checked(true);
    toggle->on_change(*toggle);
    const j::Value* player = s.project()->settings().find("player");
    JAGE_CHECK(player != nullptr && player->find("windows_10") != nullptr && player->find("windows_10")->as_bool());
    toggle = shown("windows");
    JAGE_CHECK(toggle != nullptr && toggle->checked() && text_of(doc->root(), "build-windows-10-state") == "Also runs on Windows 10 from version 1909. The game carries Microsoft's D3D12Core.dll; its line goes into your store's terms.");
    JAGE_CHECK(s.run("app.set", j::Value(j::Object{{"field", j::Value("windows_10")}, {"value", j::Value("false")}})).ok && !shown("windows")->checked());
}

JAGE_TEST(panels, the_build_panel_offers_the_listing_for_a_refusal_only) {
    const jage::test::TempDir dir_tmp("build-panel-listing", false);
    const std::string root = p::join(dir_tmp.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "panel", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")) && p::write_text(p::join(root, "assets/docs/note.json"), "{\"n\": 1}"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    panel->dirty = true;
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-layout-error").find("docs/note.json") != std::string::npos && doc->root().find("build-list-sources") != nullptr && doc->root().find("build-packs") == nullptr);
    click(doc->root(), "build-list-sources");
    rebuild();
    JAGE_CHECK(doc->root().find("build-packs") != nullptr && doc->root().find("build-list-sources") == nullptr && doc->root().find("build-layout-error") == nullptr);
    std::string listed;
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), listed) && listed.find("docs/note.json") != std::string::npos);
    // Bug: in a window the listing runs beside the frames, and the layout was read again before it was done: the refusal stayed
    JAGE_CHECK(p::write_text(p::join(root, "assets/docs/second.json"), "{\"n\": 2}"));
    click(doc->root(), "build-refresh");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-layout-error").find("docs/second.json") != std::string::npos && doc->root().find("build-list-sources") != nullptr);
    jage::jobs::start();
    s.frame_loop = s.open_world_in_background = true;
    click(doc->root(), "build-list-sources");
    rebuild();
    JAGE_CHECK(doc->root().find("build-list-sources") != nullptr && !doc->root().find("build-list-sources")->enabled());
    const jage::test::HangDeadline wait(60);
    while (wait.open() && doc->root().find("build-packs") == nullptr) {
        s.tick(1.0f / 60.0f);
        panel->tick(s, doc->root(), 1.0f / 60.0f);
        rebuild();
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(doc->root().find("build-packs") != nullptr && doc->root().find("build-list-sources") == nullptr && doc->root().find("build-layout-error") == nullptr);
    s.frame_loop = s.open_world_in_background = false;
    jage::jobs::stop();
    // a broken packs.json is an error of its own: its text, no listing
    JAGE_CHECK(p::write_text(p::join(root, "packs.json"), "{ not json"));
    click(doc->root(), "build-refresh");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-layout-error").starts_with("packs.json") && doc->root().find("build-list-sources") == nullptr);
    s.shutdown();
}

namespace {
std::string menu_entry(const std::string& choices, std::size_t index) {
    std::string_view rest = choices, text;
    std::string scratch;
    for (std::size_t i = 0; jage::ui::next_choice(rest, text, scratch); ++i) if (i == index) return std::string(text);
    return {};
}
}  // namespace

JAGE_TEST(panels, the_build_panels_device_menu_lists_the_stand_in_adbs_devices_and_a_module_refusal_shows_its_fix) {
    const jage::test::TempDir tmp("build-panel-devices");
    const std::string sdk = tmp.child("sdk"), adb = p::join(sdk, b::host_platform() == "windows" ? "platform-tools/adb.exe" : "platform-tools/adb");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_ADB, bytes) && p::create_directories(p::parent_path(adb)) && p::write_file(adb, bytes) && p::set_executable(adb));
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", sdk), serial("ANDROID_SERIAL", ""), scenario("JAGE_STANDIN_ADB_SCENARIO", "devices"),
        transcript("JAGE_STANDIN_ADB_TRANSCRIPT", JAGE_ADB_TRANSCRIPT), calls("JAGE_STANDIN_ADB_CALLS", tmp.child("calls.txt"));
    // adb's server is the stand-in's, on a port of this test
    p::TcpListener probe;
    JAGE_CHECK(p::net_init() && probe.listen("127.0.0.1", 0) && p::create_directories(tmp.child("server")));
    const EnvVar server("JAGE_STANDIN_ADB_SERVER", tmp.child("server")), port("ANDROID_ADB_SERVER_PORT", std::to_string(probe.port())), socket("ADB_SERVER_SOCKET", ""), address("ANDROID_ADB_SERVER_ADDRESS", "");
    probe.close();
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "devices", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    s.build_and_run = j::Value(j::Object{{"platform", j::Value("android")}});
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    panel->dirty = true;
    rebuild();
    // an open panel starts no adb server, which would open every device that is plugged in: it offers the button that does
    const auto adb_calls = [&] { std::string text; (void)p::read_text(tmp.child("calls.txt"), text); return text; };
    const auto offers_the_read = [&](int seconds) {
        const jage::test::HangDeadline until(seconds);
        while (doc->root().find("build-read-devices") == nullptr && until.open()) {
            panel->tick(s, doc->root(), 0.0f);
            rebuild();
            p::sleep_ns(20'000'000);
        }
        return doc->root().find("build-read-devices") != nullptr;
    };
    JAGE_CHECK(offers_the_read(30) && adb_calls().empty() && !p::exists(p::join(tmp.child("server"), "server.pid")));
    click(doc->root(), "build-read-devices");
    rebuild();
    // the list arrives from the panel's worker; until then the menu says it reads
    const auto menu = [&] {
        const jage::ui::Element* e = doc->root().find("build-device");
        return e == nullptr ? std::string() : e->attribute("choices");
    };
    const jage::test::HangDeadline wait(30);
    while (menu().empty() && wait.open()) {
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    const std::string choices = menu();
    JAGE_CHECK(choices.find("Pixel 8a R5CX") != std::string::npos && choices.find("Lenovo TB311FU TB311") != std::string::npos);
    if (choices.empty()) std::printf("    %s\n", text_of(doc->root(), "build-device").c_str());
    // several devices and none chosen: the panel chooses none and has spoken to none; the one a person chooses is asked, no other
    JAGE_CHECK(choices.starts_with("Choose a device,Pixel 8a R5CX,") && doc->root().find("build-device")->selected_index() == 0 && adb_calls().find("-s ") == std::string::npos);
    jage::ui::Element* device_menu = doc->root().find("build-device");
    device_menu->set_selected_index(1);
    device_menu->on_change(*device_menu);
    const jage::test::HangDeadline asked(30);
    while (adb_calls().find("-s R5CX shell getprop ro.product.cpu.abilist") == std::string::npos && asked.open()) {
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    JAGE_CHECK(adb_calls().find("-s R5CX shell getprop ro.build.version.sdk") != std::string::npos && adb_calls().find("-s TB311") == std::string::npos && adb_calls().find("-s OLD24") == std::string::npos);
    // Build & Run asks for a device no build of this person went to, and without a yes nothing starts
    p::clear_dialog_answers();
    click(doc->root(), "build-and-run");
    JAGE_CHECK(p::last_dialog().text.starts_with("Install and start this project on Pixel 8a (R5CX)?") && p::last_dialog().default_answer == p::MessageResult::No && s.operations().list().empty());
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    // no Android tools in this home and no SDK: Build & Run stops at the module's check and shows the fix
    JAGE_CHECK(p::set_env("ANDROID_HOME", ""));
    click(doc->root(), "build-and-run");
    rebuild();
    JAGE_CHECK(!text_of(doc->root(), "build-action-error").empty() && s.operations().list().empty());
    const auto new_panel = [&](const char* named, const char* server_socket = "") {
        panel.reset();  // its reading thread ends before the environment changes
        JAGE_CHECK(p::set_env("ANDROID_HOME", sdk) && p::set_env("ANDROID_SERIAL", named) && p::set_env("ADB_SERVER_SOCKET", server_socket));
        panel = ed::make_panel("build");
        panel->dirty = true;
        rebuild();
    };
    const auto shown_first = [&](const char* named) {
        new_panel(named);
        const jage::test::HangDeadline read(30);
        while (menu().empty() && read.open()) {
            panel->tick(s, doc->root(), 0.0f);
            rebuild();
            p::sleep_ns(20'000'000);
        }
        const jage::ui::Element* e = doc->root().find("build-device");
        return e == nullptr || menu().empty() ? std::string("no menu") : menu_entry(menu(), e->selected_index());
    };
    // the device a project remembers is shown; it is spoken to when this person said yes to it, else once a person chooses it in this menu
    const auto remembers = [](const char* id) { return j::Value(j::Object{{"platform", j::Value("android")}, {"device", j::Value(id)}}); };
    const auto spoken_to = [&](const std::string& id) {
        const std::string text = adb_calls(), words = "-s " + id + " shell getprop ro.product.cpu.abilist";
        std::size_t n = 0;
        for (std::size_t at = text.find(words); at != std::string::npos; at = text.find(words, at + 1)) ++n;
        return n;
    };
    const std::size_t before = spoken_to("R5CX");
    s.build_and_run = remembers("R5CX");
    JAGE_CHECK(b::device_taken("android", "R5CX") && shown_first("") == "Pixel 8a R5CX" && spoken_to("R5CX") == before + 1);
    s.build_and_run = remembers("TB311");
    JAGE_CHECK(!b::device_taken("android", "TB311") && shown_first("") == "Lenovo TB311FU TB311" && adb_calls().find("-s TB311") == std::string::npos);
    device_menu = doc->root().find("build-device");
    if (device_menu == nullptr || device_menu->on_change == nullptr) return;
    device_menu->on_change(*device_menu);
    const jage::test::HangDeadline chosen(30);
    while (spoken_to("TB311") == 0 && chosen.open()) {
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    JAGE_CHECK(spoken_to("TB311") == 1 && !b::device_taken("android", "TB311"));
    s.build_and_run = j::Value(j::Object{{"platform", j::Value("android")}});
    // where the panel's own look cannot tell the server, the list a person asked for stays
    new_panel("", "localfilesystem:elsewhere");
    JAGE_CHECK(offers_the_read(30));
    click(doc->root(), "build-read-devices");
    rebuild();
    const jage::test::HangDeadline listed(30);
    std::int64_t from = p::monotonic_ns();
    while (p::monotonic_ns() - from < 3'000'000'000 && listed.open()) {  // longer than the 2 s between two looks
        if (menu().empty()) from = p::monotonic_ns();
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    JAGE_CHECK(menu().starts_with("Choose a device,Pixel 8a R5CX,") && doc->root().find("build-read-devices") == nullptr);
    // ANDROID_SERIAL's device is the one a build takes, so a panel in which nobody chose shows it, connected or not
    JAGE_CHECK(shown_first("TB311") == "Lenovo TB311FU TB311");
    JAGE_CHECK(shown_first("GONE-HOME") == "GONE-HOME (not connected)");
    // the server ends: the panel offers the read again and starts none; the one a person asked for was the only one
    JAGE_CHECK(p::write_text(p::join(tmp.child("server"), "stop"), "stop") && offers_the_read(60));
    std::string starts;
    JAGE_CHECK(p::read_text(p::join(tmp.child("server"), "starts"), starts) && std::count(starts.begin(), starts.end(), '\n') == 1);
    panel.reset();
    s.shutdown();
}

JAGE_TEST(panels, the_build_panel_keeps_each_platforms_fields_and_build_and_run_reaches_the_launch_on_the_stand_in_ios_device) {
    const jage::test::TempDir tmp("build-panel-ios");
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", ""), build_args("JAGE_STANDIN_IOS_BUILD_ARGS", tmp.child("build-args.txt"));
    const xcrun_fixture::StandinXcrun xcrun(tmp, "standin-devicectl-devices.json");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "signing", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    // the last Build & Run of each platform: Android's device, iOS's fields with a name the exporter no longer declares
    const j::Value ios_options(j::Object{{"identity", j::Value("Apple Development: Fixture Person (AB12CD34EF)")}, {"provisioning-profile", j::Value("/profiles/tideline.mobileprovision")},
                                         {"team", j::Value("AB12CD34EF")}, {"retired", j::Value("x")}});
    const j::Value android_run(j::Object{{"device", j::Value("R5CX")}, {"options", j::Value(j::Object{})}});
    s.build_and_run = j::Value(j::Object{{"platform", j::Value("android")}, {"device", j::Value("R5CX")}, {"options", j::Value(j::Object{})},
                                         {"platforms", j::Value(j::Object{{"ios", j::Value(j::Object{{"device", j::Value("")}, {"options", ios_options}})}, {"android", android_run}})}});
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    const auto choose = [&](std::string_view name) {
        jage::ui::Element* choice = doc->root().find("build-platform");
        if (choice == nullptr) return;
        const std::string choices = choice->attribute("choices");
        for (std::size_t at = 0, i = 0; at <= choices.size(); ++i) {
            const std::size_t comma = std::min(choices.find(',', at), choices.size());
            if (choices.substr(at, comma - at) == name) choice->set_selected_index(i);
            at = comma + 1;
        }
        choice->on_change(*choice);
        rebuild();
    };
    panel->dirty = true;
    rebuild();
    JAGE_CHECK(doc->root().find("build-option-identity") == nullptr);
    choose("ios");
    JAGE_CHECK(text_of(doc->root(), "build-option-identity") == "Apple Development: Fixture Person (AB12CD34EF)" && text_of(doc->root(), "build-option-team") == "AB12CD34EF");
    JAGE_CHECK(text_of(doc->root(), "build-option-provisioning-profile") == "/profiles/tideline.mobileprovision" && doc->root().find("build-option-retired") == nullptr);
    // a field typed here survives a visit to another platform
    jage::ui::Element* team = doc->root().find("build-option-team");
    JAGE_CHECK(team != nullptr && team->on_text_changed);
    if (team == nullptr || !team->on_text_changed) return;
    team->set_text("ZZ99YY88XX");
    team->on_text_changed(*team);
    choose("android");
    JAGE_CHECK(doc->root().find("build-option-team") == nullptr);
    choose("ios");
    JAGE_CHECK(text_of(doc->root(), "build-option-team") == "ZZ99YY88XX" && text_of(doc->root(), "build-option-identity") == "Apple Development: Fixture Person (AB12CD34EF)");
    // the device menu lists devicectl's iOS devices through the stand-in Xcode; off a Mac it names why
    const jage::test::HangDeadline wait(60);
    while (text_of(doc->root(), "build-device") == "reading devices" && wait.open()) {
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    jage::ui::Element* menu = doc->root().find("build-device");
    if (b::host_platform() != "macos") {
        JAGE_CHECK(text_of(doc->root(), "build-device").find("devicectl, which runs on a Mac with Xcode") != std::string::npos);
        panel.reset();
        s.shutdown();
        return;
    }
    JAGE_CHECK(menu != nullptr && menu->attribute("choices").starts_with("Choose a device,Test iPhone 00008140-000A1B2C3D4E5F60,") && menu->attribute("choices").find("Locked iPhone") != std::string::npos);
    if (menu == nullptr) { std::printf("    %s\n", text_of(doc->root(), "build-device").c_str()); return; }
    // with none chosen Build & Run chooses none, and the command itself refuses an empty name
    s.jage_program = JAGE_STANDIN_IOS_BUILD;
    s.frame_loop = true;
    click(doc->root(), "build-and-run");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-action-error") == "choose a device in the menu first" && s.operations().list().empty());
    const ed::CommandResult unnamed = s.run("build.and-run", j::Value(j::Object{{"platform", j::Value("ios")}, {"device", j::Value("")}}));
    JAGE_CHECK(!unnamed.ok && unnamed.error.find("device is empty: name a device") == 0);
    menu = doc->root().find("build-device");
    menu->set_selected_index(1);
    menu->on_change(*menu);
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    // Build & Run: the stand-in Xcode passes the module's check, the stand-in build takes the panel's arguments, and the iOS exporter installs and launches on the device
    click(doc->root(), "build-and-run");
    rebuild();
    JAGE_CHECK(doc->root().find("build-action-error") == nullptr && s.operations().list().size() == 1);
    if (doc->root().find("build-action-error") != nullptr) std::printf("    %s\n", text_of(doc->root(), "build-action-error").c_str());
    if (s.operations().list().size() != 1) { panel.reset(); s.shutdown(); return; }
    const std::uint64_t id = s.operations().list().front().id;
    p::OperationState o;
    const jage::test::HangDeadline ran(120);
    while (!s.operations().wait(id, 100, o) && ran.open()) {}
    const j::Value* launch = o.result.find("launch");
    JAGE_CHECK(o.stage == p::OperationState::Stage::Succeeded && launch != nullptr && launch->find("launched")->as_bool() && launch->find("exit_line")->as_bool() &&
               launch->find("device")->as_string() == "00008140-000A1B2C3D4E5F60" && launch->find("exit_code")->as_int() == 0);
    if (o.stage != p::OperationState::Stage::Succeeded) std::printf("    %s\n", o.error.c_str());
    std::string args;
    JAGE_CHECK(p::read_text(tmp.child("build-args.txt"), args));
    for (const char* want : {"--platform ios", "--install --launch --device 00008140-000A1B2C3D4E5F60", "--identity Apple Development: Fixture Person (AB12CD34EF)",
                             "--provisioning-profile /profiles/tideline.mobileprovision", "--team ZZ99YY88XX"})
        JAGE_CHECK(args.find(want) != std::string::npos);
    JAGE_CHECK(args.find("retired") == std::string::npos);
    JAGE_CHECK(xcrun.called("devicectl device install app --device=00008140-000A1B2C3D4E5F60") && xcrun.called("devicectl device process launch --console --terminate-existing --device=00008140-000A1B2C3D4E5F60"));
    // the preferences keep iOS's run beside Android's
    const j::Value* kept = s.build_and_run.find("platforms");
    JAGE_CHECK(kept != nullptr && kept->find("android") != nullptr && kept->find("android")->find("device")->as_string() == "R5CX" &&
               kept->find("ios")->find("options")->find("team")->as_string() == "ZZ99YY88XX");
    // the chosen phone is unplugged and one iPad is connected: the menu keeps the phone, and Build & Run stops with its name instead of taking the iPad
    JAGE_CHECK(p::set_env("JAGE_STANDIN_XCRUN_DEVICES", "devicectl-ipad.json"));
    const auto shown = [&] { const jage::ui::Element* e = doc->root().find("build-device"); return e == nullptr ? std::string() : e->attribute("choices"); };
    const jage::test::HangDeadline unplugged(60);
    while (!shown().starts_with("00008140-") && unplugged.open()) {
        panel->tick(s, doc->root(), 0.0f);
        rebuild();
        p::sleep_ns(20'000'000);
    }
    JAGE_CHECK(shown() == "00008140-000A1B2C3D4E5F60 (not connected),Fixture iPad 00008122-000000000000001E" && doc->root().find("build-device")->selected_index() == 0);
    if (!shown().starts_with("00008140-")) std::printf("    %s\n", shown().c_str());
    click(doc->root(), "build-and-run");
    rebuild();
    JAGE_CHECK(s.operations().list().size() == 2);
    const std::uint64_t again = s.operations().latest_id("build");
    const jage::test::HangDeadline refused(120);
    while (!s.operations().wait(again, 100, o) && refused.open()) {}
    JAGE_CHECK(again != id && o.stage == p::OperationState::Stage::Failed && o.error.find("--device 00008140-000A1B2C3D4E5F60 is no connected device (Fixture iPad") != std::string::npos);
    if (o.error.find("is no connected device") == std::string::npos) std::printf("    %s\n", o.error.c_str());
    JAGE_CHECK(!xcrun.called("--device=00008122-000000000000001E"));
    panel.reset();
    s.shutdown();
}

// Bug: a scene named "a,b" made two lines of the boot scene menu, and the lines after it chose another scene
JAGE_TEST(panels, a_scene_with_a_comma_in_its_name_is_one_line_of_the_boot_scene_menu) {
    const jage::test::TempDir tmp("build-panel-comma");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "commas", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    for (const char* name : {"a,b", "c"}) JAGE_CHECK(s.run("scene.new", j::Value(j::Object{{"name", j::Value(name)}})).ok);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    jage::ui::Element* boot = doc.root().find("build-boot");
    JAGE_CHECK(boot != nullptr);
    if (boot == nullptr) return;
    const std::string choices = boot->attribute("choices");
    std::vector<std::string> lines;
    std::string scratch;
    std::string_view rest = choices;
    for (std::string_view text; jage::ui::next_choice(rest, text, scratch);) lines.emplace_back(text);
    std::printf("    boot scene menu: %s, %zu lines\n", choices.c_str(), lines.size());
    JAGE_CHECK(lines == std::vector<std::string>({"main", "a,b", "c"}));
    for (const char* name : {"c", "a,b"}) {
        boot->set_selected_index(static_cast<std::size_t>(std::find(lines.begin(), lines.end(), name) - lines.begin()));
        boot->on_change(*boot);
        for (const char* scene : {"main", "a,b", "c"}) JAGE_CHECK(s.project()->document(scene) != nullptr && s.project()->document(scene)->boot == (std::string_view(scene) == name));
    }
}

JAGE_TEST(panels, build_and_run_asks_once_for_a_device_nobody_chose_and_keeps_it_when_another_one_is_plugged_in) {
    if (b::host_platform() != "macos") return;  // devicectl is a Mac's
    const jage::test::TempDir tmp("build-panel-first");
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", ""), build_args("JAGE_STANDIN_IOS_BUILD_ARGS", tmp.child("build-args.txt"));
    const xcrun_fixture::StandinXcrun xcrun(tmp, "devicectl-ipad.json");
    const std::string root = tmp.child("project"), ipad = "00008122-000000000000001E";
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "first", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const j::Value ios(j::Object{{"platform", j::Value("ios")}});
    s.build_and_run = ios;
    s.jage_program = JAGE_STANDIN_IOS_BUILD;
    s.frame_loop = true;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    const auto shown = [&] { const jage::ui::Element* e = doc->root().find("build-device"); return e == nullptr ? std::string() : e->attribute("choices"); };
    const auto shows = [&](const std::string& first) {
        const jage::test::HangDeadline until(60);
        while (!shown().starts_with(first) && until.open()) {
            panel->tick(s, doc->root(), 0.0f);
            rebuild();
            p::sleep_ns(20'000'000);
        }
        if (!shown().starts_with(first)) std::printf("    %s\n", shown().c_str());
        return shown().starts_with(first) && doc->root().find("build-device")->selected_index() == 0;
    };
    // the newest run, waited for
    const auto ended = [&] {
        p::OperationState o;
        const jage::test::HangDeadline until(120);
        while (!s.operations().wait(s.operations().latest_id("build"), 100, o) && until.open()) {}
        return o;
    };
    panel->dirty = true;
    rebuild();
    // one iPad is connected and nobody opened the menu: Build & Run names it and, without a yes, starts nothing
    JAGE_CHECK(shows("Fixture iPad " + ipad));
    p::clear_dialog_answers();
    click(doc->root(), "build-and-run");
    JAGE_CHECK(p::last_dialog().text.starts_with("Install and start this project on Fixture iPad (" + ipad + ")?") && s.operations().list().empty() && !b::device_taken("ios", ipad));
    JAGE_CHECK(p::last_dialog().default_answer == p::MessageResult::No);  // a Return typed into a script does not install
    // after the yes it installs, and the next run installs without a question: with no answer waiting a question would stop it
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    click(doc->root(), "build-and-run");
    JAGE_CHECK(ended().stage == p::OperationState::Stage::Succeeded && xcrun.called("devicectl device install app --device=" + ipad) && p::dialog_answers_pending() == 0);
    rebuild();
    click(doc->root(), "build-and-run");
    JAGE_CHECK(s.operations().list().size() == 2 && ended().stage == p::OperationState::Stage::Succeeded);
    // the iPad goes and phones come: the panel keeps the iPad, which nobody chose in the menu
    JAGE_CHECK(p::set_env("JAGE_STANDIN_XCRUN_DEVICES", "standin-devicectl-devices.json") && shows(ipad + " (not connected),"));
    panel.reset();
    s.finish_operations();
    // Cmd+B with nothing remembered, for a user who took no device: the build stops before it began, the question names the device, and the yes runs it again
    const EnvVar other("JAGE_EXPORT_HOME", tmp.child("home-of-another"));
    JAGE_CHECK(p::set_env("JAGE_STANDIN_XCRUN_DEVICES", "devicectl-ipad.json"));
    s.build_and_run = ios;
    JAGE_CHECK(s.run("build.and-run", j::Value(j::Object{})).ok);
    p::OperationState o = ended();
    JAGE_CHECK(o.stage == p::OperationState::Stage::Failed && o.error.find("no build of yours went to Fixture iPad (" + ipad + ") yet: name it once with --device " + ipad) != std::string::npos);
    const std::uint64_t refused = o.id;
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    s.finish_operations();
    o = ended();
    JAGE_CHECK(o.id != refused && o.stage == p::OperationState::Stage::Succeeded && b::device_taken("ios", ipad));
    s.finish_operations();
    JAGE_CHECK(s.build_and_run.find("platforms")->find("ios")->find("device")->as_string() == ipad);
    // an agent gets the refusal and no question, with nothing remembered and with a device remembered from before
    const EnvVar third("JAGE_EXPORT_HOME", tmp.child("home-of-a-third"));
    const std::size_t runs = s.operations().list().size();
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    {
        const jage::core::McpCallScope mcp;
        ed::CommandResult r = s.run("build.and-run", j::Value(j::Object{{"wait", j::Value(true)}}));
        JAGE_CHECK(!r.ok && r.error.find("no build of yours went to " + ipad + " yet: name it for this build with --device " + ipad + " or the parameter device; a name given through MCP is not kept") == 0 && s.operations().list().size() == runs);
        s.build_and_run = ios;
        r = s.run("build.and-run", j::Value(j::Object{{"wait", j::Value(true)}}));
        JAGE_CHECK(!r.ok && r.error.find("name it once with --device " + ipad) != std::string::npos && s.operations().list().size() == runs + 1);
    }
    // the device it names gets this build and is not kept
    {
        const jage::core::McpCallScope mcp;
        const EnvVar child("JAGE_MCP_CALLER", "1");  // what a child named jage is started with; this session's program has another name
        const ed::CommandResult r = s.run("build.and-run", j::Value(j::Object{{"device", j::Value(ipad)}, {"wait", j::Value(true)}}));
        JAGE_CHECK(r.ok && s.operations().list().size() == runs + 2 && ended().stage == p::OperationState::Stage::Succeeded);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
    }
    s.finish_operations();
    JAGE_CHECK(p::dialog_answers_pending() == 1 && !b::device_taken("ios", ipad));
    p::clear_dialog_answers();
    // Cmd+B after it asks the person, with the name of the remembered device, and without a yes nothing starts
    ed::CommandResult asked = s.run("build.and-run", j::Value(j::Object{}));
    JAGE_CHECK(!asked.ok && asked.error.find("no build of yours went to Fixture iPad (" + ipad + ") yet: name it once") == 0 && s.operations().list().size() == runs + 2);
    JAGE_CHECK(p::last_dialog().text.starts_with("Install and start this project on Fixture iPad (" + ipad + ")?"));
    // a device remembered by its name is kept by its id
    s.build_and_run = j::Value(j::Object{{"platform", j::Value("ios")}, {"device", j::Value("Fixture iPad")}});
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    asked = s.run("build.and-run", j::Value(j::Object{}));
    JAGE_CHECK(asked.ok && ended().stage == p::OperationState::Stage::Succeeded && b::device_taken("ios", ipad) && !b::device_taken("ios", "Fixture iPad"));
    s.finish_operations();
    // one that is remembered, not connected and without a yes: the panel sends nothing and says why
    s.build_and_run = j::Value(j::Object{{"platform", j::Value("ios")}, {"device", j::Value("GONE")}});
    panel = ed::make_panel("build");
    panel->dirty = true;
    rebuild();
    JAGE_CHECK(shows("GONE (not connected),"));
    const std::size_t all = s.operations().list().size();
    click(doc->root(), "build-and-run");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-action-error").starts_with("GONE is not connected") && s.operations().list().size() == all);
    panel.reset();
    s.shutdown();
}

// no name fetches what the engine lacks; a name fetches that part, a held one too, since that mends a damaged one
JAGE_TEST(commands, install_engine_parts_takes_the_named_parts_also_a_held_one_and_without_names_the_lacking_ones) {
    const jage::build::EnginePart parts[] = {{"aot", 40, 90, false}, {"dotnet", 100, 300, true}, {"fonts-cjk", 12, 20, false}};
    using Names = std::vector<std::string>;
    jage::editor::PartChoice c;
    std::string error;
    JAGE_CHECK(jage::editor::choose_parts(parts, {}, c, error) && c.names == Names({"aot", "fonts-cjk"}) && c.download == 52);
    JAGE_CHECK(jage::editor::choose_parts(parts, {"dotnet"}, c, error) && c.names == Names({"dotnet"}) && c.download == 100);
    JAGE_CHECK(jage::editor::choose_parts(parts, {"fonts-cjk", "dotnet", "dotnet"}, c, error) && c.names == Names({"dotnet", "fonts-cjk"}) && c.download == 112);
    JAGE_CHECK(!jage::editor::choose_parts(parts, {"aot", "nothing"}, c, error) && error.find("no part nothing") != std::string::npos);
    JAGE_CHECK(!jage::editor::choose_parts(std::span(parts).subspan(1, 1), {}, c, error) && error.find("one named in names is fetched again") != std::string::npos);
}

JAGE_TEST(commands, an_operation_runs_jage_with_progress_and_operation_list_wait_and_cancel_follow_it) {
    jage::test::TempDir dir("editor-operations");
    const EnvVar home("JAGE_EXPORT_HOME", p::join(dir.path(), "home"));
    ed::Session s;
    s.autosave_enabled = false;
    const p::OperationDesc refused{"Install linux", p::ProgramClass::Engine, JAGE_CLI_BINARY, {"export", "install", "linux", "--from", p::join(dir.path(), "no-feed")}, "engine"};
    // without a frame loop the command waits, as under jage edit, and the child's last record is its answer
    const ed::CommandResult r = ed::start_operation(s, refused, false);
    JAGE_CHECK(!r.ok && r.error.starts_with("export install failed: ") && r.value.find("stage") != nullptr && r.value.find("stage")->as_string() == "failed");
    const ed::CommandResult listed = s.run("operation.list");
    const j::Value* list = listed.value.find("operations");
    JAGE_CHECK(listed.ok && list != nullptr && list->as_array().size() == 1 && list->as_array()[0].find("title")->as_string() == "Install linux");
    // with a frame loop it returns the id at once, and operation.wait the same answer
    s.frame_loop = true;
    const ed::CommandResult started = ed::start_operation(s, refused, false);
    const j::Value* id = started.value.find("operation");
    JAGE_CHECK(started.ok && id != nullptr);
    if (id == nullptr) return;
    const j::Value by_id(j::Object{{"id", *id}});
    const ed::CommandResult waited = s.run("operation.wait", by_id);
    JAGE_CHECK(!waited.ok && waited.error == r.error);
    JAGE_CHECK(!s.run("operation.cancel", by_id).ok);
    JAGE_CHECK(!s.run("operation.wait", j::Value(j::Object{{"id", j::Value(std::uint64_t{99})}})).ok);
}

// operation.cancel of a running operation answers ok with the cancelled state, by the command as by its MCP and jage edit twins.
JAGE_TEST(commands, operation_cancel_of_a_running_operation_answers_ok_with_the_cancelled_state) {
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    const p::OperationDesc hold{"Install engine 9", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "build"};
    const ed::CommandResult started = ed::start_operation(s, hold, false);
    const j::Value* id = started.value.find("operation");
    JAGE_CHECK(started.ok && id != nullptr);
    if (id == nullptr) return;
    const j::Value by_id(j::Object{{"id", *id}});
    // the child is holding once its step arrived
    p::OperationState o;
    for (int i = 0; i < 300 && o.step.empty(); ++i) (void)s.operations().wait(id->as_uint(), 100, o);
    JAGE_CHECK(o.step == "unpack");
    const ed::CommandResult cancelled = s.run("operation.cancel", by_id);
    const j::Value* stage = cancelled.value.find("stage");
    JAGE_CHECK(cancelled.ok && cancelled.error.empty() && stage != nullptr && stage->as_string() == "cancelled");
    JAGE_CHECK(!s.run("operation.wait", by_id).ok);
}

// Bug: a quit while Play compiled left the operation to the static destructors, where its reader thread aborted the process
JAGE_TEST(commands, a_shutdown_ends_the_running_operation_with_its_child) {
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    const ed::CommandResult started = ed::start_operation(s, p::OperationDesc{"Compile the game", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "play"}, false);
    JAGE_CHECK(started.ok && s.operations().running("play"));
    s.shutdown();
    JAGE_CHECK(!s.operations().running("play") && s.operations().list().empty());
}

// A project, an editor session on it and the project lock held as a jage package change in another process would hold it.
struct LockedGame {
    jage::test::TempDir dir;
    std::string game, lock_file;
    ed::Session s;
    p::FileLock other;
    explicit LockedGame(const char* tag, const std::string& name = "game") : dir(tag, false), game(p::join(dir.path(), name)), lock_file(p::join(game, std::string(jage::scene::kProjectLockFile))) {
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(game, error));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(lock_file))));
        hold();
    }
    void hold() { JAGE_CHECK(other.acquire(lock_file) && other.write_note("jage package add, process 4242")); }
    [[nodiscard]] std::string text() const {
        std::string out;
        return p::read_text(p::join(game, "project.json"), out) ? out : std::string();
    }
    [[nodiscard]] bool logged(std::string_view part) const {
        return std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(part) != std::string::npos; });
    }
};
j::Value app_field(std::string_view field, std::string_view value) { return j::Value(j::Object{{"field", j::Value(std::string(field))}, {"value", j::Value(std::string(value))}}); }
std::string save_state(const ed::CommandResult& r) {
    const j::Value* save = r.value.find("save");
    if (save == nullptr || save->find("queued") == nullptr || !save->find("queued")->as_bool()) return {};
    return save->find("state") != nullptr ? save->find("state")->as_string() : std::string("queued");
}

// An editor save and a jage package change of one project.json: the save waits for the project lock off the frame thread, says so and loses no member.
JAGE_TEST(commands, a_save_of_project_json_waits_for_the_project_lock_and_keeps_the_other_writers_change) {
    LockedGame g("editor-project-lock");
    ed::Session& s = g.s;
    std::string error;
    // without a frame loop (jage edit, the MCP server) the save is refused naming the holder, as a command-line writer's is
    const ed::CommandResult refused = s.run("app.set", app_field("company_name", "Refused Company"));
    JAGE_CHECK(!refused.ok && refused.error.find("another writer of the project runs on " + g.game + ": jage package add, process 4242") != std::string::npos);
    // with a frame loop the command answers at once with the queued state; the console and the background list say it
    s.frame_loop = true;
    const std::string waiting = "saving project.json, waiting for jage package add, process 4242";
    const ed::CommandResult queued = s.run("app.set", app_field("company_name", "Silent Future"));
    JAGE_CHECK(queued.ok && save_state(queued) == waiting && s.project_save_state() == waiting && g.logged(waiting));
    const auto jobs = s.background();
    JAGE_CHECK(jobs.size() == 1 && jobs[0].key == "project-save" && jobs[0].title == waiting);
    // a later change joins the queued save; splash.set and scene.new say the same
    JAGE_CHECK(save_state(s.run("app.set", app_field("version", "2.5"))) == waiting);
    JAGE_CHECK(save_state(s.run("splash.set", j::Value(j::Object{{"field", j::Value("style")}, {"value", j::Value("DarkOnLight")}}))) == waiting);
    JAGE_CHECK(save_state(s.run("scene.new", j::Value(j::Object{{"name", j::Value("second")}}))) == waiting);
    JAGE_CHECK(g.text().find("Silent Future") == std::string::npos);
    // the other writer writes its row and lets go; the queued save takes the lock then, writes every change and keeps the row
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(j::parse(g.text(), doc, pe));
    doc.set("dependencies", j::Value(j::Array{j::Value(j::Object{{"name", j::Value("kit")}, {"path", j::Value("../kit")}})}));
    JAGE_CHECK(p::write_text(p::join(g.game, "project.json"), j::write(doc) + "\n"));
    g.other.release();
    s.finish_background();
    const std::string saved = g.text();
    JAGE_CHECK(saved.find("Silent Future") != std::string::npos && saved.find("2.5") != std::string::npos && saved.find("DarkOnLight") != std::string::npos &&
               saved.find("\"second\"") != std::string::npos && saved.find("../kit") != std::string::npos);
    JAGE_CHECK(s.background().empty() && s.project_save_state().empty() && !g.logged("was not saved"));
    // with the lock free a save writes at once and says it is not queued
    const ed::CommandResult direct = s.run("app.set", app_field("company_name", "Silent Future 2"));
    JAGE_CHECK(direct.ok && save_state(direct).empty() && direct.value.find("save") != nullptr && s.background().empty() && g.text().find("Silent Future 2") != std::string::npos);
    s.frame_loop = false;
}

// A change made after the queued save wrote, before the editor finished the job, is saved and not lost.
JAGE_TEST(commands, a_change_after_the_queued_save_wrote_is_saved_on_its_own) {
    LockedGame g("editor-project-lock-gap");
    ed::Session& s = g.s;
    s.frame_loop = true;
    JAGE_CHECK(!save_state(s.run("app.set", app_field("company_name", "First"))).empty());
    g.other.release();
    const jage::test::HangDeadline deadline;
    while (g.text().find("First") == std::string::npos && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(g.text().find("First") != std::string::npos);
    // the job may still wait for its finish on the frame thread: this change does not join it
    const ed::CommandResult later = s.run("app.set", app_field("company_name", "Second"));
    s.finish_background();
    JAGE_CHECK(later.ok && g.text().find("Second") != std::string::npos && !g.logged("was not saved"));
    s.frame_loop = false;
}

// Opening another project while a save waits ends it with an Error naming the first project; the second project saves on its own.
JAGE_TEST(commands, switching_the_project_ends_a_waiting_save_with_its_error) {
    LockedGame g("editor-project-lock-other-project");
    ed::Session& s = g.s;
    s.frame_loop = true;
    const std::string before = g.text();
    JAGE_CHECK(!save_state(s.run("app.set", app_field("company_name", "For The First"))).empty());
    const std::string second = p::join(g.dir.path(), "second");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(second, "Second", error) && s.open_project(second, error));
    JAGE_CHECK(g.logged("project.json of " + g.game + " was not saved: the project was closed while jage package add, process 4242 held the project lock") && g.text() == before);
    const ed::CommandResult other_project = s.run("app.set", app_field("company_name", "For The Second"));
    std::string text;
    JAGE_CHECK(other_project.ok && save_state(other_project).empty() && p::read_text(p::join(second, "project.json"), text) && text.find("For The Second") != std::string::npos);
    s.frame_loop = false;
}

// A waiting save gives up with an Error on editor close, after its limit and on a failed write, and project.json stays as it was.
JAGE_TEST(commands, a_waiting_save_gives_up_on_close_after_its_limit_and_on_a_failed_write) {
    {
        LockedGame g("editor-project-lock-close");
        g.s.frame_loop = true;
        const std::string before = g.text();
        JAGE_CHECK(!save_state(g.s.run("app.set", app_field("company_name", "Never"))).empty());
        g.s.shutdown();
        JAGE_CHECK(g.logged("was not saved: the editor closed while jage package add, process 4242 held the project lock") && g.text() == before);
    }
    {
        LockedGame g("editor-project-lock-limit");
        g.s.frame_loop = true;
        g.s.project_save_wait_ns = 0;
        JAGE_CHECK(g.s.run("app.set", app_field("company_name", "Never")).ok);  // the save may have given up before the answer
        g.s.finish_background();
        JAGE_CHECK(g.logged("was not saved: jage package add, process 4242 held the project lock for 0 s") && g.text().find("Never") == std::string::npos);
        g.s.frame_loop = false;
    }
    {
        LockedGame g("editor-project-lock-write");
        g.s.frame_loop = true;
        JAGE_CHECK(!save_state(g.s.run("app.set", app_field("company_name", "Never"))).empty());
        // POSIX refuses the temp file in a read-only folder, Windows the replacement of a read-only project.json
        JAGE_CHECK(p::set_read_only(p::join(g.game, "project.json")) && p::set_read_only(g.game));
        g.other.release();
        g.s.finish_background();
        if (p::writable(p::join(g.game, "project.json"))) {
            std::printf("    skipped: the superuser writes a read-only folder, so the failed write is not checked\n");
        } else {
            JAGE_CHECK(g.logged("was not saved: cannot write project.json") && g.text().find("Never") == std::string::npos);
        }
        JAGE_CHECK(p::set_owner_only(g.game));
        g.s.frame_loop = false;
    }
}

// A player this engine's release brings and this computer lacks: the panel names its size and one click builds with the download; a build that failed for it asks once and goes on.
JAGE_TEST(panels, the_build_panel_names_a_missing_player_with_its_size_and_one_click_loads_it_and_builds) {
    const jage::test::TempDir tmp("build-panel-player");
    const EnvVar home("JAGE_EXPORT_HOME", tmp.child("home"));
    const std::string root = tmp.child("project"), list = tmp.child("players.json");
    std::string error;
    for (const std::string abi : {"arm64-v8a", "armeabi-v7a"})
        JAGE_CHECK(b::add_to_player_list(list, {"android-" + abi, "android", abi, "Android", "player-" + abi + ".jageexport", std::string(64, 'a'), std::string(64, 'b'), 40'000'000}, "http://127.0.0.1:9/", error));
    struct ListGuard {
        explicit ListGuard(const std::string& file) { b::detail::set_player_list_for_test(file); }
        ~ListGuard() { b::detail::set_player_list_for_test({}); }
    } const own(list);
    JAGE_CHECK(jage::scene::Project::create(root, "phone", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = p::executable_path();
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto frame = [&] {
        s.tick(0.0f);
        panel->tick(s, doc->root(), 0.0f);
        if (panel->dirty || panel->built_version != s.version()) {
            doc = std::make_unique<jage::ui::Document>();
            panel->dirty = false;
            panel->build(s, doc->root());
            panel->built_version = s.version();
        }
        p::sleep_ns(5'000'000);
    };
    frame();
    jage::ui::Element* choice = doc->root().find("build-platform");
    JAGE_CHECK(choice != nullptr);
    if (choice == nullptr) return;
    const std::string choices = choice->attribute("choices") + ",";
    choice->set_selected_index(static_cast<std::size_t>(std::count(choices.begin(), choices.begin() + static_cast<std::ptrdiff_t>(choices.find("android,")), ',')));
    choice->on_change(*choice);
    for (int i = 0; i < 2000 && doc->root().find("build-player-load") == nullptr; ++i) frame();
    JAGE_CHECK(text_of(doc->root(), "build-player-text").find("the player, 80.0 MB") != std::string::npos);
    const auto ended = [&](std::uint64_t after) {
        p::OperationState o;
        for (int i = 0; i < 4000; ++i) {
            frame();
            const std::uint64_t id = s.operations().latest_id("build");
            if (id > after && s.operations().find(id, o) && o.stage != p::OperationState::Stage::Running) return o;
        }
        return o;
    };
    click(doc->root(), "build-player-load");
    const p::OperationState loaded = ended(0);
    JAGE_CHECK(loaded.stage == p::OperationState::Stage::Succeeded);

    std::string asked;
    s.ask_engine_part = [&](const std::string& text) { asked = text; return true; };
    JAGE_CHECK(s.run("build.run", j::Value(j::Object{{"platform", j::Value("android")}})).ok);
    const p::OperationState lacking = ended(loaded.id), again = ended(lacking.id);
    JAGE_CHECK(lacking.stage == p::OperationState::Stage::Failed && again.stage == p::OperationState::Stage::Succeeded);
    JAGE_CHECK(asked.find("the player for Android devices of 64 bit (40.0 MB)") != std::string::npos && asked.find("devices of 32 bit (40.0 MB)") != std::string::npos && asked.find("Download 80.0 MB now?") != std::string::npos);
    panel.reset();
    s.shutdown();
}

JAGE_TEST(panels, build_panel_runs_desktop_build_non_blocking_with_progress_cancel_and_result) {
    const jage::test::TempDir tmp("build-panel-desktop");
    const std::string root = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "deskpanel", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(root, error));

    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        if (!panel->dirty && panel->built_version == s.version()) return;
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };
    const auto choose = [&](std::string_view name) {
        jage::ui::Element* choice = doc->root().find("build-platform");
        if (choice == nullptr) return;
        const std::string choices = choice->attribute("choices");
        for (std::size_t at = 0, i = 0; at <= choices.size(); ++i) {
            const std::size_t comma = std::min(choices.find(',', at), choices.size());
            if (choices.substr(at, comma - at) == name) choice->set_selected_index(i);
            at = comma + 1;
        }
        choice->on_change(*choice);
        rebuild();
    };

    // A build operation started before Window > Build is first opened appears immediately on the panel's first build.
    const ed::CommandResult early = ed::start_operation(s, p::OperationDesc{"Build deskpanel", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "build"}, false);
    JAGE_CHECK(early.ok && early.value.find("operation") != nullptr);
    if (early.ok && early.value.find("operation") != nullptr) {
        const std::uint64_t eid = early.value.find("operation")->as_uint();
        p::OperationState st;
        for (int i = 0; i < 300 && st.step.empty(); ++i) (void)s.operations().wait(eid, 100, st);
        JAGE_CHECK(st.step == "unpack");
        panel->dirty = true;
        rebuild();
        JAGE_CHECK(doc->root().find("build-progress") != nullptr);
        JAGE_CHECK(text_of(doc->root(), "build-progress-text").find("unpack") != std::string::npos);
        // Bug: a build of minutes stood still in the panel; its seconds count without a rebuild
        const std::string said = text_of(doc->root(), "build-progress-text");
        JAGE_CHECK(said.ends_with(")") && said.find(" (0:0") != std::string::npos);
        const std::int64_t until = p::monotonic_ns() + 1'100'000'000;
        while (p::monotonic_ns() < until) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        panel->tick(s, doc->root(), 0.0f);
        JAGE_CHECK(text_of(doc->root(), "build-progress-text") != said);
        JAGE_CHECK(doc->root().find("build-cancel") != nullptr);
        JAGE_CHECK(doc->root().find("build-run") != nullptr && !doc->root().find("build-run")->enabled());
        JAGE_CHECK(doc->root().find("build-and-run") != nullptr && !doc->root().find("build-and-run")->enabled());
        JAGE_CHECK(doc->root().find("build-ship") != nullptr && !doc->root().find("build-ship")->enabled());
        if (doc->root().find("build-cancel") != nullptr) click(doc->root(), "build-cancel");
        else (void)s.run("operation.cancel", j::Value(j::Object{{"id", j::Value(eid)}}));
        panel->tick(s, doc->root(), 0.016f);
        rebuild();
        JAGE_CHECK(doc->root().find("build-run") != nullptr && doc->root().find("build-run")->enabled());
    }

    // On the host desktop platform, both Build and Build & Run buttons are present and enabled.
    const jage::ui::Element* br = doc->root().find("build-run");
    const jage::ui::Element* bar = doc->root().find("build-and-run");
    JAGE_CHECK(br != nullptr && br->enabled());
    JAGE_CHECK(bar != nullptr && bar->enabled());

    // On a foreign desktop platform, Build & Run is disabled with a clear tooltip.
    const std::string foreign = b::host_platform() == "windows" ? "macos" : "windows";
    choose(foreign);
    const jage::ui::Element* bar_foreign = doc->root().find("build-and-run");
    JAGE_CHECK(bar_foreign != nullptr && !bar_foreign->enabled() && bar_foreign->attribute("tooltip").find("only") != std::string::npos);

    // Select the host desktop platform again and run a non-blocking build via build.run against a minimal stand-in runtime.
    choose(b::host_platform());
    const std::string runtime = tmp.child("runtime");
    const std::string player_name = b::host_platform() == "windows" ? "jage-player.exe" : "jage-player";
    JAGE_CHECK(p::create_directories(p::join(runtime, "shaders")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + std::string(b::host_platform()) + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"version\": \"" + b::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, player_name), "stand-in player") && p::write_text(p::join(runtime, "shaders/common.slang"), "// shader\n") && p::write_text(p::join(runtime, "shaders-list.txt"), "common\n"));

    const std::string out = tmp.child("out");
    // what a save begins beside the frames is asked for once more when everything is saved, and the build does not start before it
    struct Late final : ed::UnsavedWork {
        int looks = 0, free = 1;
        std::string_view kind() const noexcept override { return "test.late"; }
        std::size_t count(std::string_view) const override { return 0; }
        std::string describe(std::string_view) const override { return {}; }
        bool save(std::string_view, std::string&) override { return true; }
        bool discard(std::string_view, bool, std::string&) override { return true; }
        bool settle(std::string_view, std::string& error, bool retry_failed) override {
            if (!retry_failed || ++looks <= free) return true;
            error = "a file is on its way";
            return false;
        }
    };
    auto late = std::make_unique<Late>();
    Late& work = *late;
    s.add_unsaved_work(std::move(late));
    const ed::CommandResult waiting = s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"out", j::Value(out)}, {"runtime", j::Value(runtime)}}));
    JAGE_CHECK(!waiting.ok && waiting.error == "cannot build yet: a file is on its way" && work.looks == 2 && !p::exists(out));
    work.free = 1'000;
    const ed::CommandResult started = s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"out", j::Value(out)}, {"runtime", j::Value(runtime)}}));
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr);
    if (!started.ok) std::printf("    %s\n", started.error.c_str());
    const std::uint64_t op_id = started.ok && started.value.find("operation") != nullptr ? static_cast<std::uint64_t>(started.value.find("operation")->as_int()) : 0;

    // Wait for completion while ticking the panel; verify build-result and Show in Finder/Explorer/File Manager appear.
    const ed::CommandResult done = s.run("operation.wait", j::Value(j::Object{{"id", j::Value(op_id)}, {"timeout", j::Value(120)}}));
    const j::Value* done_res = done.value.find("result");
    JAGE_CHECK(done.ok && done_res != nullptr && done_res->find("out") != nullptr && done_res->find("out")->as_string() == out);
    if (!done.ok) std::printf("    wait: %s\n", done.error.c_str());
    panel->tick(s, doc->root(), 0.016f);
    rebuild();
    JAGE_CHECK(doc->root().find("build-result") != nullptr);
    JAGE_CHECK(text_of(doc->root(), "build-result-text").find("Built " + std::string(b::host_platform())) != std::string::npos);
    JAGE_CHECK(text_of(doc->root(), "build-result-text").find(out) != std::string::npos);
    JAGE_CHECK(doc->root().find("build-open-output") != nullptr);

    JAGE_CHECK(done_res && done_res->find("blocks") && done_res->find("blocks")->find("needed_bytes") && done_res->find("blocks")->find("extra_bytes"));
    JAGE_CHECK(text_of(doc->root(), "build-blocks").contains("largest start"));
    // A project without C# needs no linker, so the panel starts without Test build; the choice reaches jage build as --development --coreclr.
    JAGE_CHECK(doc->root().find("build-test") != nullptr && !doc->root().find("build-test")->checked() && doc->root().find("build-test-note") == nullptr);
    JAGE_CHECK(done_res != nullptr && done_res->find("coreclr") != nullptr && !done_res->find("coreclr")->as_bool());
    const ed::CommandResult test_run = s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"out", j::Value(tmp.child("out-test"))}, {"runtime", j::Value(runtime)}, {"test_build", j::Value(true)}, {"wait", j::Value(true)}}));
    if (!test_run.ok) std::printf("    test build: %s\n", test_run.error.c_str());
    const j::Value* test_res = test_run.value.find("result");
    JAGE_CHECK(test_run.ok && test_res != nullptr && test_res->find("coreclr") != nullptr && test_res->find("coreclr")->as_bool() && test_res->find("development")->as_bool());

    const auto reordered = s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"runtime", j::Value(runtime)},
        {"out", j::Value(tmp.child("out-reordered"))}, {"base", j::Value(out)}, {"reblock", j::Value(true)}, {"wait", j::Value(true)}}));
    const auto* report = reordered.value.find("result");
    JAGE_CHECK(reordered.ok && report && report->find("patch") && report->find("patch")->find("download") && report->find("blocks"));

    const auto limited = ed::start_operation(s, p::OperationDesc{"Build with a patch limit", p::ProgramClass::Engine, JAGE_CLI_BINARY,
        {"build", root, "--platform", b::host_platform(), "--runtime", runtime, "--base", out, "--out", tmp.child("limited"),
         "--sequence", "9", "--store", "1", "--json"}, "build"}, true);
    const auto* finished = limited.value.find("result");
    const auto* patch = finished ? finished->find("patch") : nullptr;
    JAGE_CHECK(limited.ok && patch && patch->find("download") && patch->find("download")->as_int() > 1 &&
               patch->find("within_budget") && !patch->find("within_budget")->as_bool());
    JAGE_CHECK(finished && finished->find("warnings") && std::ranges::any_of(finished->find("warnings")->as_array(),
        [](const auto& warning) { return warning.as_string().contains("patch over budget"); }));
    panel->tick(s, doc->root(), 0.016f);
    rebuild();
    JAGE_CHECK(doc->root().find("build-result-error") == nullptr && doc->root().find("build-open-output") != nullptr &&
               text_of(doc->root(), "build-blocks").contains("patch over budget"));

    // Release build: `release` reaches jage build as --release, which makes the project's own key in this user's folder, and the result names its file.
    const EnvVar user("JAGE_USER_DATA_DIR", tmp.child("user")), machine("CI", "");
    const std::string keys = b::release_key_folder();
    JAGE_CHECK(p::write_file(p::join(runtime, player_name), player_key_fixture::elf_player(1, 4096)));
    JAGE_CHECK(!s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"release", j::Value(true)}, {"test_build", j::Value(true)}})).ok);
    const ed::CommandResult release_run = s.run("build.run", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"out", j::Value(tmp.child("out-release"))}, {"runtime", j::Value(runtime)}, {"release", j::Value(true)}, {"wait", j::Value(true)}}));
    if (!release_run.ok) std::printf("    release build: %s\n", release_run.error.c_str());
    const j::Value* release_res = release_run.value.find("result");
    const std::string key_file = release_run.ok && release_res != nullptr && release_res->find("release_key_file") != nullptr ? release_res->find("release_key_file")->as_string() : std::string();
    JAGE_CHECK(key_file.starts_with(keys + "/") && p::exists(key_file) && release_res->find("signing")->as_string() == "release");
    panel->tick(s, doc->root(), 0.016f);
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "build-release-key").find(key_file) != std::string::npos && doc->root().find("build-release") != nullptr && !doc->root().find("build-release")->checked());

    // A running build operation disables Build and Build & Run, shows live progress, and cancels through build-cancel.
    const ed::CommandResult held = ed::start_operation(s, p::OperationDesc{"Build deskpanel", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "build"}, false);
    JAGE_CHECK(held.ok && held.value.find("operation") != nullptr);
    if (held.ok && held.value.find("operation") != nullptr) {
        const std::uint64_t hid = held.value.find("operation")->as_uint();
        p::OperationState st;
        for (int i = 0; i < 300 && st.step.empty(); ++i) (void)s.operations().wait(hid, 100, st);
        JAGE_CHECK(st.step == "unpack");
        panel->tick(s, doc->root(), 0.016f);
        rebuild();
        JAGE_CHECK(doc->root().find("build-progress") != nullptr);
        JAGE_CHECK(text_of(doc->root(), "build-progress-text").find("unpack") != std::string::npos);
        JAGE_CHECK(doc->root().find("build-run") != nullptr && !doc->root().find("build-run")->enabled());
        JAGE_CHECK(doc->root().find("build-and-run") != nullptr && !doc->root().find("build-and-run")->enabled());
        click(doc->root(), "build-cancel");
        panel->tick(s, doc->root(), 0.016f);
        rebuild();
        JAGE_CHECK(text_of(doc->root(), "build-result-text").find("cancelled") != std::string::npos);
        JAGE_CHECK(doc->root().find("build-run") != nullptr && doc->root().find("build-run")->enabled());
    }
    s.shutdown();
}

// Bug: beside the Inspector on a screen of 1280 the bar squeezed its check boxes to a line, broke a button into three rows and cut the next one off.
JAGE_TEST(panels, the_build_panel_keeps_the_choice_to_verify_bake_steps_while_it_rebuilds) {
    const jage::test::TempDir tmp("build-panel-bake");
    const std::string root = tmp.child("project");
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(jage::scene::Project::create(root, "garden", error) && s.open_project(root, error));
    const auto panel = ed::make_panel("build");
    jage::ui::Document empty, before, after;
    panel->build(s, empty.root());
    JAGE_CHECK(!empty.root().find("build-verify-bake"));
    s.project()->settings().set("build", j::Value(j::Object{{"bake_steps", j::Value(j::Array{j::Value("garden.count")})}}));
    panel->build(s, before.root());
    auto* choice = before.root().find("build-verify-bake");
    JAGE_CHECK(choice && !choice->checked());
    if (!choice) return;
    choice->set_checked(true);
    choice->on_change(*choice);
    panel->build(s, after.root());
    auto* held = after.root().find("build-verify-bake");
    JAGE_CHECK(held && held->checked());
}

JAGE_TEST(panels, the_build_panels_bar_shows_every_choice_and_button_in_a_narrow_dock) {
    const jage::test::TempDir tmp("build-panel-narrow");
    const std::string root = tmp.child("project");
    std::string error, theme;
    JAGE_CHECK(jage::scene::Project::create(root, "narrow", error) && p::read_text(ed::editor_theme_path(), theme));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    // the points of a dock of 320 pixels at a scale of 1, and of one at a scale of 1.5; the second time with texts half as long again
    for (const std::uint32_t width : {320u, 213u})
        for (const bool longer : {false, true}) {
            jage::ui::Document doc;
            JAGE_CHECK(doc.add_stylesheet(theme, "editor"));
            panel->build(s, doc.root());
            const jage::ui::Element* const first = doc.root().find("build-run");
            JAGE_CHECK(first != nullptr && first->parent() != nullptr);
            if (first == nullptr || first->parent() == nullptr) return;
            jage::ui::Element& bar = *first->parent();
            if (longer)
                for (std::size_t i = 0; i < bar.child_count(); ++i) {
                    jage::ui::Element& e = *bar.child(i);
                    if (e.type() == "Button") e.set_text(std::string(e.text()) + std::string(e.text().size() / 2, 'n'));
                }
            doc.set_size(static_cast<float>(width), 600);
            (void)doc.update();
            const float line = first->box().world.height;
            std::printf("    %u points%s: the bar is %.0f high, a button %.0f\n", width, longer ? ", longer texts" : "", static_cast<double>(bar.box().world.height), static_cast<double>(line));
            JAGE_CHECK(line > 0 && line < 28);
            for (std::size_t i = 0; i < bar.child_count(); ++i) {
                const jage::ui::Element& e = *bar.child(i);
                const jage::ui::Rect at = e.box().world;
                std::printf("      %s %s: %.0f,%.0f %.0fx%.0f\n", std::string(e.type()).c_str(), std::string(e.name()).c_str(), static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.width), static_cast<double>(at.height));
                JAGE_CHECK(at.x >= 0 && at.x + at.width <= static_cast<float>(width) + 0.5f && at.height < 28);
                if (e.type() == "Toggle") JAGE_CHECK(e.child(0) != nullptr && e.child(0)->box().world.width >= 14 && e.child(0)->box().world.height >= 14);
                for (std::size_t k = i + 1; k < bar.child_count(); ++k) {
                    const jage::ui::Rect other = bar.child(k)->box().world;
                    JAGE_CHECK(other.x >= at.x + at.width - 0.5f || other.x + other.width <= at.x + 0.5f || other.y >= at.y + at.height - 0.5f || other.y + other.height <= at.y + 0.5f);
                }
            }
            for (const char* name : {"build-platform", "build-test", "build-release", "build-run", "build-and-run", "build-ship", "build-refresh"}) JAGE_CHECK(bar.find(name) != nullptr);
            // the longest button is the one a narrow bar cuts: its tooltip says it whole
            const jage::ui::Element* const ship = bar.find("build-ship");
            JAGE_CHECK(ship != nullptr && ship->tooltip().find("Record as shipped") != std::string::npos);
        }
}

namespace {
// Every field of a bar or an option's row is wide enough to type into, every check box is whole, and nothing of them ends beyond the panel.
void check_fields(const jage::ui::Element& e, float width, const std::string& panel, int& fields, int& boxes) {
    const jage::ui::Rect at = e.box().world;
    const bool box = e.has_class("jage-toggle__checkmark"), field = e.type() == "TextField" || e.type() == "NumberField";
    if (e.has_class("jage-bar-hidden")) return;
    if (box || field) {
        const bool right = at.width >= (box ? 14.0f : 50.0f) && at.x >= 0 && at.x + at.width <= width + 0.5f;
        if (!right) std::printf("    %s at %.0f points: %s %s is at %.0f, %.0f wide\n", panel.c_str(), static_cast<double>(width), std::string(e.type()).c_str(), std::string(e.name()).c_str(), static_cast<double>(at.x), static_cast<double>(at.width));
        JAGE_CHECK(right);
        ++(box ? boxes : fields);
    }
    for (std::size_t i = 0; i < e.child_count(); ++i) check_fields(*e.child(i), width, panel, fields, boxes);
}
}  // namespace

// Bug: in the docked Build, Audio and Localisation panels the fields a person types into were squares of 14 points and the check boxes of a bus a line.
JAGE_TEST(panels, fields_and_check_boxes_keep_their_size_in_a_docked_panel) {
    const jage::test::TempDir tmp("panel-fields");
    const std::string root = tmp.child("project");
    std::string error, theme;
    JAGE_CHECK(jage::scene::Project::create(root, "fields", error) && p::read_text(ed::editor_theme_path(), theme));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("loc.create", j::Value(j::Object{{"base_language", j::Value("en")}})).ok);
    JAGE_CHECK(s.run("loc.add_language", j::Value(j::Object{{"code", j::Value("de")}, {"name", j::Value("German")}})).ok);
    JAGE_CHECK(s.run("loc.set", j::Value(j::Object{{"term", j::Value("hud.hint")}, {"language", j::Value("en")}, {"text", j::Value("WASD move, Space jump")}})).ok);
    for (const char* bus : {"music", "sfx"}) JAGE_CHECK(s.run("audio.bus.define", j::Value(j::Object{{"bus", j::Value(bus)}})).ok);
    for (const char* name : {"build", "localisation", "audio"})
        for (const float width : {404.0f, 352.0f}) {
            const std::unique_ptr<ed::Panel> panel = ed::make_panel(name);
            int fields = 0, boxes = 0;
            auto doc = std::make_unique<jage::ui::Document>();
            panel->build(s, doc->root());
            // macOS has the longest list of options; they are folded until they are asked for
            if (jage::ui::Element* choice = doc->root().find("build-platform"); choice != nullptr) {
                const std::string choices = choice->attribute("choices"), before = choices.substr(0, choices.find("macos"));
                choice->set_selected_index(static_cast<std::size_t>(std::count(before.begin(), before.end(), ',')));
                choice->on_change(*choice);
                doc = std::make_unique<jage::ui::Document>();
                panel->build(s, doc->root());
                JAGE_CHECK(doc->root().find("build-options-head") != nullptr);
            }
            if (jage::ui::Element* head = doc->root().find("build-options-head"); head != nullptr) {
                const jage::ui::Element* rows = doc->root().find("build-options-rows");
                JAGE_CHECK(rows != nullptr && rows->has_class("jage-bar-hidden") && head->on_click);
                if (head->on_click) head->on_click(*head);
                doc = std::make_unique<jage::ui::Document>();
                panel->build(s, doc->root());
                rows = doc->root().find("build-options-rows");
                JAGE_CHECK(rows != nullptr && !rows->has_class("jage-bar-hidden") && rows->child_count() > 0);
            }
            JAGE_CHECK(doc->add_stylesheet(theme, "editor"));
            doc->set_size(width, 1200);
            (void)doc->update();
            check_fields(doc->root(), width, name, fields, boxes);
            JAGE_CHECK(fields > 0 && boxes >= (std::string_view(name) == "localisation" ? 0 : 2));
        }
}
