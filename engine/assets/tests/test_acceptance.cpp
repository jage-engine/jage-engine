// Acceptance: a platform switch on a warm cache server, a corrupted texture.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "server_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {

std::string fixtures() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures"));
}

struct TempDir {
    jage::test::TempDir dir;
    std::string root;
    explicit TempDir(const char* tag) : dir(std::string("d22-") + tag), root(dir.path()) {}
};

a::Image gradient(std::uint32_t w, std::uint32_t h, std::uint8_t tint) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
        px[0] = static_cast<std::uint8_t>(x * 255 / (w - 1)); px[1] = static_cast<std::uint8_t>(y * 255 / (h - 1)); px[2] = tint; px[3] = 255;
    }
    return img;
}

// a project folder with the same sources every time: three textures, a document, a model and a sound
bool make_checkout(const std::string& root, const std::string& server_url) {
    const std::string assets = p::join(root, "assets");
    std::vector<std::uint8_t> bytes;
    if (!p::create_directories(p::join(assets, "textures")) || !p::create_directories(p::join(assets, "models")) || !p::create_directories(p::join(assets, "audio"))) return false;
    if (!p::write_file(p::join(assets, "textures/rock.png"), a::encode_png(gradient(48, 32, 40))) || !p::write_file(p::join(assets, "textures/moss_n.png"), a::encode_png(gradient(32, 32, 200))) || !p::write_file(p::join(assets, "textures/sky.png"), a::encode_png(gradient(64, 16, 90)))) return false;
    if (!p::write_text(p::join(assets, "level.json"), "{\"type\":\"scene\"}")) return false;
    if (!p::read_file(p::join(fixtures(), "model/scene.glb"), bytes) || !p::write_file(p::join(assets, "models/scene.glb"), bytes)) return false;
    if (!p::read_file(p::join(fixtures(), "audio/tone16.wav"), bytes) || !p::write_file(p::join(assets, "audio/tone.wav"), bytes)) return false;
    return p::write_text(p::join(root, "cache-server.txt"), a::testing::cache_server_file(server_url));
}

// The texture asset's blob for a platform profile, through the project's cache.
bool derive_for(a::Database& db, const a::AssetRecord& r, std::string_view profile, a::TextureBlob& blob) {
    a::Image img;
    a::TextureRole role = a::TextureRole::Color;
    if (!a::read_texture_image(db, r.id, img, role)) return false;
    std::vector<std::uint8_t> bytes;
    if (!p::read_file(p::join(r.intermediate_dir, r.intermediate_files.front()), bytes)) return false;
    const a::TextureTarget target = a::texture_target(img, role, profile, {}, {});
    std::string error;
    return a::derive_texture(db.derivations(), img, role, jage::core::sha256(bytes), target, blob, error);
}

}  // namespace

JAGE_TEST(d22_switch, a_platform_switch_on_a_warm_server_imports_and_encodes_nothing) {
    jage::jobs::start();
    TempDir tp("low");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string a_root = p::join(tp.root, "machine-a"), b_root = p::join(tp.root, "machine-b");
    JAGE_CHECK(make_checkout(a_root, server.url()) && make_checkout(b_root, server.url()));
    std::vector<std::string> blobs_a;
    const std::int64_t cold_start = p::monotonic_ns();
    {
        // the first machine imports cold and derives both platforms; its work lands on the server
        a::Database db(a_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 6 && db.imports_restored() == 0 && db.issues().empty());
        for (const a::AssetRecord& r : db.records()) {
            if (r.kind != a::Kind::Texture) continue;
            for (const char* profile : {"desktop", "low"}) {
                a::TextureBlob blob;
                JAGE_CHECK(derive_for(db, r, profile, blob));
                blobs_a.push_back(jage::core::sha256(a::serialize_texture(blob)).hex());
            }
        }
        JAGE_CHECK(db.derivations().misses() == 6);  // three textures, two platforms: every derivation was computed
    }
    const std::int64_t warm_start = p::monotonic_ns();
    const a::CacheServerStats warm = server.server().stats();
    JAGE_CHECK(warm.puts == 6 + 6);  // six intermediates and six texture blobs
    {
        // a fresh checkout: nothing imports, nothing encodes, on either platform
        a::Database db(b_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0 && db.imports_restored() == 6 && db.issues().empty());
        std::vector<std::string> blobs_b;
        for (const char* profile : {"desktop", "low"}) {
            for (const a::AssetRecord& r : db.records()) {
                if (r.kind != a::Kind::Texture) continue;
                a::TextureBlob blob;
                JAGE_CHECK(derive_for(db, r, profile, blob));
                blobs_b.push_back(jage::core::sha256(a::serialize_texture(blob)).hex());
            }
        }
        JAGE_CHECK(db.derivations().misses() == 0 && db.imports_run() == 0);
        // both machines hold the same bytes for every texture and platform
        JAGE_CHECK(blobs_b.size() == 6);
        std::vector<std::string> sorted_a = blobs_a, sorted_b = blobs_b;
        std::sort(sorted_a.begin(), sorted_a.end());
        std::sort(sorted_b.begin(), sorted_b.end());
        JAGE_CHECK(sorted_a == sorted_b);
    }
    std::printf("    cold machine %.0f ms (6 imports, 6 encodes), fresh checkout on the warm server %.0f ms (0 imports, 0 encodes)\n", static_cast<double>(warm_start - cold_start) / 1e6, static_cast<double>(p::monotonic_ns() - warm_start) / 1e6);
    jage::jobs::stop();
}

JAGE_TEST(d22_corrupt, a_corrupted_texture_shows_a_placeholder_and_one_validation_entry_while_the_rest_keeps_running) {
    jage::jobs::start();
    TempDir tp("corrupt");
    const std::string assets = p::join(tp.root, "assets");
    JAGE_CHECK(p::create_directories(assets));
    const std::vector<std::uint8_t> good = a::encode_png(gradient(32, 32, 120));
    std::vector<std::uint8_t> broken(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(good.size() / 2));  // the file ends inside its pixel data
    JAGE_CHECK(p::write_file(p::join(assets, "good.png"), good) && p::write_file(p::join(assets, "broken.png"), broken));
    JAGE_CHECK(p::write_text(p::join(assets, "level.json"), "{\"type\":\"scene\"}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto ok = db.find_path("good.png");
    const auto bad = db.find_path("broken.png");
    JAGE_CHECK(ok != nullptr && bad != nullptr && ok->imported && !bad->imported && !bad->error.empty());
    // exactly one entry in the validation list, naming the file and the reason
    JAGE_CHECK(db.issues().size() == 1 && db.issues()[0].path == "broken.png" && !db.issues()[0].reason.empty() && db.issues()[0].id == bad->id);
    // the placeholder stands in for the texture, the good one reads as itself
    a::Image img;
    a::TextureRole role = a::TextureRole::Normal;
    JAGE_CHECK(!a::read_texture_image(db, bad->id, img, role) && role == a::TextureRole::Color && img.width == 16 && img.pixels[0] == 255 && img.pixels[1] == 0 && img.pixels[2] == 255);
    a::Image real;
    JAGE_CHECK(a::read_texture_image(db, ok->id, real, role) && real.width == 32 && real.pixels == gradient(32, 32, 120).pixels);
    // the scene keeps running: more polls neither repeat the entry nor disturb the others, and a retry stays at one entry
    for (int i = 0; i < 3; ++i) { (void)db.poll(); db.scan(); }
    JAGE_CHECK(db.issues().size() == 1 && db.find_path("level.json")->imported);
    db.retry(bad->id);
    db.scan();
    JAGE_CHECK(db.issues().size() == 1);
    // fixing the file clears the entry and the placeholder gives way
    JAGE_CHECK(p::write_file(p::join(assets, "broken.png"), good));
    db.scan();
    JAGE_CHECK(db.issues().empty() && db.find_path("broken.png")->imported && a::read_texture_image(db, db.find_path("broken.png")->id, img, role) && img.width == 32);
    jage::jobs::stop();
}

JAGE_TEST(d22_deps, a_same_size_changed_buffer_reaches_the_server_under_a_new_key) {
    jage::jobs::start();
    TempDir tp("deps");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const auto checkout = [&](const char* name) {
        const std::string root = p::join(tp.root, name), props = p::join(root, "assets/props");
        JAGE_CHECK(p::create_directories(props));
        for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "model"), f), bytes) && p::write_file(p::join(props, f), bytes));
        }
        JAGE_CHECK(p::write_text(p::join(root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        return root;
    };
    const auto model_bytes = [](a::Database& db) {
        std::vector<std::uint8_t> bytes;
        const auto r = db.find_path("props/scene.gltf");
        if (r == nullptr || !p::read_file(p::join(r->intermediate_dir, "model.bin"), bytes)) bytes.clear();
        return bytes;
    };
    const std::string a_root = checkout("a");
    std::vector<std::uint8_t> first;
    {
        a::Database db(a_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 3 && db.imports_restored() == 0 && db.issues().empty() && db.save());
        first = model_bytes(db);
    }
    const std::uint64_t entries_first = server.server().stats().entries;
    // the buffer keeps its size and changes its content
    const std::string bin = p::join(a_root, "assets/props/scene.bin");
    std::vector<std::uint8_t> buffer;
    JAGE_CHECK(p::read_file(bin, buffer) && buffer.size() > 64);
    for (std::size_t i = 0; i < 64; ++i) buffer[i] ^= 0x15;
    p::sleep_ns(20000000);
    JAGE_CHECK(p::write_file(bin, buffer));
    std::vector<std::uint8_t> second;
    {
        a::Database db(a_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 2 && db.imports_restored() == 0);  // the buffer and the model
        second = model_bytes(db);
    }
    JAGE_CHECK(!first.empty() && !second.empty() && first != second);
    JAGE_CHECK(server.server().stats().entries == entries_first + 2);  // the buffer's pack and the model's pack, each under a new key
    // a fresh checkout with the changed buffer gets the changed model from the server, never the first one
    const std::string b_root = checkout("b");
    JAGE_CHECK(p::write_file(p::join(b_root, "assets/props/scene.bin"), buffer));
    {
        a::Database db(b_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0 && db.imports_restored() == 3 && model_bytes(db) == second);
    }
    jage::jobs::stop();
}
