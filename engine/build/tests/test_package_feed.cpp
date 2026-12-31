// A folder feed's project package index beside its export index (manual 45, "Feeds"); the platform is invented, the keys are the development keys.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "package_fixture.hpp"
#include "jage/assets/http.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/timing.hpp"

namespace {
using namespace package_fixture;

class Invented final : public b::Exporter {
public:
    std::string_view name() const override { return "parcel-feed"; }
    std::string_view display_name() const override { return "Parcel feed"; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
};
const Invented parcel;

std::string bytes_of(const std::string& file) {
    std::string text;
    return p::read_text(file, text) ? text : std::string("<absent>");
}

namespace http = jage::assets::http;
http::Request get(std::string_view path, std::string_view token) {
    http::Request r;
    r.method = "GET";
    r.path = std::string(path);
    r.headers.push_back(http::Header{"authorization", "Bearer " + std::string(token)});
    return r;
}
std::string body(const http::Response& r) { return std::string(r.body.begin(), r.body.end()); }
bool same(const http::Response& a, const http::Response& c) { return a.status == c.status && a.body == c.body && a.content_type == c.content_type; }

// A feed service over class folders of project packages, an account per entry of `grants` with its token in a file, served on the loopback.
struct Service {
    std::string state, url;
    std::vector<std::string> token_files;
    b::FeedService service;
    std::atomic<bool> stop{false};
    std::atomic<std::int64_t> now{1900000000};
    bool ok = false;
    Service(const std::string& dir, const std::vector<std::pair<std::string, std::string>>& feeds, const std::vector<std::pair<std::string, std::vector<std::string>>>& grants)
        : state(p::join(dir, "state")) {
        std::string error;
        for (const auto& [account, classes] : grants) {
            JAGE_CHECK(b::change_feed_account(state, b::FeedAccountChange::Add, account, {}, "operator", now, error));
            for (const std::string& c : classes) JAGE_CHECK(b::change_feed_account(state, b::FeedAccountChange::Grant, account, c, "operator", now, error));
            std::string issued;
            std::int64_t expires = 0;
            JAGE_CHECK(b::issue_feed_token(state, account, 30, "operator", now, issued, expires, error));
            token_files.push_back(p::join(dir, account + ".token"));
            const std::string text = issued + "\n";
            JAGE_CHECK(p::create_private(token_files.back(), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
        }
        b::FeedServiceConfig config;
        config.state = state;
        config.feeds = feeds;
        config.workers = 2;
        config.clock = [this] { return now.load(); };
        ok = service.start(config, "127.0.0.1", 0, error);
        if (!ok) std::printf("    service: %s\n", error.c_str());
        JAGE_CHECK(ok);
        url = "http://127.0.0.1:" + std::to_string(service.port());
    }
    std::string token(std::size_t i) const {
        std::string t;
        JAGE_CHECK(p::read_text(token_files[i], t));
        while (!t.empty() && t.back() == '\n') t.pop_back();
        return t;
    }
};
// A game in a repository of its own.
std::string make_game(const std::string& dir) {
    const std::string game = p::join(dir, "repo/game");
    std::string error;
    JAGE_CHECK(p::create_directories(p::join(dir, "repo/.git")) && jage::scene::Project::create(game, "Game", error));
    return game;
}
std::string lock_text(const std::string& game) { return bytes_of(p::join(game, "packages.lock.json")); }
}  // namespace

JAGE_TEST(package_feed, a_package_file_name_stays_in_the_feeds_folder) {
    JAGE_CHECK(b::package_feed_file_name_valid(b::package_feed_file_name("kit", "1.0.0")) && b::package_feed_file_name_valid("kit-1.0.0+abc.jagepackage"));
    for (const char* name : {"", ".jagepackage", ".x.jagepackage", "../kit.jagepackage", "a/kit.jagepackage", "a..b.jagepackage", "kit%2e.jagepackage", "kit.jageexport", "kit.json"}) JAGE_CHECK(!b::package_feed_file_name_valid(name));
    JAGE_CHECK(!b::package_feed_file_name_valid(std::string(200, 'a') + ".jagepackage"));
}

// Publishing writes packages.json and packages.sig only: index.json, index.sig and feeds-seen.json keep their bytes and the export install reads the feed as before;
// a version keeps its bytes, an older package index is refused, the index names no file outside the feed and follows no link; a changed byte, another key and a class that disagrees are refused, and a folder keeps its class.
JAGE_TEST(package_feed, a_published_package_leaves_the_export_index_untouched) {
    const jage::test::TempDir temp("package-feed", false);
    const std::string dir = temp.path(), feed = p::join(dir, "feed"), home = p::join(dir, "home");
    JAGE_CHECK(b::register_exporter(parcel));
    const std::string runtime = p::join(dir, "runtime");
    JAGE_CHECK(write(p::join(runtime, "runtime.json"), R"({"platform": "parcel-feed", "commit": ")" + b::engine_commit_name() + R"(", "shaders": "precompiled", "graphics": "none"})" "\n"));
    JAGE_CHECK(write(p::join(runtime, "jage-player"), "stand-in player"));
    JAGE_CHECK(write(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "parcel-feed", "entries": []})"));
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.feed = feed;
    po.compatible = "0.0.1..999.0.0";
    po.signing_key = jage::core::sha256("JAGE development export package key of the public class; published in the engine source").hex();
    b::ExportPackResult packed;
    std::string error;
    const bool export_packed = b::pack_export(po, packed, error);
    if (!export_packed) std::printf("    pack_export: %s\n", error.c_str());
    JAGE_CHECK(export_packed);
    b::ExportInstallOptions io;
    io.from = feed;
    io.platform = "parcel-feed";
    io.home = home;
    b::InstalledExport installed;
    JAGE_CHECK(b::install_export(io, installed, error));
    const std::string index = bytes_of(p::join(feed, "index.json")), signature = bytes_of(p::join(feed, "index.sig")), seen = bytes_of(p::join(home, "feeds-seen.json"));
    JAGE_CHECK(index != "<absent>" && signature != "<absent>" && seen != "<absent>");

    const std::string one = pack(dir, "tone", "1.0.0"), two = pack(dir, "tone", "1.1.0");
    JAGE_CHECK(publish(feed, {one}, home) && publish(feed, {two}, home));
    JAGE_CHECK(bytes_of(p::join(feed, "index.json")) == index && bytes_of(p::join(feed, "index.sig")) == signature && bytes_of(p::join(home, "feeds-seen.json")) == seen);
    JAGE_CHECK(b::install_export(io, installed, error) && installed.manifest.platform == "parcel-feed");
    b::FeedIndex exports;
    JAGE_CHECK(b::read_feed_index(feed, {}, home, exports, error) && exports.packages.size() == 1);
    b::PackageFeedIndex packages;
    bool present = false;
    JAGE_CHECK(b::read_package_feed(feed, {}, home, packages, present, error) && present && packages.access == "public" && packages.generation == 2 && packages.packages.size() == 2);
    JAGE_CHECK(packages.packages.size() == 2 && packages.packages[0].file == "tone-1.0.0.jagepackage" && packages.packages[0].description == "the package tone" &&
               packages.packages[0].sequence == 1 && packages.packages[1].sequence == 2);
    const std::string listing = bytes_of(p::join(feed, "packages.json"));
    JAGE_CHECK(listing.find(dir) == std::string::npos);

    // a version keeps its bytes: the same archive again changes nothing, other bytes under its name are refused
    JAGE_CHECK(publish(feed, {one}, home) && bytes_of(p::join(feed, "packages.json")) == listing);
    const std::string other = pack(p::join(dir, "other"), "tone", "1.0.0", "[]", "other bytes");
    JAGE_CHECK(!publish(feed, {other}, home, &error) && has(error, "holds tone 1.0.0 with other bytes"));

    // the generation read is remembered apart from the export index's; an older package index, validly signed, is refused until forgotten
    JAGE_CHECK(b::check_package_feed_generation(home, b::feed_location(feed), packages, true, error));
    JAGE_CHECK(bytes_of(p::join(home, "feeds-seen.json")) == seen && bytes_of(p::join(home, "package-feeds-seen.json")) != "<absent>");
    b::PackageFeedIndex older = packages;
    older.generation = 1;
    JAGE_CHECK(!b::check_package_feed_generation(home, b::feed_location(feed), older, false, error) && has(error, "at generation 1, and this user has read generation 2"));
    JAGE_CHECK(b::forget_feed_generations(home, b::feed_location(feed), error) && b::check_package_feed_generation(home, b::feed_location(feed), older, false, error));

    // an index signed with the class's key that names a file outside the feed is refused, and so is an archive that is a link out of the feed
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(development_seed("public"), key));
    const auto signed_by_class = [&](const std::string& text) {
        return std::vector<std::string>{key.sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + " public\n"};
    };
    b::PackageFeedIndex read, climbing = packages;
    climbing.packages[0].file = "../tone-1.0.0.jagepackage";
    const std::string fair = b::write_package_feed(packages), climbs = b::write_package_feed(climbing);
    JAGE_CHECK(b::parse_package_feed(fair, signed_by_class(fair), {}, home, read, error) && read.packages.size() == 2);
    JAGE_CHECK(!b::parse_package_feed(climbs, signed_by_class(climbs), {}, home, read, error) && has(error, "has no valid file"));

    // one changed byte, the export key's signature, and a class the signature line, the class member and an entry disagree on
    const auto signed_with = [](std::string_view seed, std::string_view access, const std::string& text) {
        b::SigningKey k;
        JAGE_CHECK(b::SigningKey::from_hex(seed, k));
        return std::vector<std::string>{k.sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + " " + std::string(access) + "\n"};
    };
    std::string changed = fair;
    changed[changed.find("the package tone")] = 'T';
    JAGE_CHECK(!b::parse_package_feed(changed, signed_by_class(fair), {}, home, read, error) && has(error, "does not verify with the key of class public"));
    const std::string export_seed = jage::core::sha256("JAGE development export package key of the public class; published in the engine source").hex();
    JAGE_CHECK(!b::parse_package_feed(fair, signed_with(export_seed, "public", fair), {}, home, read, error) && has(error, "does not verify with the key of class public"));
    JAGE_CHECK(!b::parse_package_feed(fair, signed_with(development_seed("licensed"), "licensed", fair), {}, home, read, error) && has(error, "of class public is signed with the key of class licensed"));
    b::PackageFeedIndex mixed = packages;
    mixed.packages[1].access = "licensed";
    const std::string mixed_text = b::write_package_feed(mixed);
    JAGE_CHECK(!b::parse_package_feed(mixed_text, signed_by_class(mixed_text), {}, home, read, error) && has(error, "is of class licensed in the package index of class public"));
    // a folder feed keeps its class: an index of another class at a location read before is refused until forgotten
    JAGE_CHECK(b::check_package_feed_generation(home, b::feed_location(feed), packages, true, error));
    b::PackageFeedIndex licensed = packages;
    licensed.access = "licensed";
    JAGE_CHECK(!b::check_package_feed_generation(home, b::feed_location(feed), licensed, false, error) && has(error, "a folder feed holds one class"));
    JAGE_CHECK(b::forget_feed_generations(home, b::feed_location(feed), error) && b::check_package_feed_generation(home, b::feed_location(feed), licensed, false, error));
    const std::string linked = p::join(feed, "tone-1.1.0.jagepackage");
    JAGE_CHECK(p::rename(linked, p::join(dir, "moved-away.jagepackage")) && p::create_directories(p::join(dir, "elsewhere")) &&
               p::create_directory_link(p::join(dir, "elsewhere"), linked));
    std::string archive;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(!b::package_feed_archive(feed, packages.packages[1], archive, bytes, error) && has(error, "is a link"));
    JAGE_CHECK(!publish(feed, {two}, home, &error) && has(error, "is a link"));
    // a held version whose file in the feed was damaged gets its signed bytes back when published again
    JAGE_CHECK(p::write_text(p::join(feed, "tone-1.0.0.jagepackage"), "damaged"));
    JAGE_CHECK(publish(feed, {one}, home));
    JAGE_CHECK(b::package_feed_archive(feed, packages.packages[0], archive, bytes, error));

    // the service reads the two indexes of a class apart: a packages.json that does not read leaves the export side served as it was
    JAGE_CHECK(p::write_text(p::join(feed, "packages.json"), "not an index") && p::create_directories(p::join(dir, "service")));
    Service s(p::join(dir, "service"), {{"public", feed}}, {{"pub", {"public"}}});
    if (s.ok) {
        http::Response r;
        s.service.answer(get("/v1/index", s.token(0)), r);
        JAGE_CHECK(r.status == 200 && has(body(r), "\"class\": \"public\"") && has(body(r), exports.packages[0].file));
        s.service.answer(get("/v1/packages/public/" + exports.packages[0].file, s.token(0)), r);
        JAGE_CHECK(r.status == 200 && r.body.size() == exports.packages[0].size);
        s.service.answer(get("/v1/package-index", s.token(0)), r);
        JAGE_CHECK(r.status == 200 && has(body(r), "\"feeds\": []"));
    }
    b::unregister_exporter("parcel-feed");
}

// An account sees the package index of each class it holds and only the names of the licensed class; the archive route answers a missing class with 404.
// Over the loopback the client searches, adds and restores with step records and refuses an older index.
JAGE_TEST(package_feed, an_account_gets_only_its_classes) {
    const jage::test::TempDir temp("package-feed-service", false);
    const std::string dir = temp.path(), publisher = p::join(dir, "publisher"), pub_feed = p::join(dir, "feeds/public"), lic_feed = p::join(dir, "feeds/licensed");
    JAGE_CHECK(publish(pub_feed, {pack(dir, "tone", "1.0.0")}, publisher) && publish(pub_feed, {pack(dir, "tone", "1.1.0")}, publisher));
    const std::string index_one = bytes_of(p::join(pub_feed, "packages.json")), signature_one = bytes_of(p::join(pub_feed, "packages.sig"));
    JAGE_CHECK(publish(pub_feed, {pack(dir, "tone", "1.2.0")}, publisher));
    JAGE_CHECK(publish(lic_feed, {pack(p::join(dir, "lic"), "kiln", "2.0.0", "[]", {}, "licensed", development_seed("licensed"))}, publisher));
    JAGE_CHECK(!p::exists(p::join(pub_feed, "index.json")) && !p::exists(p::join(lic_feed, "index.json")));
    Service s(dir, {{"public", pub_feed}, {"licensed", lic_feed}}, {{"pub", {"public"}}, {"lic", {"licensed", "public"}}});
    if (!s.ok) return;
    const std::string pub = s.token(0), lic = s.token(1);
    http::Response r, missing;

    s.service.answer(get("/v1/package-index", pub), r);
    const std::string pub_view = body(r);
    JAGE_CHECK(r.status == 200 && has(pub_view, "\"format\": \"jage-package-feed-view\"") && has(pub_view, "\"account\": \"pub\"") && has(pub_view, "tone-1.2.0.jagepackage"));
    JAGE_CHECK(has(pub_view, "\"licensed_packages\"") && has(pub_view, "\"kiln\"") && pub_view.find("kiln-2.0.0") == std::string::npos && pub_view.find("\"class\": \"licensed\"") == std::string::npos);
    s.service.answer(get("/v1/package-index", lic), r);
    JAGE_CHECK(r.status == 200 && has(body(r), "kiln-2.0.0.jagepackage") && has(body(r), "tone-1.2.0.jagepackage") && body(r).find("licensed_packages") == std::string::npos);
    // the export route lists no class of project packages alone
    s.service.answer(get("/v1/index", pub), r);
    JAGE_CHECK(r.status == 200 && has(body(r), "\"feeds\": []"));
    s.service.answer(get("/v1/packages/public/none-9.9.9.jagepackage", pub), missing);
    JAGE_CHECK(missing.status == 404);
    s.service.answer(get("/v1/packages/licensed/kiln-2.0.0.jagepackage", pub), r);
    JAGE_CHECK(same(r, missing));
    s.service.answer(get("/v1/packages/licensed/kiln-2.0.0.jagepackage", lic), r);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(r.status == 200 && p::read_file(p::join(lic_feed, "kiln-2.0.0.jagepackage"), bytes) && r.body == bytes);
    s.service.answer(get("/v1/packages/public/tone-1.0.0.jagepackage", pub), r);
    JAGE_CHECK(r.status == 200 && p::read_file(p::join(pub_feed, "tone-1.0.0.jagepackage"), bytes) && r.body == bytes);
    JAGE_CHECK(has(bytes_of(p::join(s.state, "audit.jsonl")), "\"event\":\"package-index\""));

    jage::test::Thread serving([&] { s.service.serve(s.stop); });
    const std::string game = make_game(dir), home = p::join(dir, "home");
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", home}, {"JAGE_PACKAGES_DIR", p::join(dir, "store")}};
    const p::ProcessResult found = cli({"package", "search", "--project", game, "--from", s.url, "--token-file", s.token_files[0], "--json"}, env);
    JAGE_CHECK(found.exit_code == 0 && has(found.stdout_text, "\"candidate\": \"1.2.0\"") && has(found.stdout_text, "\"state\": \"available\"") &&
               has(found.stdout_text, "\"state\": \"needs-licence\"") && has(found.stdout_text, "\"reachable\": true"));
    const p::ProcessResult refused = cli({"package", "add", "kiln", "--project", game, "--from", s.url, "--token-file", s.token_files[0]}, env);
    JAGE_CHECK(refused.exit_code == 1 && has(refused.stdout_text, "in the licensed class, which this account does not hold"));
    const p::ProcessResult added = cli({"package", "add", "tone@1.0.0", "--project", game, "--from", s.url, "--token-file", s.token_files[0], "--progress"}, env);
    JAGE_CHECK(added.exit_code == 0 && has(added.stdout_text, "{\"progress\":{\"step\":\"download tone-1.0.0.jagepackage\"") && has(added.stdout_text, "\"ok\":true"));
    JAGE_CHECK(has(lock_text(game), "\"location\": \"" + s.url + "\""));
    const p::ProcessResult restored = cli({"package", "restore", "--project", game, "--from", s.url, "--token-file", s.token_files[0], "--progress"},
                                          {{"JAGE_EXPORT_HOME", p::join(dir, "home2")}, {"JAGE_PACKAGES_DIR", p::join(dir, "store2")}});
    JAGE_CHECK(restored.exit_code == 0 && has(restored.stdout_text, "\"step\":\"install tone 1.0.0\"") && has(restored.stdout_text, "\"current\""));
    // the client remembered generation 3 of the public index; the older one, validly signed, is refused
    JAGE_CHECK(p::write_text(p::join(pub_feed, "packages.json"), index_one) && p::write_text(p::join(pub_feed, "packages.sig"), signature_one));
    const p::ProcessResult older = cli({"package", "search", "--project", game, "--from", s.url, "--token-file", s.token_files[0]}, env);
    JAGE_CHECK(older.exit_code == 1 && has(older.stdout_text, "at generation 2, and this user has read generation 3"));

    // one token goes to one feed service: two --from URLs with one token file, a pin or JAGE_EXPORT_TOKEN are a usage error that dials neither
    JAGE_CHECK(p::create_directories(p::join(dir, "mirror")));
    Service mirror(p::join(dir, "mirror"), {{"public", pub_feed}}, {{"pub", {"public"}}});
    jage::test::Thread mirroring([&] { if (mirror.ok) mirror.service.serve(mirror.stop); });
    const std::string audit = bytes_of(p::join(s.state, "audit.jsonl")), mirror_audit = bytes_of(p::join(mirror.state, "audit.jsonl"));
    const p::ProcessResult two_urls = cli({"package", "search", "--project", game, "--from", s.url, "--from", mirror.url, "--token-file", s.token_files[0]}, env);
    JAGE_CHECK(two_urls.exit_code == 2 && has(two_urls.stdout_text, "go to one feed service"));
    std::vector<std::pair<std::string, std::string>> with_env = env;
    with_env.emplace_back("JAGE_EXPORT_TOKEN", s.token_files[0]);
    const p::ProcessResult from_env = cli({"package", "restore", "--project", game, "--from", s.url, "--from", mirror.url}, with_env);
    JAGE_CHECK(from_env.exit_code == 2 && has(from_env.stdout_text, "go to one feed service"));
    const std::string pin(64, 'a');
    const p::ProcessResult pinned = cli({"package", "search", "--project", game, "--from", s.url, "--from", mirror.url, "--pin", pin}, env);
    JAGE_CHECK(pinned.exit_code == 2 && has(pinned.stdout_text, "go to one feed service"));
    JAGE_CHECK(bytes_of(p::join(s.state, "audit.jsonl")) == audit && bytes_of(p::join(mirror.state, "audit.jsonl")) == mirror_audit);

    // a service that answers 404 on the route is a note, unless this user read project packages from its address before
    http::Server before;
    std::string error;
    std::atomic<bool> before_stop{false};
    JAGE_CHECK(before.listen("127.0.0.1", 0, nullptr, error));
    jage::test::Thread serving_before([&] {
        before.run([](const http::Request&, http::Response& res) { res.status = 404; }, [](const http::Request&, std::uint64_t, http::Response&) { return 0; }, http::ServerOptions{},
                   [&] { return before_stop.load(); });
    });
    const std::string before_url = "http://127.0.0.1:" + std::to_string(before.port()), home3 = p::join(dir, "home3");
    const std::vector<std::pair<std::string, std::string>> env3 = {{"JAGE_EXPORT_HOME", home3}, {"JAGE_PACKAGES_DIR", p::join(dir, "store3")}};
    const p::ProcessResult none = cli({"package", "search", "--project", game, "--from", before_url, "--token-file", s.token_files[0], "--json"}, env3);
    JAGE_CHECK(none.exit_code == 0 && has(none.stdout_text, "this feed service serves no project packages"));
    JAGE_CHECK(write(p::join(home3, "package-feeds-seen.json"),
                     R"({"format": "jage-package-feeds-seen", "version": 1, "seen": [{"location": ")" + before_url + R"(", "class": "public", "generation": 3}]})" "\n"));
    const p::ProcessResult rolled_back = cli({"package", "search", "--project", game, "--from", before_url, "--token-file", s.token_files[0]}, env3);
    JAGE_CHECK(rolled_back.exit_code == 1 && has(rolled_back.stdout_text, "served project packages of class public at generation 3") &&
               has(rolled_back.stdout_text, "jage export feeds forget " + before_url));
    before_stop = true;
    mirror.stop = true;
    s.stop = true;
}

// search, outdated and info have one bound for the run: five feed services that take the connection and never answer cost it once, a fast service
// after them is read, the silent ones are named with the bound and a refused one with its own reason; a bad --timeout or one on add is a usage error.
JAGE_TEST(package_feed, a_search_outdated_and_info_run_has_one_bound_over_every_feed) {
    namespace j = jage::core::json;
    const jage::test::TempDir temp("package-feed-bound", false);
    const std::string dir = temp.path(), publisher = p::join(dir, "publisher"), pub_feed = p::join(dir, "feeds/public");
    JAGE_CHECK(publish(pub_feed, {pack(dir, "tone", "1.0.0")}, publisher));
    Service s(dir, {{"public", pub_feed}}, {{"pub", {"public"}}});
    if (!s.ok) return;
    jage::test::Thread serving([&] { s.service.serve(s.stop); });
    const std::string game = make_game(dir), home = p::join(dir, "home");
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", home}, {"JAGE_PACKAGES_DIR", p::join(dir, "store")}};
    std::string error;
    JAGE_CHECK(b::add_feed_source(home, b::FeedSource{"service", s.url, s.token_files[0], {}}, error));
    JAGE_CHECK(cli({"package", "add", "tone", "--project", game}, env).exit_code == 0);
    // listening, never accepting: a connection lands in the backlog and no byte ever comes back
    p::TcpListener silent[5];
    std::vector<std::string> silent_urls;
    for (p::TcpListener& l : silent) {
        JAGE_CHECK(l.listen("127.0.0.1", 0));
        silent_urls.push_back("http://127.0.0.1:" + std::to_string(l.port()));
    }
    // a port nobody listens on: the connection is refused at once, a reason of its own and no time-out
    std::string refused_url;
    {
        p::TcpListener gone;
        JAGE_CHECK(gone.listen("127.0.0.1", 0));
        refused_url = "http://127.0.0.1:" + std::to_string(gone.port());
    }
    std::vector<b::FeedSource> sources;
    JAGE_CHECK(b::read_feed_sources(home, sources, error));
    for (std::size_t i = 0; i < silent_urls.size(); ++i) sources.insert(sources.begin() + static_cast<std::ptrdiff_t>(i), b::FeedSource{"silent-" + std::to_string(i), silent_urls[i], s.token_files[0], {}});
    sources.insert(sources.begin(), b::FeedSource{"refused", refused_url, s.token_files[0], {}});
    for (const b::FeedSource& f : sources) (void)b::remove_feed_source(home, f.name, error);
    for (const b::FeedSource& f : sources) JAGE_CHECK(b::add_feed_source(home, f, error));
    const auto run = [&](std::vector<std::string> args, j::Value& out) {
        const std::vector<std::string_view> list(args.begin(), args.end());
        const std::int64_t start = p::monotonic_ns();
        p::ProcessResult r;
        if (!p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, list, r, {}, env)) r.exit_code = -1;
        const double seconds = static_cast<double>(p::monotonic_ns() - start) / 1e9;
        j::ParseError e;
        JAGE_CHECK(r.exit_code == 0 && j::parse(r.stdout_text, out, e));
        if (r.exit_code != 0) std::printf("    %s\n", r.stdout_text.c_str());
        // five silent services read one after another would take five bounds, 10 s; the run waits the one bound, 2 s
        (void)jage::test::hang_guard(args[1] + " with five silent feed services", seconds, 9.0, "s");
        const j::Value* notes = out.find("notes");
        JAGE_CHECK(notes != nullptr && notes->type() == j::Type::Array);
        if (notes == nullptr || notes->type() != j::Type::Array) return;
        for (const std::string& url : silent_urls) {
            const std::string want = "the feed " + url + " is not reachable: the feed service " + url + " did not answer within the run's bound of 2 s (--timeout)";
            const bool named = std::ranges::count_if(notes->as_array(), [&](const j::Value& n) { return n.as_string() == want; }) == 1;
            JAGE_CHECK(named);
            if (!named) std::printf("    %s\n", j::write(*notes).c_str());
        }
        const std::string refused_note = "the feed " + refused_url + " is not reachable: the feed service " + refused_url + " does not answer";
        JAGE_CHECK(std::ranges::count_if(notes->as_array(), [&](const j::Value& n) { return n.as_string() == refused_note; }) == 1);
        JAGE_CHECK(notes->as_array().size() == silent_urls.size() + 1);
        if (notes->as_array().size() != silent_urls.size() + 1 || r.exit_code != 0) std::printf("    %s\n", r.stdout_text.c_str());
    };
    j::Value found, info, outdated;
    run({"package", "search", "--project", game, "--timeout", "2", "--json"}, found);
    std::size_t reachable = 0, unreachable = 0;
    if (const j::Value* feeds = found.find("feeds"); feeds != nullptr && feeds->type() == j::Type::Array)
        for (const j::Value& f : feeds->as_array()) {
            const bool up = f.find("reachable") != nullptr && f.find("reachable")->as_bool();
            const std::string location = f.find("location") != nullptr ? f.find("location")->as_string() : std::string();
            if (up && location == s.url) ++reachable;
            if (!up && std::ranges::find(silent_urls, location) != silent_urls.end()) ++unreachable;
        }
    JAGE_CHECK(reachable == 1 && unreachable == 5 && has(j::write(found), "\"name\": \"tone\""));
    run({"package", "info", "tone", "--project", game, "--timeout", "2", "--json"}, info);
    JAGE_CHECK(has(j::write(info), "\"version\": \"1.0.0\""));
    run({"package", "outdated", "--project", game, "--timeout", "2", "--json"}, outdated);
    JAGE_CHECK(has(j::write(outdated), "\"locked\": \"1.0.0\"") && has(j::write(outdated), "\"candidate\": \"1.0.0\""));
    for (const char* bad : {"0", "3601", "two", "-1", ""})
        JAGE_CHECK(cli({"package", "search", "--project", game, "--timeout", bad}, env).exit_code == 2);
    JAGE_CHECK(cli({"package", "add", "tone", "--project", game, "--timeout", "2"}, env).exit_code == 2);
    JAGE_CHECK(cli({"package", "info", pub_feed + "/tone-1.0.0.jagepackage", "--timeout", "2"}, env).exit_code == 2);
    s.stop = true;
}

// A name two feeds offer, or two classes of one feed, is refused when resolved, naming both; a row's feed pins it, also for a name the project
// reaches only through another package, and two classes of one feed stay refused since a pin names a location.
JAGE_TEST(package_feed, a_name_with_two_origins_is_refused) {
    const jage::test::TempDir temp("package-feed-origins", false);
    const std::string dir = temp.path(), publisher = p::join(dir, "publisher"), folder = p::join(dir, "feeds/local"), lic_feed = p::join(dir, "feeds/licensed"),
                      pub_feed = p::join(dir, "feeds/public");
    JAGE_CHECK(publish(folder, {pack(dir, "glyphs", "1.0.0"), pack(dir, "ui", "1.0.0", R"([{"name":"glyphs","range":{"from":"1.0.0","below":"2.0.0"}}])")}, publisher));
    JAGE_CHECK(publish(lic_feed, {pack(p::join(dir, "lic"), "glyphs", "1.0.0", "[]", "licensed glyphs", "licensed", development_seed("licensed"))}, publisher));
    JAGE_CHECK(publish(pub_feed, {pack(p::join(dir, "pub"), "glyphs", "1.0.0", "[]", "public glyphs of the service")}, publisher));
    Service s(dir, {{"licensed", lic_feed}, {"public", pub_feed}}, {{"lic", {"licensed"}}});
    if (!s.ok) return;
    jage::test::Thread serving([&] { s.service.serve(s.stop); });
    const std::string game = make_game(dir), home = p::join(dir, "home");
    std::string error;
    JAGE_CHECK(b::add_feed_source(home, b::FeedSource{"local", folder, {}, {}}, error));
    JAGE_CHECK(b::add_feed_source(home, b::FeedSource{"service", s.url, s.token_files[0], {}}, error));
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", home}, {"JAGE_PACKAGES_DIR", p::join(dir, "store")}};
    const std::string local = b::feed_location(folder);

    const p::ProcessResult two = cli({"package", "add", "glyphs", "--project", game}, env);
    JAGE_CHECK(two.exit_code == 1 && has(two.stdout_text, "glyphs is offered by " + local + " (public) and by " + s.url + " (licensed)") && has(two.stdout_text, "pin one with \"feed\""));
    const p::ProcessResult through = cli({"package", "add", "ui", "--project", game}, env);
    JAGE_CHECK(through.exit_code == 1 && has(through.stdout_text, "glyphs is offered by"));
    JAGE_CHECK(lock_text(game) == "<absent>");

    const auto rows = [&](const std::string& rows_text) {
        namespace j = jage::core::json;
        j::Value doc, list;
        j::ParseError e;
        JAGE_CHECK(j::parse(bytes_of(p::join(game, "project.json")), doc, e) && j::parse(rows_text, list, e));
        doc.set("dependencies", std::move(list));
        JAGE_CHECK(p::write_text(p::join(game, "project.json"), j::write(doc)));
    };
    rows(R"([{"name": "glyphs", "range": {"from": "1.0.0", "below": "2.0.0"}, "feed": ")" + s.url + R"("}])");
    const p::ProcessResult pinned = cli({"package", "resolve", "--project", game}, env);
    JAGE_CHECK(pinned.exit_code == 0 && has(lock_text(game), "\"location\": \"" + s.url + "\"") && has(lock_text(game), "\"class\": \"licensed\""));
    rows(R"([{"name": "glyphs", "range": {"from": "1.0.0", "below": "2.0.0"}, "feed": ")" + local + R"("}])");
    const p::ProcessResult local_pin = cli({"package", "resolve", "--project", game}, env);
    JAGE_CHECK(local_pin.exit_code == 0 && has(lock_text(game), "\"class\": \"public\"") && lock_text(game).find(s.url) == std::string::npos);
    // the pin of glyphs, a row of its own, lets ui through
    const p::ProcessResult with_pin = cli({"package", "add", "ui", "--project", game}, env);
    JAGE_CHECK(with_pin.exit_code == 0 && has(lock_text(game), "\"name\": \"ui\""));

    // the service grants its public class too: glyphs in two classes of one feed, which a pin on that feed does not separate
    JAGE_CHECK(b::change_feed_account(s.state, b::FeedAccountChange::Grant, "lic", "public", "operator", s.now, error));
    rows(R"([{"name": "glyphs", "range": {"from": "1.0.0", "below": "2.0.0"}, "feed": ")" + s.url + R"("}])");
    const p::ProcessResult classes = cli({"package", "resolve", "--project", game}, env);
    JAGE_CHECK(classes.exit_code == 1 && has(classes.stdout_text, "glyphs is offered by " + s.url + " in two classes, licensed and public"));
    s.stop = true;
}

// A yank of a vendor class is signed with the key that verifies its index, names a version the feed holds, takes 1 to 200 characters of UTF-8 as its
// reason, and steps the generation once per change; the command reads 1.0 as no version.
JAGE_TEST(package_feed, a_yank_needs_the_index_key_and_steps_the_generation_once) {
    const jage::test::TempDir temp("package-feed-yank", false);
    const std::string dir = temp.path(), feed = p::join(dir, "acme-feed"), home = p::join(dir, "home"), key_file = p::join(dir, "acme.json");
    const std::string seed(64, '7'), other(64, '8');
    b::SigningKey key;
    std::string error;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key) && write(key_file, b::write_export_key_file(b::ExportKey{"nda:acme", key.public_hex(), false})));
    b::YankResult r;
    {
        const EnvVar signing("JAGE_PACKAGE_SIGNING_KEY", seed);
        b::PublishResult published;
        const std::vector<std::string> archives{pack(dir, "kit", "1.0.0", "[]", {}, "nda:acme", seed)};
        JAGE_CHECK(b::publish_packages(feed, archives, key_file, home, published, error));
        JAGE_CHECK(!b::yank_package(feed, "kit", "9.9.9", "broken", false, key_file, home, r, error) && has(error, "holds no kit 9.9.9"));
        JAGE_CHECK(!b::yank_package(feed, "kit", "1.0.0", std::string(201, 'x'), false, key_file, home, r, error) && has(error, "1 to 200 characters"));
        JAGE_CHECK(!b::yank_package(feed, "kit", "1.0.0", "bad \xC3", false, key_file, home, r, error) && has(error, "1 to 200 characters"));
        std::string umlauts;
        for (int i = 0; i < 200; ++i) umlauts += "\xC3\xA4";
        JAGE_CHECK(b::yank_package(feed, "kit", "1.0.0", umlauts, false, key_file, home, r, error) && r.generation == published.generation + 1 && r.entry.yanked == umlauts);
        JAGE_CHECK(b::yank_package(feed, "kit", "1.0.0", umlauts, false, key_file, home, r, error) && r.generation == published.generation + 1);
    }
    {
        const EnvVar signing("JAGE_PACKAGE_SIGNING_KEY", other);
        JAGE_CHECK(!b::yank_package(feed, "kit", "1.0.0", {}, true, key_file, home, r, error) && has(error, "is not the key of class nda:acme"));
    }
    const p::ProcessResult short_version = cli({"package", "yank", "kit@1.0", "--feed", feed, "--reason", "broken", "--key-file", key_file}, {{"JAGE_EXPORT_HOME", home}, {"JAGE_PACKAGE_SIGNING_KEY", seed}});
    JAGE_CHECK(short_version.exit_code == 1 && has(short_version.stdout_text, "takes a version of three numbers: 1.0"));
}
