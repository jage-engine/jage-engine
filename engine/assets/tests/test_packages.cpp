#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/project_json.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::assets;
namespace p = jage::platform;
using jage::core::json::Value;
struct PackagesFixture {
    jage::test::TempDir temp{"game-packages", false};
    std::string kit = p::join(temp.path(), "kit");
    std::string game = p::join(temp.path(), "one");
    std::string other = p::join(temp.path(), "two");
    bool write(std::string_view file, std::string_view text) {
        return p::create_directories(p::parent_path(file)) && p::write_text(file, text);
    }
    bool setup(std::string_view version = "1.0") {
        return write(p::join(kit, "package.json"), "{\"name\":\"kit\",\"version\":\"" + std::string(version) + "\",\"project\":\"source/Kit.csproj\",\"assets\":\"assets\",\"licence\":\"MIT\"}") &&
            write(p::join(kit, "source/Kit.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />") &&
            write(p::join(kit, "assets/fonts/font.txt"), "shared font bytes") &&
            write(p::join(kit, "assets/styles/theme.json"), "{\"color\":\"red\"}") && project(game, version) && project(other, version);
    }
    bool project(const std::string& folder, std::string_view version, std::string_view overrides = "[]") {
        return p::create_directories(p::join(folder, "assets")) && write(p::join(folder, "project.json"),
            "{\"format\":\"jage-project\",\"version\":1,\"name\":\"Game\",\"packages\":[{\"name\":\"kit\",\"version\":\"" + std::string(version) +
            "\",\"prefix\":\"kitbase\",\"path\":\"../kit\",\"overrides\":" + std::string(overrides) + "}]}");
    }
};
}

JAGE_TEST(packages, two_games_import_one_package_with_the_same_identity_and_bytes) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    a::Database one(f.game), two(f.other);
    JAGE_CHECK(one.open());
    JAGE_CHECK(two.open());
    one.scan();
    two.scan();
    const auto x = one.find_path("kitbase/styles/theme.json"), y = two.find_path("kitbase/styles/theme.json");
    JAGE_CHECK(x != nullptr); JAGE_CHECK(y != nullptr);
    if (x == nullptr || y == nullptr) return;
    JAGE_CHECK(x->imported); JAGE_CHECK(y->imported); JAGE_CHECK(x->id == y->id);
    JAGE_CHECK(p::file_name(x->intermediate_dir) == p::file_name(y->intermediate_dir));
    JAGE_CHECK(!x->intermediate_files.empty());
    JAGE_CHECK(x->intermediate_files == y->intermediate_files);
    for (const std::string& file : x->intermediate_files) {
        std::vector<std::uint8_t> left, right;
        JAGE_CHECK(p::read_file(p::join(x->intermediate_dir, file), left));
        JAGE_CHECK(p::read_file(p::join(y->intermediate_dir, file), right)); JAGE_CHECK(left == right);
    }
}

JAGE_TEST(packages, versions_watch_changes_and_read_only_sources_use_the_normal_cache) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    a::Database db(f.game);
    JAGE_CHECK(db.open()); db.scan();
    const auto first = db.find_path("kitbase/fonts/font.txt");
    JAGE_CHECK(first != nullptr); if (first == nullptr) return;
    JAGE_CHECK(db.save());
    JAGE_CHECK(f.setup("2.0"));
    (void)db.poll(); db.scan();
    const auto version = db.find_path(first->path);
    JAGE_CHECK(version != nullptr); if (version == nullptr) return;
    JAGE_CHECK(version->id == first->id);
    JAGE_CHECK(version->intermediate_dir != first->intermediate_dir);
    JAGE_CHECK(!db.set_entry_settings(first->id, Value(jage::core::json::Object{})));
    JAGE_CHECK(!p::write_text(p::join(db.assets_dir(), first->path), "cannot edit a package"));
    JAGE_CHECK(f.write(p::join(f.kit, "assets/fonts/font.txt"), "changed shared font bytes"));
    (void)db.poll(); db.scan();
    const auto changed = db.find_path(first->path);
    JAGE_CHECK(changed != nullptr);
    if (changed != nullptr) JAGE_CHECK(changed->content_hash != version->content_hash);
    JAGE_CHECK(f.write(p::join(f.kit, "assets/new.uss"), "Label { color: red; }"));
    (void)db.poll(); db.scan();
    JAGE_CHECK(db.find_path("kitbase/new.uss") != nullptr);
    JAGE_CHECK(p::remove_file(p::join(f.kit, "assets/new.uss")));
    (void)db.poll(); db.scan();
    const auto* removed = db.manifest().find_path("kitbase/new.uss");
    JAGE_CHECK(removed != nullptr && removed->missing);
}

JAGE_TEST(packages, overrides_require_exact_declarations_and_shared_mounts_keep_the_view_alive) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "assets/kitbase/fonts/font.txt"), "game font"));
    { a::Database refused(f.game); JAGE_CHECK(!refused.open()); }
    JAGE_CHECK(f.project(f.game, "1.0", "[\"fonts/font.txt\"]"));
    a::Database db(f.game);
    JAGE_CHECK(db.open()); db.scan();
    { a::Database second(f.game); JAGE_CHECK(second.open()); second.scan(); }
    std::string text;
    JAGE_CHECK(p::read_text(p::join(db.assets_dir(), "kitbase/fonts/font.txt"), text));
    JAGE_CHECK(text == "game font");
    JAGE_CHECK(p::read_text(p::join(f.kit, "assets/fonts/font.txt"), text));
    JAGE_CHECK(text == "shared font bytes");
    JAGE_CHECK(f.project(f.game, "1.0", "[\"fonts/*\"]"));
    JAGE_CHECK(!db.open());
}

JAGE_TEST(packages, a_game_opened_through_a_linked_folder_reads_its_overrides_and_the_package_files) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "assets/kitbase/fonts/font.txt"), "game font"));
    JAGE_CHECK(f.project(f.game, "1.0", "[\"fonts/font.txt\"]"));
    jage::test::TempDir links{"package-open-link", false};
    JAGE_CHECK(p::create_directories(links.path()));
    JAGE_CHECK(p::create_directory_link(f.temp.path(), p::join(links.path(), "checkout")));
    a::Database db(p::join(links.path(), "checkout/one"));
    JAGE_CHECK(db.open()); db.scan();
    std::string text;
    JAGE_CHECK(p::read_text(p::join(db.assets_dir(), "kitbase/fonts/font.txt"), text) && text == "game font");
    JAGE_CHECK(p::read_text(p::join(db.assets_dir(), "kitbase/styles/theme.json"), text) && text == "{\"color\":\"red\"}");
    const auto font = db.find_path("kitbase/fonts/font.txt");
    JAGE_CHECK(font != nullptr && font->imported);
    a::Database resolved(p::resolved_path(f.game));
    JAGE_CHECK(resolved.open()); resolved.scan();
    for (const std::string& assets : {db.assets_dir(), resolved.assets_dir()}) {
        JAGE_CHECK(p::read_text(p::join(assets, "kitbase/styles/theme.json"), text) && text == "{\"color\":\"red\"}");
        JAGE_CHECK(p::read_text(p::join(assets, "kitbase/fonts/font.txt"), text) && text == "game font");
    }
    JAGE_CHECK(p::write_text(p::join(f.game, "project.json"), "not json"));
    a::Database broken(f.game);
    JAGE_CHECK(!broken.open());
}

JAGE_TEST(packages, invalid_descriptors_prefixes_and_escaping_sources_are_refused) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    std::vector<a::GamePackage> packages;
    std::string error;
    JAGE_CHECK(f.write(p::join(f.kit, "package.json"), "{\"name\":\"kit\",\"version\":\"1.0\",\"project\":\"../other.csproj\",\"assets\":\"assets\",\"licence\":\"MIT\"}"));
    JAGE_CHECK(!a::read_packages(f.game, packages, error));
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), "{\"packages\":[{\"name\":\"kit\",\"version\":\"1.0\",\"prefix\":\"../escape\",\"path\":\"../kit\"}]}"));
    JAGE_CHECK(!a::read_packages(f.game, packages, error));
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.temp.path(), "outside/file.txt"), "outside"));
    JAGE_CHECK(p::create_directory_link(p::join(f.temp.path(), "outside"), p::join(f.kit, "assets/link")));
    JAGE_CHECK(!a::read_packages(f.game, packages, error));
}

JAGE_TEST(packages, installed_packages_are_selected_by_exact_name_and_version) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    const std::string installed = p::join(f.temp.path(), "Größe Ä packages");
    const std::string version = p::join(installed, "kit/1.0");
    JAGE_CHECK(p::create_directories(p::join(version, "source")) && p::create_directories(p::join(version, "assets")));
    JAGE_CHECK(f.write(p::join(version, "source/Kit.csproj"), "<Project />"));
    JAGE_CHECK(f.write(p::join(version, "assets/style.uss"), "Label {}"));
    std::string descriptor;
    JAGE_CHECK(p::read_text(p::join(f.kit, "package.json"), descriptor));
    JAGE_CHECK(f.write(p::join(version, "package.json"), descriptor));
    std::string previous;
    const bool had = p::get_env("JAGE_PACKAGES_DIR", previous);
    JAGE_CHECK(p::set_env("JAGE_PACKAGES_DIR", installed));
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), "{\"name\":\"Game\",\"packages\":[{\"name\":\"kit\",\"version\":\"1.0\",\"prefix\":\"kit\"}]}"));
    JAGE_CHECK(f.write(p::join(f.game, "source/Game.csproj"), "<Project>\n</Project>\n"));
    std::string written;
    JAGE_CHECK(a::write_package_references(f.game, p::join(f.game, "source/Game.csproj"), written));
    a::Database db(f.game);
    JAGE_CHECK(db.open()); db.scan();
    JAGE_CHECK(db.find_path("kit/style.uss") != nullptr);
    std::string reference;
    JAGE_CHECK(p::read_text(p::join(f.game, "source/Game.csproj"), reference));
    JAGE_CHECK(reference.find("$(JagePackagesDir)kit/1.0/source/Kit.csproj") != std::string::npos);
    JAGE_CHECK(reference.find(installed) == std::string::npos);
    JAGE_CHECK(f.write(p::join(version, "package.json"), "{}"));
    std::vector<a::GamePackage> packages;
    std::string error;
    JAGE_CHECK(!a::read_packages(f.game, packages, error));
    if (had) JAGE_CHECK(p::set_env("JAGE_PACKAGES_DIR", previous));
    else JAGE_CHECK(p::unset_env("JAGE_PACKAGES_DIR"));
}

JAGE_TEST(packages, changing_a_prefix_keeps_ids_and_removing_a_declaration_notifies_the_editor) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    a::Database db(f.game);
    JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save());
    const auto first = db.find_path("kitbase/fonts/font.txt");
    JAGE_CHECK(first != nullptr); if (first == nullptr) return;
    (void)db.take_events();
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), R"({"name":"Game","packages":[{"name":"kit","version":"1.0","prefix":"newkit","path":"../kit"}]})"));
    JAGE_CHECK(db.poll() > 0); db.scan(); JAGE_CHECK(db.save());
    const auto renamed = db.find_path("newkit/fonts/font.txt");
    JAGE_CHECK(renamed != nullptr && renamed->id == first->id);
    a::Manifest manifest;
    JAGE_CHECK(manifest.load(p::join(f.game, "assets.manifest.json")));
    JAGE_CHECK(manifest.find_path("newkit/fonts/font.txt") != nullptr);
    JAGE_CHECK(manifest.find_path(first->path) == nullptr);
    (void)db.take_events();
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), "{\"name\":\"Game\",\"packages\":[]}"));
    JAGE_CHECK(db.poll() > 0);
    const auto events = db.take_events();
    JAGE_CHECK(!events.empty() && events.front().type == a::ChangeEvent::Removed);
    JAGE_CHECK(db.find_path("newkit/fonts/font.txt") == nullptr);
}

JAGE_TEST(packages, local_references_use_the_declared_path_when_the_project_is_opened_through_a_link) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "source/Game.csproj"), "<Project>\n</Project>\n"));
    jage::test::TempDir links{"package-link", false};
    JAGE_CHECK(p::create_directories(links.path()));
    JAGE_CHECK(p::create_directory_link(f.temp.path(), p::join(links.path(), "checkout")));
    const std::string linked = p::join(links.path(), "checkout/one");
    std::string error, text;
    JAGE_CHECK(a::write_package_references(linked, p::join(linked, "source/Game.csproj"), error));
    JAGE_CHECK(p::read_text(p::join(f.game, "source/Game.csproj"), text));
    JAGE_CHECK(text.find("Include=\"../../kit/source/Kit.csproj\"") != std::string::npos);
    JAGE_CHECK(text.find(f.temp.path()) == std::string::npos);
}

// Bug: a source/ that links out of the game was rewritten for an MCP call as well; a person's own link stays theirs.
JAGE_TEST(packages, a_game_project_file_behind_a_link_out_is_rewritten_by_a_person_and_never_for_an_mcp_call) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    const std::string plain = "<Project>\n</Project>\n", drive = p::join(f.temp.path(), "drive"), file = p::join(f.game, "source/Game.csproj");
    JAGE_CHECK(p::create_directories(drive) && p::create_directory_link(drive, p::join(f.game, "source")) && p::write_text(file, plain));
    std::string error, text;
    const auto refused_by_name = [&] { return error.find("through the link") != std::string::npos && error.find(p::detail::quoted(p::resolved_path(drive))) != std::string::npos; };
    {
        const p::ConfinementScope held({{p::resolved_path(f.game)}, {p::resolved_path(f.temp.path())}});  // the call may read beside the game
        JAGE_CHECK(!a::write_package_references(f.game, file, error) && refused_by_name());
        JAGE_CHECK(p::read_text(p::join(drive, "Game.csproj"), text) && text == plain);
    }
    JAGE_CHECK(a::write_package_references(f.game, file, error) && p::read_text(p::join(drive, "Game.csproj"), text) && text.find("Kit.csproj") != std::string::npos);
    const std::string referenced = text;
    bool changed = false;
    error.clear();
    {
        const p::ConfinementScope held({{p::resolved_path(f.game)}, {p::resolved_path(f.temp.path())}});  // the call may read beside the game
        JAGE_CHECK(a::write_package_references(f.game, file, error));  // nothing to change, nothing refused
        JAGE_CHECK(!a::remove_package_references(file, changed, error) && !changed && refused_by_name());
        JAGE_CHECK(p::read_text(p::join(drive, "Game.csproj"), text) && text == referenced);
    }
    JAGE_CHECK(a::remove_package_references(file, changed, error) && changed && p::read_text(p::join(drive, "Game.csproj"), text) && text == plain);
}

// Bug: a call that may not read the project file behind a link was told "cannot read" without the link that keeps it out.
JAGE_TEST(packages, a_game_project_file_a_call_may_not_read_is_refused_by_the_link_that_leads_out) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    const std::string plain = "<Project>\n</Project>\n", drive = p::join(f.temp.path(), "drive"), file = p::join(f.game, "source/Game.csproj");
    JAGE_CHECK(p::create_directories(drive) && p::create_directory_link(drive, p::join(f.game, "source")) && p::write_text(file, plain));
    std::string error, text;
    const auto named = [&] { return error.find("through the link") != std::string::npos && error.find(p::resolved_path(drive)) != std::string::npos && error.find("cannot read") == std::string::npos; };
    bool changed = false;
    {
        const p::ConfinementScope held({{p::resolved_path(f.game), p::resolved_path(f.kit)}, {}});
        JAGE_CHECK(!a::write_package_references(f.game, file, error) && named());
        if (!named()) std::printf("    %s\n", error.c_str());
        error.clear();
        JAGE_CHECK(!a::remove_package_references(file, changed, error) && !changed && named());
        if (!named()) std::printf("    %s\n", error.c_str());
    }
    // a file that is not there keeps the plain word, inside a call and outside
    const std::string gone = p::join(f.game, "Gone.csproj");
    JAGE_CHECK(!a::remove_package_references(gone, changed, error) && error == "cannot read " + gone);
    JAGE_CHECK(p::read_text(p::join(drive, "Game.csproj"), text) && text == plain);
}

JAGE_TEST(packages, directory_links_inside_the_package_are_refused_too) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(p::create_directory_link(p::join(f.kit, "assets/fonts"), p::join(f.kit, "assets/linked")));
    std::vector<a::GamePackage> packages;
    std::string error;
    JAGE_CHECK(!a::read_packages(f.game, packages, error));
    JAGE_CHECK(error.find("directory links are refused") != std::string::npos);
}

JAGE_TEST(packages, provenance_cannot_claim_the_reserved_package_library) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), "{}"));
    JAGE_CHECK(f.write(p::join(f.game, "assets/local.txt"), "local"));
    JAGE_CHECK(f.write(p::join(f.game, "assets/.provenance.json"), R"({"library":"package","entry":"local"})"));
    a::AssetId id;
    {
        a::Database db(f.game);
        JAGE_CHECK(db.open());
        const auto before = jage::core::errors_emitted();
        db.scan();
        JAGE_CHECK(jage::core::errors_emitted() > before);
        const auto* entry = db.manifest().find_path("local.txt");
        JAGE_CHECK(entry != nullptr);
        if (entry == nullptr) return;
        JAGE_CHECK(entry->provenance.library.empty());
        id = entry->id;
        JAGE_CHECK(db.save());
    }
    a::Database reopened(f.game);
    JAGE_CHECK(reopened.open());
    JAGE_CHECK(reopened.manifest().find(id) != nullptr);
}

JAGE_TEST(packages, adopting_an_override_keeps_its_id_and_aliases_the_package_id) {
    PackagesFixture f;
    JAGE_CHECK(f.setup());
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), "{}"));
    JAGE_CHECK(f.write(p::join(f.game, "assets/kitbase/fonts/font.txt"), "copied font"));
    a::AssetId old;
    {
        a::Database db(f.game);
        JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save());
        const auto* entry = db.manifest().find_path("kitbase/fonts/font.txt");
        JAGE_CHECK(entry != nullptr); if (entry == nullptr) return;
        old = entry->id;
    }
    JAGE_CHECK(f.project(f.game, "1.0", "[\"fonts/font.txt\"]"));
    const auto warnings = jage::core::diagnostic_counts().warning;
    const a::AssetId package = a::AssetId::sub(a::AssetId{0x6a6167657061636bULL}, "kit/fonts/font.txt");
    {
        a::Database db(f.game);
        JAGE_CHECK(db.open());
        JAGE_CHECK(jage::core::diagnostic_counts().warning > warnings);
        db.scan(); JAGE_CHECK(db.save());
        JAGE_CHECK(db.resolve_id(package) == old);
        JAGE_CHECK(db.resolve_id(old) == old);
        const auto record = db.find_path("kitbase/fonts/font.txt");
        JAGE_CHECK(record != nullptr && record->id == old);
    }
    a::Database reopened(f.game);
    JAGE_CHECK(reopened.open()); reopened.scan();
    JAGE_CHECK(reopened.resolve_id(package) == old);
    JAGE_CHECK(reopened.manifest().find(old) != nullptr);
}

JAGE_TEST(packages, declarations_have_one_position_before_settings) {
    Value project(jage::core::json::Object{{"name", Value("Game")}, {"settings", Value(jage::core::json::Object{})}, {"packages", Value(jage::core::json::Array{})}});
    jage::core::set_project_packages(project, Value(jage::core::json::Array{}));
    JAGE_CHECK(project.as_object()[1].first == "packages");
    JAGE_CHECK(project.as_object()[2].first == "settings");
    Value migrated(jage::core::json::Object{{"name", Value("Game")}, {"settings", Value(jage::core::json::Object{})}, {"dependencies", Value(jage::core::json::Array{})}});
    jage::core::set_project_dependencies(migrated, Value(jage::core::json::Array{}));
    JAGE_CHECK(migrated.as_object().size() == 3);
    JAGE_CHECK(migrated.as_object()[1].first == "dependencies");
    JAGE_CHECK(migrated.as_object()[2].first == "settings");
}

JAGE_TEST(packages, a_package_with_an_engine_module_needs_an_engine_that_holds_it) {
    a::GamePackage plain, native;
    plain.name = "kit"; plain.version = "1.0.0"; plain.parts = {"assets"};
    native.name = "sea"; native.version = "1.2.0"; native.parts = {"assemblies", "cmake_module"};
    const a::GamePackage closure[] = {plain, native};
    const a::EngineModule same[] = {{"kit", "9.0.0", ""}, {"sea", "1.2", "aaaaaaaaaaaa"}}, other[] = {{"sea", "1.1.0", ""}}, unversioned[] = {{"sea", "unversioned", ""}};
    std::string error;
    JAGE_CHECK(a::packages_have_modules({&plain, 1}, {}, "this engine", error) && error.empty());
    JAGE_CHECK(a::packages_have_modules(closure, same, "this engine", error) && error.empty());
    JAGE_CHECK(!a::packages_have_modules(closure, {}, "the player at x", error) && error.starts_with("package sea 1.2.0 brings an engine module, and the player at x has none of that name"));
    JAGE_CHECK(!a::packages_have_modules(closure, other, "this engine", error) && error.find("this engine has it in version 1.1.0") != error.npos);
    JAGE_CHECK(!a::packages_have_modules(closure, unversioned, "this engine", error));
    // a locked commit is compared too: one version number can carry two states
    native.module_commit = "bbbbbbbbbbbb";
    JAGE_CHECK(!a::packages_have_modules({&native, 1}, same, "this engine", error) && error.find("of commit bbbbbbbbbbbb, and this engine has it of commit aaaaaaaaaaaa") != error.npos);
}

// A project with files of a module this engine lacks: its package is needed for its tools alone, so nothing stops, and one line names the module.
JAGE_TEST(packages, a_package_of_tools_names_its_files_and_stops_nothing_where_its_module_is_missing) {
    PackagesFixture f;
    const std::string tools = p::join(f.temp.path(), "tailor");
    const auto describe = [&](std::string_view more) { return f.write(p::join(tools, "package.json"), R"({"name":"tailor","version":"1.0.0","licence":"MIT","cmake_module":"cmake")" + std::string(more) + "}"); };
    constexpr std::string_view kRows = R"(,"tool_files":[{"ending":".pattern.json","name":"Sewing pattern"},{"ending":".cut","name":"Cut"}])";
    JAGE_CHECK(describe(kRows) && f.write(p::join(tools, "cmake/jage_module.cmake"), "# none\n") && f.write(p::join(tools, "lib/Kit.dll"), "il"));
    a::PackageDescriptor d;
    std::string error;
    JAGE_CHECK(a::read_package_descriptor(tools, d, error) && d.tool_files == (std::vector<a::PackageToolFile>{{".cut", "Cut"}, {".pattern.json", "Sewing pattern"}}));
    Value rows;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"([{"name":"tailor","path":"../tailor"}])", rows, pe));
    a::PackageLock lock;
    a::LockedPackage row;
    row.name = "tailor"; row.version = "1.0.0"; row.source = "path"; row.path = "../tailor"; row.tool_files = d.tool_files;
    lock.roots = a::package_roots_hash(rows); lock.order = {"tailor"}; lock.packages = {row};
    JAGE_CHECK(f.write(p::join(f.game, "project.json"), R"({"format":"jage-project","version":1,"name":"Game","dependencies":[{"name":"tailor","path":"../tailor"}]})") &&
               f.write(p::join(f.game, a::kPackageLockFile), a::write_package_lock(lock)) && f.write(p::join(f.game, "assets/wear/Coat.PATTERN.json"), "{}") &&
               f.write(p::join(f.game, "assets/wear/coat.cut"), "cut") && f.write(p::join(f.game, "assets/wear/coat.json"), "{}"));
    // with the package's folder there and, as on a machine without it, from the lock alone
    for (const bool installed : {true, false}) {
        if (!installed) JAGE_CHECK(p::remove_directory(tools));
        std::vector<a::GamePackage> packages;
        std::vector<a::PackageTools> named;
        JAGE_CHECK(a::read_packages(f.game, packages, error, &named) && packages.size() == (installed ? 1u : 0u) && named.size() == 1 && !named[0].held);
        JAGE_CHECK(a::packages_have_modules(packages, {}, "this engine", error) && a::project_has_modules(f.game, error));
        const a::ToolFile coat = a::tool_file_of(named, "wear/Coat.PATTERN.json");
        JAGE_CHECK(coat && coat.package->name == "tailor" && coat.kind->name == "Sewing pattern" && !a::tool_file_of(named, "wear/coat.json") && !a::tool_file_of(named, "wear/.cut"));
        JAGE_CHECK(a::missing_tools_lines(f.game) ==
                   std::vector<std::string>{"module tailor 1.0.0 is not in this engine: 2 files wait for its tools (Cut 1, Sewing pattern 1), and the game plays and builds without them"});
        a::Database db(f.game);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.issues().empty() && db.tools()->size() == 1 && db.find_path("wear/coat.cut") != nullptr);
        if (installed) continue;
        // the open project's records answer: a file on the drive that no pass has met yet is not looked for
        const std::string late = p::join(f.game, "assets/wear/vest.cut");
        JAGE_CHECK(db.listed() && f.write(late, "cut") && a::missing_tools_lines(db) ==
                   std::vector<std::string>{"module tailor 1.0.0 is not in this engine: 2 files wait for its tools (Cut 1, Sewing pattern 1), and the game plays and builds without them"});
        db.scan();
        const std::vector<std::string> lines = a::missing_tools_lines(db);
        JAGE_CHECK(lines.size() == 1 && lines[0].find("3 files wait for its tools (Cut 2, Sewing pattern 1)") != lines[0].npos);
    }
    // what brings something into the game, an ending the engine reads and a list without a module are refused
    JAGE_CHECK(f.write(p::join(tools, "cmake/jage_module.cmake"), "# none\n") && f.write(p::join(tools, "lib/Kit.dll"), "il"));
    JAGE_CHECK(describe(std::string(kRows) + R"(,"assemblies":["lib/Kit.dll"])") && !a::read_package_descriptor(tools, d, error) && error.find("it has tool_files and assemblies") != error.npos);
    // without the package the game would play and build without these assets, and nobody would be told
    JAGE_CHECK(p::create_directories(p::join(tools, "art")) && describe(std::string(kRows) + R"(,"assets":"art")") && !a::read_package_descriptor(tools, d, error) && error.find("it has tool_files and assets") != error.npos);
    JAGE_CHECK(describe(R"(,"tool_files":[{"ending":".png","name":"Picture"}])") && !a::read_package_descriptor(tools, d, error) && error.find(".png, which the engine reads itself") != error.npos);
    JAGE_CHECK(describe(R"(,"tool_files":[{"ending":".material.json","name":"Material"}])") && !a::read_package_descriptor(tools, d, error) && error.find(".material.json, which the engine reads itself") != error.npos);
    JAGE_CHECK(describe(R"(,"tool_files":[{"ending":"cut","name":"Cut"}])") && !a::read_package_descriptor(tools, d, error) && error.find("the ending cut") != error.npos);
}
