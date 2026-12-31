#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

#include "jage/assets/assets.hpp"
#include "jage/assets/library.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/test.hpp"
#include "server_fixture.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

JAGE_TEST(library, pack_publish_approve_and_import_with_provenance) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_1("library", false);
    const std::string& root = root_tmp_1.path();
    const std::string src = p::join(root, "src"), lib = p::join(root, "server/library"), project = p::join(root, "project");
    JAGE_CHECK(p::create_directories(p::join(src, "textures")) && p::create_directories(lib) && p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_text(p::join(src, "crate.json"), "{\"type\":\"material\"}") && p::write_text(p::join(src, "textures/crate.json"), "{\"type\":\"texture-settings\"}"));
    std::vector<std::uint8_t> pack;
    std::string error;
    JAGE_CHECK(!a::pack_folder(src, "crate-kit", "", "", pack, error));  // the licence is required
    JAGE_CHECK(a::pack_folder(src, "crate-kit", "CC0", "two documents", pack, error));
    a::PackHeader h;
    JAGE_CHECK(a::read_pack_header(pack, h, error) && h.name == "crate-kit" && h.licence == "CC0" && h.entries.size() == 2 && h.revision.size() == 16);
    // the same content packs to the same revision
    std::vector<std::uint8_t> pack2;
    a::PackHeader h2;
    JAGE_CHECK(a::pack_folder(src, "crate-kit", "CC0", "two documents", pack2, error) && a::read_pack_header(pack2, h2, error) && h2.revision == h.revision);
    // publish stages, approve indexes
    std::string staged;
    JAGE_CHECK(a::library_publish(lib, pack, staged, error) && p::exists(staged));
    std::vector<a::IndexEntry> entries;
    JAGE_CHECK(!a::library_list(lib, entries, error));  // no index before approval
    JAGE_CHECK(a::library_approve(lib, "crate-kit", h.revision, error));
    JAGE_CHECK(a::library_list(lib, entries, error) && entries.size() == 1 && entries[0].name == "crate-kit" && entries[0].licence == "CC0" && !p::exists(staged));
    // import from the local folder
    a::PackHeader imported;
    JAGE_CHECK(a::library_import(lib, "crate-kit", "", project, imported, error));
    JAGE_CHECK(p::exists(p::join(project, "assets/library/crate-kit/crate.json")) && p::exists(p::join(project, "assets/library/crate-kit/textures/crate.json")));
    std::string licence;
    JAGE_CHECK(p::read_text(p::join(project, "assets/library/crate-kit/.licence"), licence) && licence == "CC0\n");
    // the database records provenance and licence structurally
    {
        a::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("library/crate-kit/crate.json");
        JAGE_CHECK(r != nullptr && r->imported);
        const a::ManifestEntry* e = db.manifest().find(r->id);
        JAGE_CHECK(e != nullptr && e->licence == "CC0" && e->provenance.entry == "crate-kit" && e->provenance.revision == h.revision && e->provenance.library == lib);
        JAGE_CHECK(db.save());
    }
    // import over HTTP from the host binary's library mode (served in-process)
    a::CacheServerConfig server_config;
    server_config.directory = p::join(root, "server/cache");
    server_config.library = lib;
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(server_config));
    const std::string url = server.url() + "/library";
    const std::string project2 = p::join(root, "project2");
    JAGE_CHECK(p::create_directories(p::join(project2, "assets")));
    JAGE_CHECK(a::library_list(url, entries, error) && entries.size() == 1);
    const bool http_import = a::library_import(url, "crate-kit", h.revision, project2, imported, error);
    if (!http_import) std::printf("    http import: %s\n", error.c_str());
    JAGE_CHECK(http_import && imported.entries.size() == 2);
    JAGE_CHECK(!a::library_import(url, "missing-kit", "", project2, imported, error) && !error.empty());
    server.stop();
    // a tampered pack is refused
    pack[pack.size() - 1] ^= 0xFF;
    a::PackHeader bad;
    JAGE_CHECK(!a::unpack(pack, p::join(root, "tampered"), bad, error) && error.find("hash") != std::string::npos);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(library, a_library_over_https_says_what_to_do_where_the_engine_opens_no_such_connection) {
    if (p::tls_available()) return;
    std::vector<a::IndexEntry> entries;
    std::string error;
    JAGE_CHECK(!a::library_list("https://127.0.0.1:1/library", entries, error) && error.find(p::tls_missing().sentence()) != std::string::npos);
    JAGE_CHECK(error.find("index.json from https://127.0.0.1:1/library") != std::string::npos && error.find("name that folder in place of the address") != std::string::npos);
}

JAGE_TEST(library, an_import_into_a_library_folder_that_links_out_of_the_project_writes_nothing_there) {
    const jage::test::TempDir root_tmp("library-link", false);
    const std::string& root = root_tmp.path();
    const std::string src = p::join(root, "src"), lib = p::join(root, "lib"), project = p::join(root, "project"), outside = p::join(root, "outside");
    JAGE_CHECK(p::create_directories(src) && p::create_directories(lib) && p::create_directories(p::join(project, "assets")) && p::create_directories(outside));
    JAGE_CHECK(p::write_text(p::join(src, "crate.json"), "{}"));
    JAGE_CHECK(p::create_directory_link(outside, p::join(project, "assets/library")));
    std::vector<std::uint8_t> pack;
    std::string error, staged;
    a::PackHeader h;
    JAGE_CHECK(a::pack_folder(src, "kit", "CC0", "", pack, error) && a::read_pack_header(pack, h, error));
    JAGE_CHECK(a::library_publish(lib, pack, staged, error) && a::library_approve(lib, "kit", h.revision, error));
    a::PackHeader imported;
    JAGE_CHECK(!a::library_import(lib, "kit", "", project, imported, error));
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(outside, left) && left.empty());
}
