#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/library.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#include "server_fixture.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
using Bytes = std::vector<std::uint8_t>;

jage::test::TempDir scratch(const char* name) {
    return jage::test::TempDir(name, false);
}
// a pack of a.txt ("hello") and b.txt ("world") whose header names b.txt's size `b_size` and the pack `name` and `revision`
Bytes pack_of(const std::string& b_size, const std::string& name = "x", const std::string& revision = "r") {
    const std::string header = R"({"format":"jage-pack","version":1,"name":")" + name + R"(","revision":")" + revision + R"(","licence":"CC0","entries":[{"path":"a.txt","size":5,"sha256":")" +
                               jage::core::sha256(std::string_view("hello")).hex() + R"("},{"path":"b.txt","size":)" + b_size + R"(,"sha256":")" + jage::core::sha256(std::string_view("world")).hex() + R"("}]})";
    Bytes b{'J', 'A', 'G', 'E', 'P', 'C', 'K', '1'};
    const std::uint32_t hlen = static_cast<std::uint32_t>(header.size());
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(hlen >> (8 * i)));
    b.insert(b.end(), header.begin(), header.end());
    for (const char c : std::string("helloworld")) b.push_back(static_cast<std::uint8_t>(c));
    return b;
}
// a library folder whose index vouches for `pack` with its true size and hash, as a hostile library would
void library_of(const std::string& dir, const Bytes& pack, const std::string& name = "x", const std::string& file = "x-r.jagepack") {
    (void)p::create_directories(dir);
    (void)p::write_file(p::join(dir, file), pack);
    std::vector<a::IndexEntry> entries(1);
    entries[0].name = name; entries[0].revision = "r"; entries[0].licence = "CC0"; entries[0].file = file; entries[0].size = pack.size(); entries[0].sha256 = jage::core::sha256(pack).hex();
    (void)p::write_text(p::join(dir, "index.json"), a::write_index(entries));
}
}  // namespace

JAGE_TEST(library_malformed, pack_entry_sizes_stay_inside_the_pack) {
    const jage::test::TempDir root_dir = scratch("library-sizes");
    const std::string& root = root_dir.path();
    std::string error;
    a::PackHeader h;
    JAGE_CHECK(a::unpack(pack_of("5"), p::join(root, "good"), h, error) && p::exists(p::join(root, "good/b.txt")));
    const std::string pack_size_plus_one = std::to_string(pack_of("5").size() + 1);
    for (const std::string& size : {std::string("-1"), std::string("-50"), pack_size_plus_one, std::string("1e300")}) {
        const std::string dest = p::join(root, "bad" + size);
        const bool refused = !a::unpack(pack_of(size), dest, h, error) && error.find("pack: truncated data at b.txt") != std::string::npos;
        if (!refused) std::printf("    size %s: %s\n", size.c_str(), error.c_str());
        JAGE_CHECK(refused);
        JAGE_CHECK(!p::exists(p::join(dest, "a.txt")));  // nothing is written, the valid first entry included
    }
    // the audit's library: the index carries the pack's true size and hash, the header says -50
    const std::string lib = p::join(root, "lib"), project = p::join(root, "project");
    library_of(lib, pack_of("-50"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(!a::library_import(lib, "x", "", project, h, error) && error.find("pack: truncated data") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(project, "assets/library/x/a.txt")));
    (void)p::remove_directory(root);
}

JAGE_TEST(library_malformed, publish_refuses_a_name_or_revision_that_is_not_a_file_name) {
    const jage::test::TempDir root_dir = scratch("library-names");
    const std::string& root = root_dir.path();
    const std::string lib = p::join(root, "lib/inner");
    std::string error, staged;
    for (const char* name : {"../../escaped", "a/b", "a\\\\b", "c:x", "..", "a\\u0001b"}) {
        const bool refused = !a::library_publish(lib, pack_of("5", name), staged, error) && error.find("is not a file name") != std::string::npos;
        if (!refused) std::printf("    name %s: %s\n", name, error.c_str());
        JAGE_CHECK(refused);
    }
    JAGE_CHECK(!a::library_publish(lib, pack_of("5", "x", "../r"), staged, error) && error.find("is not a file name") != std::string::npos);
    std::vector<p::FileInfo> listed;
    JAGE_CHECK(!p::exists(p::join(root, "lib/escaped-r.jagepack")) && !p::exists(p::join(root, "escaped-r.jagepack")));
    JAGE_CHECK(!p::list_directory(p::join(lib, "staging"), listed) || listed.empty());
    // approve takes its name and revision from the command line: the same rule, and the staged pack must carry them
    JAGE_CHECK(!a::library_approve(lib, "../x", "r", error) && error.find("is not a file name") != std::string::npos);
    JAGE_CHECK(a::library_publish(lib, pack_of("5", "kit"), staged, error));
    JAGE_CHECK(p::rename(staged, p::join(lib, "staging/other-r.jagepack")));
    JAGE_CHECK(!a::library_approve(lib, "other", "r", error) && error.find("calls itself kit r") != std::string::npos);
    // an index that names its pack or its file with a path is refused before anything is fetched or written
    const std::string hostile = p::join(root, "hostile"), project = p::join(root, "project");
    library_of(hostile, pack_of("5", "x"), "../../outside", "x-r.jagepack");
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    a::PackHeader h;
    JAGE_CHECK(!a::library_import(hostile, "../../outside", "", project, h, error) && error.find("which is not a file name") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(project, "outside")) && !p::exists(p::join(root, "outside")));
    (void)p::remove_directory(root);
}

JAGE_TEST(library_malformed, a_pack_over_plain_http_needs_a_hash_from_a_trusted_path) {
    jage::jobs::start();
    const jage::test::TempDir root_dir = scratch("library-trust");
    const std::string& root = root_dir.path();
    const std::string lib = p::join(root, "server/library"), project = p::join(root, "project");
    const Bytes pack = pack_of("5", "kit");
    library_of(lib, pack, "kit", "kit-r.jagepack");
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    std::string error;
    a::PackHeader h;
    // another machine over plain http: refused before anything is fetched
    JAGE_CHECK(!a::library_import("http://192.0.2.1/library", "kit", "", project, h, error) && error.find("plain http to another machine") != std::string::npos);
    // a pinned hash must match the pack; this machine's server needs none
    a::CacheServerConfig config;
    config.directory = p::join(root, "server/cache");
    config.library = lib;
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string url = server.url() + "/library";
    std::string wrong = jage::core::sha256(std::string_view("not the pack")).hex();
    JAGE_CHECK(!a::library_import(url, "kit", "", project, h, error, wrong) && error.find("differs from the pinned SHA-256") != std::string::npos);
    std::string upper = jage::core::sha256(pack).hex();
    for (char& c : upper) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    const bool pinned = a::library_import(url, "kit", "", project, h, error, upper);
    if (!pinned) std::printf("    pinned import: %s\n", error.c_str());
    JAGE_CHECK(pinned && p::exists(p::join(project, "assets/library/kit/b.txt")));
    std::string provenance;
    JAGE_CHECK(p::read_text(p::join(project, "assets/library/kit/.provenance.json"), provenance) && provenance.find(jage::core::sha256(pack).hex()) != std::string::npos);
    server.stop();
    (void)p::remove_directory(root);
    jage::jobs::stop();
}
