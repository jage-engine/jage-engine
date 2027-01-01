// Material textures at bind from the project's derivations (manual 10, "Textures at bind").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/build/build.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#include "free_memory.hpp"

namespace rn = jage::renderer;
namespace as = jage::assets;

namespace {
// the commit lists the fixture's sources before its build, as jage assets scan lists them (manual 10, "Listing")
bool listed_build(const jage::build::BuildOptions& o, jage::build::BuildResult& r, std::string& error) {
    {
        as::Database db(o.project);
        if (!db.open()) { error = "the fixture's asset database did not open"; return false; }
        db.scan();
        if (!db.save()) { error = "the fixture's manifest was not written"; return false; }
    }
    return jage::build::build_project(o, r, error);
}


as::Image pattern(std::uint32_t size, std::uint8_t seed) {
    as::Image img;
    img.width = img.height = size;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        std::uint8_t* p = img.pixels.data() + (static_cast<std::size_t>(y) * size + x) * 4;
        p[0] = static_cast<std::uint8_t>(x * 4 + seed); p[1] = static_cast<std::uint8_t>(y * 4); p[2] = static_cast<std::uint8_t>((x ^ y) * 2); p[3] = 255;
    }
    return img;
}

// An uncompressed 32-bit TGA, top row first: its size follows from the dimensions alone.
std::vector<std::uint8_t> uncompressed_tga(const as::Image& img) {
    std::vector<std::uint8_t> out(18, 0);
    out[2] = 2;
    out[12] = static_cast<std::uint8_t>(img.width & 0xff); out[13] = static_cast<std::uint8_t>(img.width >> 8);
    out[14] = static_cast<std::uint8_t>(img.height & 0xff); out[15] = static_cast<std::uint8_t>(img.height >> 8);
    out[16] = 32;
    out[17] = 0x28;
    for (std::size_t i = 0; i + 4 <= img.pixels.size(); i += 4) {
        out.push_back(img.pixels[i + 2]); out.push_back(img.pixels[i + 1]); out.push_back(img.pixels[i]); out.push_back(img.pixels[i + 3]);
    }
    return out;
}

// Sets a source's stamp and returns it as a stat and a listing both read it back, -1 when they differ or fail.
std::int64_t force_stamp(const std::string& file, std::int64_t ns) {
    if (!jage::platform::set_modified_time(file, ns)) return -1;
    jage::platform::FileInfo st;
    std::vector<jage::platform::FileInfo> listed;
    if (!jage::platform::stat(file, st) || !jage::platform::list_directory(std::string(jage::platform::parent_path(file)), listed)) return -1;
    for (const jage::platform::FileInfo& f : listed) if (f.name == jage::platform::file_name(file)) return f.modified_ns == st.modified_ns && f.size == st.size ? st.modified_ns : -1;
    return -1;
}
// Whole seconds: one hour ahead of the wall clock cannot settle, one day back settles at the first read.
std::int64_t stamp_ahead() { return (jage::platform::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000; }
std::int64_t stamp_back() { return (jage::platform::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000; }

// A project of one Lit material whose base map is a 64 x 64 PNG (or the source given), imported, and a document of one renderer naming it.
// 1 where the device samples the BC formats a desktop or low build derives, 0 where it decodes them (a GL device samples none)
std::uint32_t bc_native(const jage::rhi::Device& d) { return d.supports_format(jage::rhi::Format::BC7Srgb, jage::rhi::TextureUsage::Sampled) ? 1u : 0u; }

struct Project {
    jage::test::TempDir folder_dir;
    std::string folder;
    std::string source = "textures/base.png";
    jage::scene::Project project;
    std::unique_ptr<as::Database> db;
    jage::scene::Document doc;
    bool ok = false;
    explicit Project(const char* tag, std::string source_path = "textures/base.png", std::vector<std::uint8_t> source_bytes = {}) : folder_dir(tag, false), folder(folder_dir.path()), source(std::move(source_path)) {
        std::string error;
        if (!jage::scene::Project::create(folder, "derived", error) || !project.open(folder, error)) { std::printf("    project: %s\n", error.c_str()); return; }
        const std::string assets = jage::platform::join(folder, "assets");
        (void)jage::platform::create_directories(jage::platform::join(assets, "textures"));
        (void)jage::platform::create_directories(jage::platform::join(assets, "materials"));
        if (source_bytes.empty()) source_bytes = as::encode_png(pattern(64, 0));
        if (!jage::platform::write_file(jage::platform::join(assets, source), source_bytes)) return;
        rn::MaterialAsset m;
        m.shader = "Lit";
        m.textures["_BaseMap"] = source;
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(m.to_json()))) return;
        if (!reopen()) return;
        const auto rec = db->find_path("materials/m.material.json");
        if (rec == nullptr) return;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
        doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        ok = true;
    }
    bool reopen() {
        if (db) (void)db->save();
        db = std::make_unique<as::Database>(folder);
        if (!db->open()) return false;
        db->scan();
        return db->find_path(source) != nullptr && db->find_path(source)->imported;
    }
};

struct Bind {
    std::unique_ptr<rn::Renderer> renderer;
    rn::TextureStore::DerivedStats stats;
    bool ok = false;
    Bind(jage::rhi::Device& device, Project& p, std::uint32_t mip_limit = 0) {
        renderer = std::make_unique<rn::Renderer>(device);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); return; }
        renderer->textures().set_mip_limit(mip_limit);
        ok = rn::bind_project_assets(*renderer, p.project, *p.db, p.doc, error);
        if (!ok) std::printf("    bind: %s\n", error.c_str());
        stats = renderer->textures().derived_stats();
    }
};

}  // namespace

JAGE_TEST(derivedtextures, a_loose_jpeg_plans_its_real_size_and_budget_without_a_decode) {
    Project p("derived-loose-jpeg");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    as::Image image = pattern(48, 0);
    image.height = 24;
    image.pixels.resize(image.row_bytes() * image.height);
    const std::string path = "textures/loose.jpg";
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.db->assets_dir(), path), as::encode_jpeg(image)));
    JAGE_CHECK(!p.db->find_path(path));
    const std::uint64_t before = as::images_decoded();
    for (const char* profile : {"desktop", "mobile-etc2"}) {
        rn::DerivedTexturePlan plan;
        JAGE_CHECK(rn::plan_derived_texture(*p.db, path, as::TextureRole::Color, true, plan, false, profile));
        JAGE_CHECK(plan.from_source && plan.width == 48 && plan.height == 24);
        JAGE_CHECK(plan.work_bytes == 48 * 24 * (2 * 4 + 32));
        JAGE_CHECK(as::images_decoded() == before);
    }
}

// A texture set's own file stays while one of its maps changes: the packed mask derives again, and every reader past the import reads the set.
// A texture without a set keeps the key its source's hash gave it.
JAGE_TEST(derivedtextures, a_texture_set_derives_again_when_one_of_its_maps_changes) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-texture-set");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const auto file = [&](const std::string& name) { return jage::platform::join(p.db->assets_dir(), "textures/" + name); };
    const auto grey = [](std::uint8_t seed) {
        as::Image img = pattern(64, seed);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) img.pixels[i + 1] = img.pixels[i + 2] = img.pixels[i];
        return img;
    };
    const as::Image tilted = pattern(64, 60);
    const std::vector<std::string> names = {"textures/crate_Metallic.png", "textures/crate_Roughness.png", "textures/crate_AmbientOcclusion.png"};
    for (std::size_t i = 0; i < names.size(); ++i) JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.db->assets_dir(), names[i]), as::encode_png(grey(static_cast<std::uint8_t>(i * 40)))));
    JAGE_CHECK(jage::platform::write_file(file("lid_Normal.png"), as::encode_png(tilted)) && jage::platform::write_file(file("lid_Opacity.png"), as::encode_png(grey(9))));
    std::vector<std::string> folders, left;
    const std::vector<as::TextureSet> sets = as::group_texture_files(names, folders, left);
    JAGE_CHECK(sets.size() == 1 && jage::platform::write_text(file("crate.textureset.json"), as::texture_set_json(sets.at(0))) && p.reopen());

    const std::string set = "textures/crate.textureset.json";
    const auto plan_of = [&](const std::string& path, as::TextureRole role, bool srgb) {
        rn::DerivedTexturePlan plan;
        JAGE_CHECK(rn::plan_derived_texture(*p.db, path, role, srgb, plan));
        return plan;
    };
    const auto texels = [&](const rn::DerivedTexturePlan& plan) {
        as::TextureBlob blob;
        std::string error;
        JAGE_CHECK(rn::derive_planned_texture(p.db->derivations(), plan, blob, error) && !blob.mips.empty());
        return blob.mips.empty() ? std::vector<std::uint8_t>{} : blob.mips.front().bytes;
    };
    const rn::DerivedTexturePlan first = plan_of(set, as::TextureRole::Mask, false), plain = plan_of("textures/base.png", as::TextureRole::Color, true);
    JAGE_CHECK(!first.from_source && first.width == 64);
    const std::vector<std::uint8_t> before = texels(first);

    // the key of a texture without a set is made of its source's hash alone, as it always was
    const auto rec = p.db->find_path("textures/base.png");
    const as::ManifestEntry* entry = p.db->manifest().find_path("textures/base.png");
    JAGE_CHECK(rec != nullptr && entry != nullptr && as::pixels_hash(*rec) == rec->content_hash && rec->metadata.find("pixels") == nullptr);
    if (rec != nullptr && entry != nullptr) {
        jage::core::Sha256Stream source, keyed;
        source.update("jage-texture-source 3\n" + std::string(rn::kBindTextureProfile) + "\n" + std::to_string(as::kTextureImporterVersion) + "\nrgba8\n" + rec->content_hash.hex() + jage::core::json::write(entry->settings));
        const jage::core::Sha256 input = source.finish();
        keyed.update(std::span<const std::uint8_t>(input.bytes));
        keyed.update(as::role_name(as::TextureRole::Color));
        JAGE_CHECK(plain.input == p.db->derivations().relaxed_key(keyed.finish()));
    }

    // without its import the set packs from its maps, to the same pixels under the same key
    const auto packed = p.db->find_path(set);
    JAGE_CHECK(packed != nullptr && packed->imported && !(as::pixels_hash(*packed) == packed->content_hash));
    as::Image mask, read, baked;
    as::TextureRole role{};
    JAGE_CHECK(packed != nullptr && as::read_texture_image(*p.db, packed->id, mask, role) && role == as::TextureRole::Mask);
    JAGE_CHECK(rn::project_texture_loaders(*p.db).load(set, read) && read.pixels == mask.pixels && rn::bake_texture_loader(*p.db)(set, baked) && baked.pixels == mask.pixels);
    JAGE_CHECK(packed != nullptr && jage::platform::remove_file(jage::platform::join(packed->intermediate_dir, packed->intermediate_files.front())));
    const rn::DerivedTexturePlan loose = plan_of(set, as::TextureRole::Mask, false);
    JAGE_CHECK(loose.from_source && loose.key == first.key);

    // another roughness, the set file untouched
    JAGE_CHECK(jage::platform::write_file(file("crate_Roughness.png"), as::encode_png(grey(200))) && p.reopen());
    const rn::DerivedTexturePlan second = plan_of(set, as::TextureRole::Mask, false);
    JAGE_CHECK(!(second.key == first.key) && texels(second) != before);
    JAGE_CHECK(plan_of("textures/base.png", as::TextureRole::Color, true).key == plain.key);

    // a turned green and another file's alpha reach the same readers
    const auto lid = p.db->find_path("textures/lid_Normal.png");
    jage::core::json::Value settings;
    jage::core::json::ParseError why;
    JAGE_CHECK(lid != nullptr && jage::core::json::parse(R"({"normal_green": "down", "alpha_map": "lid_Opacity.png"})", settings, why));
    const rn::DerivedTexturePlan stored = plan_of("textures/lid_Normal.png", as::TextureRole::Normal, false);
    const std::vector<std::uint8_t> as_stored = texels(stored);
    JAGE_CHECK(lid != nullptr && p.db->set_entry_settings(lid->id, settings) && p.reopen());
    JAGE_CHECK(rn::project_texture_loaders(*p.db).load("textures/lid_Normal.png", read) && rn::bake_texture_loader(*p.db)("textures/lid_Normal.png", baked) && baked.pixels == read.pixels);
    JAGE_CHECK(read.pixels.size() == tilted.pixels.size() && read.pixels[1] == 255 - tilted.pixels[1] && read.pixels[3] == grey(9).pixels[0] && read.pixels[0] == tilted.pixels[0]);
    const rn::DerivedTexturePlan turned = plan_of("textures/lid_Normal.png", as::TextureRole::Normal, false);
    JAGE_CHECK(!(turned.key == stored.key) && texels(turned) != as_stored);
    jage::jobs::stop();
}

// A cold cache derives on the jobs before the bind, a warm one binds from the cache alone, the import's intermediate unread.
JAGE_TEST(derivedtextures, a_bind_takes_the_cached_derivation_and_never_decodes_the_source) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-warm");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    {
        Bind cold(*dev, p);
        JAGE_CHECK(cold.ok && cold.stats.prederived == 1 && cold.stats.cache_hits == 1 && cold.stats.derived == 0 && cold.stats.bound == 1 && cold.stats.failed == 0);
        // BC7 levels with whole blocks: 64, 32, 16, 8 and 4 texels
        JAGE_CHECK(cold.stats.native == bc_native(*dev) && cold.renderer->textures().mip_count("textures/base.png") == 5);
    }
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan) && !plan.from_source && plan.target.format == jage::rhi::Format::BC7Srgb);
    // the intermediate overwritten with bytes no reader takes: a warm bind reads the cache alone
    const auto rec = p.db->find_path("textures/base.png");
    const std::vector<std::uint8_t> broken(16, 0);
    JAGE_CHECK(rec != nullptr && jage::platform::write_file(jage::platform::join(rec->intermediate_dir, rec->intermediate_files.front()), broken));
    Bind warm(*dev, p);
    JAGE_CHECK(warm.ok && warm.stats.prederived == 0 && warm.stats.cache_hits == 1 && warm.stats.derived == 0 && warm.stats.bound == 1);
    jage::jobs::stop();
}

// A source changed after its import derives from the source under a new key, also under its recorded size and stamp; the stale
// intermediate is not read.
JAGE_TEST(derivedtextures, a_source_changed_after_its_import_derives_again_from_the_source) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-stale", "textures/base.tga", uncompressed_tga(pattern(64, 0)));
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    const std::string file = jage::platform::join(p.folder, "assets/textures/base.tga");
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(file, ahead) == ahead);
    p.db->scan();
    const auto rec = p.db->find_path("textures/base.tga");
    JAGE_CHECK(rec != nullptr && rec->modified_ns == ahead && rec->size == 18 + 64 * 64 * 4);
    rn::DerivedTexturePlan before, after;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.tga", as::TextureRole::Color, true, before) && !before.from_source);
    // written again with other texels under the same size and stamp, no scan since: the index still names the old import
    JAGE_CHECK(jage::platform::write_file(file, uncompressed_tga(pattern(64, 9))) && force_stamp(file, ahead) == ahead);
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.tga", as::TextureRole::Color, true, after) && after.from_source && !(after.key == before.key));
    Bind b(*dev, p);
    JAGE_CHECK(b.ok && b.stats.prederived == 1 && b.stats.cache_hits == 1 && b.stats.bound == 1);
    jage::jobs::stop();
}

// A rewrite under another stamp derives from its new bytes, which the plan reads itself: the database reads nothing for it.
JAGE_TEST(derivedtextures, a_source_with_another_stamp_derives_from_its_new_bytes) {
    Project p("derived-textures-restamped");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan before, after, fresh;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, before) && !before.from_source);
    const std::string file = jage::platform::join(p.folder, "assets/textures/base.png");
    const std::int64_t back = stamp_back();
    JAGE_CHECK(jage::platform::write_file(file, as::encode_png(pattern(64, 9))) && force_stamp(file, back) == back);
    const std::uint64_t reads = p.db->sources_read();
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, after) && after.from_source && !(after.key == before.key));
    JAGE_CHECK(p.db->sources_read() == reads);
    // the key of the new bytes: what a project imported from them plans
    JAGE_CHECK(p.reopen() && rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, fresh) && !fresh.from_source && fresh.key == after.key);
}

// A mip limit of two binds the derivation's lower levels; the two left out go to their files as encoded bytes, nothing is decoded.
JAGE_TEST(derivedtextures, a_mip_limit_leaves_the_top_levels_of_the_derivation_out_undecoded) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-limit");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    Bind b(*dev, p, 2);
    JAGE_CHECK(b.ok && b.stats.native == bc_native(*dev) && b.stats.decoded == 1 - bc_native(*dev));
    JAGE_CHECK(b.renderer->textures().mip_count("textures/base.png") == 3 && b.renderer->textures().size("textures/base.png")[0] == 64);
    // BC7 is a byte a texel: the 64 and 32 levels
    JAGE_CHECK(b.renderer->textures().mip_limit_stats().spilled_bytes == 64 * 64 + 32 * 32);
    jage::jobs::stop();
}

// The pass before the bind keeps its work bytes under what is free: room for one plan derives one at a time.
JAGE_TEST(derivedtextures, the_derivations_before_a_bind_stay_within_what_is_free) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-budget");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    std::vector<rn::DerivedTexturePlan> plans;
    for (int i = 0; i < 3; ++i) {
        rn::DerivedTexturePlan q = plan;
        q.target.quality = i;
        q.key = as::texture_derivation_key(q.input, q.target);
        plans.push_back(std::move(q));
    }
    const jage::test::TempDir dir_tmp_1("derived-textures-budget-cache", false);
    const std::string& dir = dir_tmp_1.path();
    as::DerivationCache cache(dir);
    const auto room = jage::test::room_of(plan.work_bytes);
    const rn::PrederiveResult one = rn::prederive_textures(cache, plans, {.room = room.get()});
    JAGE_CHECK(one.planned == 3 && one.missing == 3 && one.derived == 3 && one.failed == 0 && one.peak_work_bytes == plan.work_bytes);
    const rn::PrederiveResult again = rn::prederive_textures(cache, plans, {.room = room.get()});
    JAGE_CHECK(again.missing == 0 && again.derived == 0);
    // with room for all of them no number holds the second one back
    for (rn::DerivedTexturePlan& q : plans) q.work_bytes = std::uint64_t{5} << 30;
    const auto wide = jage::test::room_of(std::uint64_t{64} << 30);
    std::uint64_t peak = 0;
    for (int round = 0; round < 50 && peak <= plans[0].work_bytes; ++round) {
        const jage::test::TempDir fresh("derived-textures-wide-cache", false);
        as::DerivationCache empty(fresh.path());
        const rn::PrederiveResult side = rn::prederive_textures(empty, plans, {.room = wide.get()});
        JAGE_CHECK(side.derived == 3 && wide->held() == 0);
        peak = std::max(peak, side.peak_work_bytes);
    }
    JAGE_CHECK(jage::jobs::worker_count() < 2 || peak > plans[0].work_bytes);
    // false ends the batch between two plans
    const jage::test::TempDir cut_dir("derived-textures-cut-cache", false);
    as::DerivationCache cut(cut_dir.path());
    std::size_t asked = 0;
    const rn::PrederiveResult part = rn::prederive_textures(cut, plans, {.room = room.get(), .go_on = [&](std::size_t begun, std::size_t missing, std::string_view asset) {
        ++asked;
        return missing == 3 && begun == 0 && asset == "textures/base.png";
    }});
    JAGE_CHECK(part.missing == 3 && part.derived == 1 && part.failed == 0 && asked == 2);
    jage::jobs::stop();
}

// Bug: after one entry of any kind that the cache did not take, a build derived no texture any more and named the first one as missing.
JAGE_TEST(derivedtextures, an_entry_the_cache_did_not_take_leaves_the_textures_theirs) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-open");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    std::vector<rn::DerivedTexturePlan> plans;
    for (int i = 0; i < 3; ++i) {
        rn::DerivedTexturePlan q = plan;
        q.target.quality = i;
        q.key = as::texture_derivation_key(q.input, q.target);
        plans.push_back(std::move(q));
    }
    const jage::test::TempDir tmp("derived-textures-open-cache", false);
    const auto blocked = [&](const char* name, const jage::core::Sha256& key) {
        const std::string dir = tmp.child(name);
        JAGE_CHECK(jage::platform::create_directories(dir) && jage::platform::write_text(jage::platform::join(dir, key.hex().substr(0, 2)), "a file at the entry's folder"));
        return dir;
    };
    // a key of no texture whose folder is none of theirs
    jage::core::Sha256 other = jage::core::sha256("a clip");
    while (std::ranges::any_of(plans, [&](const rn::DerivedTexturePlan& q) { return q.key.hex().substr(0, 2) == other.hex().substr(0, 2); })) other = jage::core::sha256(other.hex());
    as::DerivationCache cache(blocked("clip", other));
    const auto room = jage::test::room_of(plan.work_bytes);
    JAGE_CHECK(!cache.write(other, std::vector<std::uint8_t>(64, 1)) && cache.write_failed());
    const rn::PrederiveResult all = rn::prederive_textures(cache, plans, {.room = room.get()});
    JAGE_CHECK(all.missing == 3 && all.derived == 3 && std::ranges::all_of(plans, [&](const rn::DerivedTexturePlan& q) { return cache.has(q.key); }));
    // a texture of the batch that does not get there ends it
    as::DerivationCache tight(blocked("texture", plans[0].key));
    const rn::PrederiveResult ended = rn::prederive_textures(tight, plans, {.room = room.get()});
    std::printf("    after another entry's loss %u of %u derived; after a texture's own %u\n", all.derived, all.missing, ended.derived);
    JAGE_CHECK(ended.missing == 3 && ended.derived == 1 && !tight.closed());
    jage::jobs::stop();
}

JAGE_TEST(derivedtextures, prederive_hits_mark_cached_textures_used) {
    Project p("derived-textures-touch");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    const std::vector<rn::DerivedTexturePlan> plans{plan};
    const jage::test::TempDir dir_tmp("derived-textures-touch-cache", false);
    const std::string& dir = dir_tmp.path();
    as::DerivationCache cache(dir, std::string_view{}, 0u);
    const rn::PrederiveResult cold = rn::prederive_textures(cache, plans);
    JAGE_CHECK(cold.missing == 1 && cold.derived == 1 && cold.failed == 0);
    jage::platform::FileInfo cold_info;
    JAGE_CHECK(jage::platform::stat(cache.path_of(plan.key), cold_info));
    jage::platform::sleep_ns(25000000);
    const jage::core::Sha256 unused = jage::core::sha256("derived-textures-unused");
    JAGE_CHECK(cache.write(unused, std::vector<std::uint8_t>(static_cast<std::size_t>(cold_info.size + 1024u), 0x22u)));
    jage::platform::FileInfo unused_info;
    JAGE_CHECK(jage::platform::stat(cache.path_of(unused), unused_info) && unused_info.modified_ns > cold_info.modified_ns);
    jage::platform::sleep_ns(25000000);
    const rn::PrederiveResult warm = rn::prederive_textures(cache, plans);
    JAGE_CHECK(warm.missing == 0 && warm.derived == 0 && warm.failed == 0);
    jage::platform::FileInfo warm_info;
    JAGE_CHECK(jage::platform::stat(cache.path_of(plan.key), warm_info) && warm_info.modified_ns > unused_info.modified_ns);
    as::DerivationCache evictor(dir, std::string_view{}, cold_info.size + 512u);
    JAGE_CHECK(evictor.evict() >= 1u && evictor.has(plan.key) && !evictor.has(unused));
}

// Bug: the pass before a bind started the job pool and left it running, so a build's later plain bake threads recorded ECS commands
// outside a running pool and the process aborted. A pool it starts stops with it; a pool the caller runs keeps running.
JAGE_TEST(derivedtextures, the_pass_before_a_bind_stops_a_job_pool_it_started) {
    if (jage::jobs::started()) jage::jobs::stop();
    Project p("derived-textures-pool");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    const std::vector<rn::DerivedTexturePlan> plans{plan};
    const jage::test::TempDir own_dir("derived-textures-pool-own", false);
    as::DerivationCache own(own_dir.path());
    const rn::PrederiveResult derived = rn::prederive_textures(own, plans);
    JAGE_CHECK(derived.missing == 1 && derived.derived == 1 && !jage::jobs::started());
    jage::jobs::start();
    const jage::test::TempDir kept_dir("derived-textures-pool-kept", false);
    as::DerivationCache kept(kept_dir.path());
    JAGE_CHECK(rn::prederive_textures(kept, plans).derived == 1 && jage::jobs::started());
    jage::jobs::stop();
}

// A colour texture the bind reads linear takes the row's linear twin; one read as sRGB keeps the row.
JAGE_TEST(derivedtextures, the_bind_colour_space_picks_the_format_of_the_row) {
    Project p("derived-textures-colour");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan srgb, linear, normal;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, srgb) && srgb.target.format == jage::rhi::Format::BC7Srgb && srgb.srgb);
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, false, linear) && linear.target.format == jage::rhi::Format::BC7Unorm && !linear.srgb);
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Normal, true, normal) && normal.target.format == jage::rhi::Format::BC5Unorm && !normal.srgb);
    JAGE_CHECK(!(srgb.key == linear.key) && !(srgb.key == normal.key));
}

// A normal map read as three channels (decals, shader graphs) keeps z: BC7 read linear, not the two channels of BC5.
JAGE_TEST(derivedtextures, a_normal_map_read_as_three_channels_keeps_its_blue_channel) {
    Project p("derived-textures-rgb-normal");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan two, three;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Normal, false, two) && two.target.format == jage::rhi::Format::BC5Unorm);
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Normal, false, three, true) && three.target.format == jage::rhi::Format::BC7Unorm);
    rn::DerivedTexturePlan colour;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, false, colour) && colour.target.format == jage::rhi::Format::BC7Unorm && !(colour.key == three.key));
}

// A block-compressed chain whose level of 10 texels has no whole blocks binds every level decoded, not its top level alone.
JAGE_TEST(derivedtextures, a_chain_without_whole_blocks_binds_all_its_levels_decoded) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const jage::test::TempDir dir_tmp_2("derived-textures-npot-cache", false);
    const std::string& dir = dir_tmp_2.path();
    as::DerivationCache cache(dir);
    const as::Image img = pattern(20, 3);
    as::TextureBlob blob;
    JAGE_CHECK(as::derive_texture(cache, img, as::TextureRole::Color, jage::core::sha256(img.pixels), as::default_target(as::TextureRole::Color, as::PixelFormat::RGBA8, "desktop"), blob, error));
    JAGE_CHECK(blob.format == jage::rhi::Format::BC7Srgb && blob.mips.size() == 5);
    rn::TextureStore::TextureLevels levels;
    JAGE_CHECK(renderer.textures().levels_of(blob, levels));
    JAGE_CHECK(levels.levels.size() == blob.mips.size() && levels.made.size() == levels.levels.size());
    for (std::size_t i = 0; i < std::min(levels.levels.size(), levels.made.size()); ++i) {
        JAGE_CHECK(!levels.made[i].empty() && levels.levels[i].data() == levels.made[i].data() && levels.levels[i].size() == levels.made[i].size());
    }
    JAGE_CHECK(renderer.textures().add_derived("npot", blob) != 0 && renderer.textures().mip_count("npot") == 5);
    JAGE_CHECK(renderer.textures().derived_stats().decoded == 1 && renderer.textures().derived_stats().native == 0);
}

// Uploads share the store's staging pool: eight chains leave no staging buffer of their own behind, and the pool stays under its cap.
JAGE_TEST(derivedtextures, uploads_share_the_stores_staging_pool) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    auto staging = [&](std::string_view name) {
        std::uint32_t count = 0;
        for (const jage::rhi::MemoryUse& m : dev->memory_by_name()) if (m.name == name) count += m.count;
        return count;
    };
    const std::uint32_t own_before = staging("texture-staging");
    const jage::test::TempDir dir_tmp_3("derived-textures-staging-cache", false);
    const std::string& dir = dir_tmp_3.path();
    as::DerivationCache cache(dir);
    for (std::uint8_t i = 0; i < 8; ++i) {
        const as::Image img = pattern(64, i);
        as::TextureBlob blob;
        JAGE_CHECK(as::derive_texture(cache, img, as::TextureRole::Color, jage::core::sha256(img.pixels), as::default_target(as::TextureRole::Color, as::PixelFormat::RGBA8, "desktop"), blob, error));
        JAGE_CHECK(renderer.textures().add_derived("t" + std::to_string(i), blob) != 0);
    }
    if (dev->memory_by_name().empty()) { std::printf("    the backend names no memory: counts skipped\n"); return; }
    const rn::TextureStore::StagingStats st = renderer.textures().staging_stats();
    std::printf("    eight chains: %u pool buffers held, %llu made, peak %llu bytes\n", staging("texture-staging-reused"), static_cast<unsigned long long>(st.buffers), static_cast<unsigned long long>(st.peak));
    JAGE_CHECK(staging("texture-staging") == own_before && staging("texture-staging-reused") >= 1 && staging("texture-staging-reused") <= 8 && st.peak <= (std::uint64_t{64} << 20));
}

JAGE_TEST(derivedtextures, a_bc6h_pack_binds_the_newest_key_it_lists) {
    rn::DerivedTexturePlan plan;
    plan.input = jage::core::sha256("panorama");
    plan.target.format = jage::rhi::Format::BC6HFloat;
    plan.key = as::texture_derivation_key(plan.input, plan.target);
    const auto clipped = as::texture_derivation_key(plan.input, plan.target, 6, plan.role, 0);
    JAGE_CHECK(clipped.hex() == "3bfbff3d0b711ea7f8c73ac1687e0fc1e9a72f08664c9c64f8002e3f5cee274f");
    as::TextureTableEntry entry;
    entry.keys = {jage::core::sha256("other binding")};
    JAGE_CHECK(!plan.packed_key(entry));
    entry.keys.push_back(clipped);
    JAGE_CHECK(plan.packed_key(entry) == clipped);
    entry.keys.push_back(plan.key);
    JAGE_CHECK(plan.packed_key(entry) == plan.key);
}

// A built client pack carries the material texture derivations so a read-only mount hits them without decoding or deriving.
JAGE_TEST(derivedtextures, a_built_pack_binds_material_textures_from_its_packed_derivations) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-built");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    // save the manifest and scene with the MeshRenderer and add a second PNG no material names, to exercise a read-only cache miss
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/loose.png"), as::encode_png(pattern(32, 7))));
    const jage::test::TempDir dir_tmp_4("derived-textures-built-out", false);
    const std::string& dir = dir_tmp_4.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(runtime, "csharp")));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    JAGE_CHECK(listed_build(bo, br, error));
    if (!error.empty()) std::printf("    build: %s\n", error.c_str());
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string mount_root = jage::platform::join(br.layout, "content");
    content.mount(mount_root);
    jage::scene::Project mounted_project;
    JAGE_CHECK(mounted_project.open(mount_root, error));
    as::Database mounted_db(mount_root);
    JAGE_CHECK(mounted_db.open() && mounted_db.derivations().read_only());
    jage::scene::Document mounted_doc;
    JAGE_CHECK(mounted_doc.load(jage::platform::join(mount_root, "scenes/main"), scene_issues));
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    JAGE_CHECK(rn::bind_project_assets(renderer, mounted_project, mounted_db, mounted_doc, error));
    const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
    JAGE_CHECK(ds.bound == 1 && ds.native == bc_native(*dev) && ds.decoded == 1 - bc_native(*dev) && ds.cache_hits == 1 && ds.prederived == 0 && ds.derived == 0 && ds.failed == 0);
    // a texture no material packed misses the read-only cache as NotPlanned for non-material callers without running a main-thread encode
    as::TextureBlob miss;
    std::string miss_err;
    JAGE_CHECK(rn::project_derived_source(mounted_db, renderer.textures())("textures/loose.png", as::TextureRole::Color, true, false, false, miss, miss_err) == rn::TextureStore::DerivedTextureStatus::NotPlanned);
    JAGE_CHECK(renderer.textures().derived_stats().derived == 0 && renderer.textures().derived_stats().failed == 0);
    jage::platform::unmount(mount_root);
    jage::jobs::stop();
}

// A live mip-limit change on a bound derived BC7 chain spills and restores encoded levels without decoding to RGBA.
JAGE_TEST(derivedtextures, a_live_mip_limit_change_rebuilds_a_bound_derived_texture_without_decoding) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-live-mip");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    Bind b(*dev, p, 0);
    JAGE_CHECK(b.ok && b.stats.native == bc_native(*dev) && b.stats.decoded == 1 - bc_native(*dev) && b.renderer->textures().mip_count("textures/base.png") == 5);
    auto apply = [&](std::uint32_t limit) {
        rn::TextureStore& t = b.renderer->textures();
        t.stage_mip_limit(limit);
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_read());
        b.renderer->submit_texture_uploads();
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_ready());
        return t.commit_mip_limit();
    };
    JAGE_CHECK(apply(2) >= 1);
    b.renderer->textures().tick();
    JAGE_CHECK(b.renderer->textures().mip_count("textures/base.png") == 3 && b.renderer->textures().derived_stats().decoded == 1 - bc_native(*dev));
    JAGE_CHECK(apply(0) >= 1);
    JAGE_CHECK(b.renderer->textures().mip_count("textures/base.png") == 5 && b.renderer->textures().derived_stats().decoded == 1 - bc_native(*dev));
    jage::jobs::stop();
}

// A shader graph material's 2D textures pre-derive on jobs before bind and hit the cache on both cold and warm binds.
JAGE_TEST(derivedtextures, a_shader_graph_material_prederives_on_jobs_and_binds_from_the_cache) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir folder_tmp_5("derived-textures-graph", false);
    const std::string& folder = folder_tmp_5.path();
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(folder, "derived-graph", error) && project.open(folder, error));
    const std::string assets = jage::platform::join(folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "textures")) && jage::platform::create_directories(jage::platform::join(assets, "materials")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/albedo.png"), as::encode_png(pattern(64, 5))));
    std::string graph_text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(JAGE_GRAPH_FIXTURES, "flash.shadergraph.json"), graph_text));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/flash.shadergraph.json"), graph_text));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/g.material.json"),
        R"({"shader": "ShaderGraph", "graph": "materials/flash.shadergraph.json", "textures": {"_MainTex": "textures/albedo.png"}, "properties": {}})"));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("materials/g.material.json");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) { jage::jobs::stop(); return; }
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    jage::scene::Document doc;
    jage::core::json::Object mr;
    mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
    doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    {
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error) && rn::bind_project_assets(r, project, db, doc, error));
        const rn::TextureStore::DerivedStats ds = r.textures().derived_stats();
        JAGE_CHECK(ds.prederived == 1 && ds.cache_hits == 1 && ds.derived == 0 && ds.bound == 1 && ds.native == bc_native(*dev) && ds.failed == 0);
    }
    {
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error) && rn::bind_project_assets(r, project, db, doc, error));
        const rn::TextureStore::DerivedStats ds = r.textures().derived_stats();
        JAGE_CHECK(ds.prederived == 0 && ds.cache_hits == 1 && ds.derived == 0 && ds.bound == 1 && ds.native == bc_native(*dev) && ds.failed == 0);
    }
    jage::jobs::stop();
}

namespace {

bool make_stub_runtime(const std::string& runtime, const std::string& platform, const std::string& family) {
    if (!jage::platform::create_directories(jage::platform::join(runtime, "csharp"))) return false;
    const std::string json = "{\"platform\": \"" + platform + "\", \"family\": \"" + family + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n";
    return jage::platform::write_text(jage::platform::join(runtime, "runtime.json"), json) &&
        jage::platform::write_file(jage::platform::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)) &&
        jage::platform::write_text(jage::platform::join(runtime, "csharp/Jage.Runtime.dll"), "runtime");
}

void list_tree_recursive(const std::string& dir, const std::string& rel, std::vector<std::string>& out) {
    std::vector<jage::platform::FileInfo> entries;
    if (!jage::platform::list_directory(dir, entries)) return;
    for (const auto& f : entries) {
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (f.directory) list_tree_recursive(jage::platform::join(dir, f.name), r, out);
        else out.push_back(r);
    }
}

class MemoryMount final : public jage::platform::MountedTree {
public:
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    mutable std::mutex mu;
    mutable std::map<std::string, std::uint32_t, std::less<>> read_counts;

    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        {
            std::lock_guard lk(mu);
            ++read_counts[std::string(relative)];
        }
        const auto it = files.find(relative);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view relative, jage::platform::FileInfo& out) const override {
        if (const auto it = files.find(relative); it != files.end()) {
            out = jage::platform::FileInfo{};
            out.name = std::string(jage::platform::file_name(relative));
            out.size = it->second.size();
            out.directory = false;
            return true;
        }
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        for (const auto& [k, v] : files) {
            if (prefix.empty() || k.starts_with(prefix)) {
                out = jage::platform::FileInfo{};
                out.name = std::string(jage::platform::file_name(relative));
                out.directory = true;
                return true;
            }
        }
        return false;
    }
    bool list(std::string_view relative, std::vector<jage::platform::FileInfo>& out) const override {
        out.clear();
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        std::map<std::string, jage::platform::FileInfo> uniq;
        for (const auto& [k, v] : files) {
            if (!prefix.empty() && !k.starts_with(prefix)) continue;
            const std::string_view tail = std::string_view(k).substr(prefix.size());
            const std::size_t slash = tail.find('/');
            const std::string name(slash == std::string_view::npos ? tail : tail.substr(0, slash));
            auto& info = uniq[name];
            info.name = name;
            if (slash != std::string_view::npos) info.directory = true;
            else info.size = v.size();
        }
        for (auto& [k, v] : uniq) out.push_back(std::move(v));
        return !out.empty();
    }
    std::uint32_t reads_of(std::string_view relative) const {
        std::lock_guard lk(mu);
        const auto it = read_counts.find(relative);
        return it == read_counts.end() ? 0u : it->second;
    }
};

struct CapturedDiagnostics {
    std::mutex mu;
    std::vector<std::pair<jage::core::Severity, std::string>> entries;
    static void listener(const jage::core::Diagnostic& d, void* user, void*) {
        auto* self = static_cast<CapturedDiagnostics*>(user);
        std::lock_guard lk(self->mu);
        self->entries.emplace_back(d.severity, std::string(d.message));
    }
    CapturedDiagnostics() { jage::core::set_diagnostic_listener(&listener, this, nullptr); }
    ~CapturedDiagnostics() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    std::size_t count(jage::core::Severity sev, std::string_view needle) {
        std::lock_guard lk(mu);
        std::size_t n = 0;
        for (const auto& [s, m] : entries) if (s == sev && m.find(needle) != std::string::npos) ++n;
        return n;
    }
};

}  // namespace

// A mobile client carries a texture pack per format: ASTC blobs for derived.json, ETC2 and EAC for derived-etc2.json, and no source image.
JAGE_TEST(derivedtextures, a_mobile_build_carries_a_texture_pack_per_format_and_no_source) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-mobile");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    const jage::test::TempDir dir_tmp_6("derived-textures-mobile-out", false);
    const std::string& dir = dir_tmp_6.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(make_stub_runtime(runtime, jage::build::host_platform(), "mobile"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    JAGE_CHECK(listed_build(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string mount_root = jage::platform::join(br.layout, "content-mobile");
    content.mount(mount_root);
    std::vector<std::string> packed;
    list_tree_recursive(mount_root, "", packed);
    std::size_t derived_blobs = 0;
    bool has_source = false, astc_table = false, etc2_table = false;
    for (const std::string& f : packed) {
        if (f.starts_with("cache/derived/")) ++derived_blobs;
        if (f == "assets/textures/base.png") has_source = true;
        if (f == "cache/textures/derived.json") astc_table = true;
        if (f == "cache/textures/derived-etc2.json") etc2_table = true;
    }
    jage::platform::unmount(mount_root);
    std::printf("    mobile pack: derived_blobs=%zu has_source=%d tables astc=%d etc2=%d\n", derived_blobs, has_source ? 1 : 0, astc_table ? 1 : 0, etc2_table ? 1 : 0);
    JAGE_CHECK(derived_blobs == 2 && !has_source && astc_table && etc2_table);
    // one pack per format, each with its table's blob, beside the content packs
    JAGE_CHECK(br.texture_packs.size() == 2 && br.texture_packs[0].pack == "jage.textures-astc" && br.texture_packs[0].profile == "mobile-astc" && br.texture_packs[0].table == "cache/textures/derived.json");
    JAGE_CHECK(br.texture_packs[1].pack == "jage.textures-etc2" && br.texture_packs[1].profile == "mobile-etc2" && br.texture_packs[1].table == "cache/textures/derived-etc2.json");
    JAGE_CHECK(br.texture_packs[0].blobs == 1 && br.texture_packs[1].blobs == 1 && br.texture_profile == "mobile-astc");
    bool astc_pack = false, etc2_pack = false;
    for (const jage::build::PackReport& pr : br.packs) {
        astc_pack = astc_pack || pr.file.find("jage.textures-astc") != std::string::npos;
        etc2_pack = etc2_pack || pr.file.find("jage.textures-etc2") != std::string::npos;
    }
    JAGE_CHECK(astc_pack && etc2_pack);
    // the profile is part of the derivation key, and both mobile profiles plan their own formats
    rn::DerivedTexturePlan desk, low, astc, etc2;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, desk, false, "desktop"));
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, low, false, "low"));
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, astc, false, "mobile-astc") && jage::rhi::format_is_astc(astc.target.format));
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, etc2, false, "mobile-etc2") && jage::rhi::format_is_etc2(etc2.target.format));
    JAGE_CHECK(!(desk.key == low.key) && !(astc.key == etc2.key) && !(desk.key == astc.key));
    jage::jobs::stop();
}

// Low compression in a built pack uses metadata without decoding or shipping the source PNG.
JAGE_TEST(derivedtextures, a_low_compression_texture_in_a_pack_binds_without_reading_its_source) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-low-pack");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    if (as::ManifestEntry* me = p.db->manifest().find_path("textures/base.png") ? p.db->manifest().find(p.db->manifest().find_path("textures/base.png")->id) : nullptr) {
        jage::core::json::Object s;
        s.emplace_back("compression", jage::core::json::Value(std::string("low")));
        me->settings = jage::core::json::Value(std::move(s));
    }
    JAGE_CHECK(p.db->save());
    JAGE_CHECK(p.reopen());
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    const jage::test::TempDir dir_tmp_7("derived-textures-low-pack-out", false);
    const std::string& dir = dir_tmp_7.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(make_stub_runtime(runtime, jage::build::host_platform(), "desktop"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    JAGE_CHECK(listed_build(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string mount_root = jage::platform::join(br.layout, "content-low");
    content.mount(mount_root);
    // material-only source must be omitted from the pack, and bind must still hit the packed BC1 blob
    const bool source_packed = jage::platform::exists(jage::platform::join(mount_root, "assets/textures/base.png"));
    jage::scene::Project mounted_project;
    JAGE_CHECK(mounted_project.open(mount_root, error));
    as::Database mounted_db(mount_root);
    JAGE_CHECK(mounted_db.open() && mounted_db.derivations().read_only());
    jage::scene::Document mounted_doc;
    JAGE_CHECK(mounted_doc.load(jage::platform::join(mount_root, "scenes/main"), scene_issues));
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    const bool bound = rn::bind_project_assets(renderer, mounted_project, mounted_db, mounted_doc, error);
    const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
    jage::platform::unmount(mount_root);
    std::printf("    low pack: source_packed=%d bound=%d native=%u cache_hits=%u\n", source_packed ? 1 : 0, bound ? 1 : 0, ds.native, ds.cache_hits);
    JAGE_CHECK(!source_packed && bound && ds.bound == 1 && ds.native == bc_native(*dev) && ds.cache_hits == 1 && ds.decoded == 1 - bc_native(*dev) && ds.derived == 0);
    jage::jobs::stop();
}

// A truncated, garbage, or missing derived blob in a built pack emits an Error diagnostic and never silently decodes.
JAGE_TEST(derivedtextures, a_truncated_garbage_or_missing_blob_in_a_pack_emits_error_and_refuses_silent_decode) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-pack-bad");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    const jage::test::TempDir dir_tmp_8("derived-textures-pack-bad-out", false);
    const std::string& dir = dir_tmp_8.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(make_stub_runtime(runtime, jage::build::host_platform(), "desktop"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    JAGE_CHECK(listed_build(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string orig_mount = jage::platform::join(br.layout, "content-src");
    content.mount(orig_mount);
    std::vector<std::string> packed;
    list_tree_recursive(orig_mount, "", packed);
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> base_files;
    std::string blob_rel;
    for (const std::string& f : packed) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(jage::platform::read_file(jage::platform::join(orig_mount, f), bytes));
        base_files[f] = std::move(bytes);
        if (f.starts_with("cache/derived/")) blob_rel = f;
    }
    jage::platform::unmount(orig_mount);
    JAGE_CHECK(!blob_rel.empty());
    // keep the source PNG in the virtual mount to prove no silent decode fallback happens
    std::vector<std::uint8_t> src_png;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(p.folder, "assets/textures/base.png"), src_png));
    base_files["assets/textures/base.png"] = src_png;
    for (int mode = 0; mode < 3; ++mode) {
        auto tree = std::make_shared<MemoryMount>();
        tree->files = base_files;
        if (mode == 0) tree->files[blob_rel].resize(24);
        else if (mode == 1) tree->files[blob_rel].assign(64, 0xAB);
        else tree->files.erase(blob_rel);
        const std::string mroot = jage::platform::join(dir, "mount-bad-" + std::to_string(mode));
        jage::platform::mount(mroot, tree);
        jage::scene::Project mp;
        JAGE_CHECK(mp.open(mroot, error));
        as::Database mdb(mroot);
        JAGE_CHECK(mdb.open() && mdb.derivations().read_only());
        jage::scene::Document mdoc;
        JAGE_CHECK(mdoc.load(jage::platform::join(mroot, "scenes/main"), scene_issues));
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        CapturedDiagnostics diag;
        std::string berr;
        const bool bound = rn::bind_project_assets(renderer, mp, mdb, mdoc, berr);
        const std::size_t err_count = diag.count(jage::core::Severity::Error, "base.png");
        const std::uint32_t tex_idx = renderer.textures().find("textures/base.png");
        const std::uint32_t src_reads = tree->reads_of("assets/textures/base.png");
        jage::platform::unmount(mroot);
        std::printf("    mode %d: bound=%d errors=%zu tex_idx=%u src_reads=%u\n", mode, bound ? 1 : 0, err_count, tex_idx, src_reads);
        JAGE_CHECK(!bound && err_count >= 1 && tex_idx == 0 && src_reads == 0);
    }
    jage::jobs::stop();
}

// A failed material texture derivation fails jage build with an error naming the texture.
JAGE_TEST(derivedtextures, a_failed_texture_derivation_fails_the_build) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-fail-build");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    // corrupt the source PNG so texture derivation cannot decode it
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/textures/base.png"), "not a valid png"));
    for (const char* profile : {"desktop", "mobile-etc2"}) {
        rn::DerivedTexturePlan damaged;
        JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, damaged, false, profile));
        JAGE_CHECK(damaged.from_source && damaged.width == 4096 && damaged.height == 4096);
    }
    const jage::test::TempDir dir_tmp_9("derived-textures-fail-build-out", false);
    const std::string& dir = dir_tmp_9.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(make_stub_runtime(runtime, jage::build::host_platform(), "desktop"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    const bool built = listed_build(bo, br, error);
    std::printf("    failed build: built=%d error=%s\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(!built && error.find("base.png") != std::string::npos);
    jage::jobs::stop();
}

// Bumping the texture importer version changes the derivation key.
JAGE_TEST(derivedtextures, a_texture_importer_version_bump_changes_the_derivation_key) {
    Project p("derived-textures-imp-ver");
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::DerivedTexturePlan before;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, before));
    const as::Importer* orig_ptr = as::importer_for("textures/base.png");
    JAGE_CHECK(orig_ptr != nullptr);
    if (orig_ptr == nullptr) return;
    const as::Importer orig = *orig_ptr;
    as::Importer bumped = orig;
    bumped.version = orig.version + 1;
    as::register_importer(bumped);
    rn::DerivedTexturePlan after;
    const bool ok_after = rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, after);
    as::register_importer(orig);
    JAGE_CHECK(ok_after && !(before.key == after.key));
}


// A built pack ships source images only for textures with non-material readers; material-only textures ship their derived blob alone.
JAGE_TEST(derivedtextures, a_built_pack_ships_sources_only_for_textures_with_non_material_readers) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-prune-src");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "ui")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/ui_only.png"), as::encode_png(pattern(32, 2))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/shared.png"), as::encode_png(pattern(32, 3))));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "ui/hud.uss"),
        ".a { background-image: url(\"textures/ui_only.png\"); }\n.b { background-image: url(\"textures/shared.png\"); }\n"));
    rn::MaterialAsset m2;
    m2.shader = "Lit";
    m2.textures["_BaseMap"] = "textures/shared.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/shared.material.json"), jage::core::json::write(m2.to_json())));
    JAGE_CHECK(p.reopen());
    JAGE_CHECK(p.db->save());
    std::vector<jage::scene::Issue> scene_issues;
    JAGE_CHECK(p.doc.save(jage::platform::join(p.folder, "scenes/main"), scene_issues));
    const jage::test::TempDir dir_tmp_10("derived-textures-prune-src-out", false);
    const std::string& dir = dir_tmp_10.path();
    const std::string runtime = jage::platform::join(dir, "runtime");
    const std::string out = jage::platform::join(dir, "out");
    JAGE_CHECK(make_stub_runtime(runtime, jage::build::host_platform(), "desktop"));
    jage::build::BuildOptions bo;
    bo.project = p.folder;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    std::string error;
    JAGE_CHECK(listed_build(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string mount_root = jage::platform::join(br.layout, "content-prune");
    content.mount(mount_root);
    const bool has_base = jage::platform::exists(jage::platform::join(mount_root, "assets/textures/base.png"));
    const bool has_ui = jage::platform::exists(jage::platform::join(mount_root, "assets/textures/ui_only.png"));
    const bool has_shared = jage::platform::exists(jage::platform::join(mount_root, "assets/textures/shared.png"));
    jage::platform::unmount(mount_root);
    std::printf("    sources in pack: base=%d ui_only=%d shared=%d\n", has_base ? 1 : 0, has_ui ? 1 : 0, has_shared ? 1 : 0);
    JAGE_CHECK(!has_base && has_ui && has_shared);
    jage::jobs::stop();
}

// A corrupt loose derivation cache entry is derived again and replaced on disk rather than decoding forever.
JAGE_TEST(derivedtextures, a_corrupt_loose_cache_entry_is_rederived_and_replaced) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-corrupt-loose");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    const std::string path = p.db->derivations().path_of(plan.key);
    JAGE_CHECK(jage::platform::create_directories(std::string(jage::platform::parent_path(path))));
    JAGE_CHECK(jage::platform::write_text(path, "CORRUPT_CACHE_BYTES"));
    {
        Bind repaired(*dev, p);
        JAGE_CHECK(repaired.ok && repaired.stats.bound == 1 && repaired.stats.native == bc_native(*dev) && repaired.stats.failed == 0);
    }
    {
        Bind warm(*dev, p);
        JAGE_CHECK(warm.ok && warm.stats.bound == 1 && warm.stats.native == bc_native(*dev) && warm.stats.cache_hits == 1 && warm.stats.derived == 0 && warm.stats.prederived == 0);
    }
    jage::jobs::stop();
}

// An unwritable derivation cache warns once and does not encode textures twice.
JAGE_TEST(derivedtextures, an_unwritable_derivation_cache_warns_once_and_does_not_encode_twice) {
#ifdef _WIN32
    std::printf("    chmod unwritable check skipped on Windows\n");
#else
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-unwritable");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/second.png"), as::encode_png(pattern(64, 4))));
    rn::MaterialAsset m2;
    m2.shader = "Lit";
    m2.textures["_BaseMap"] = "textures/second.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m2.material.json"), jage::core::json::write(m2.to_json())));
    JAGE_CHECK(p.db->save());
    JAGE_CHECK(p.reopen());
    const auto rec2 = p.db->find_path("materials/m2.material.json");
    JAGE_CHECK(rec2 != nullptr);
    if (rec2 != nullptr) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec2->id.value));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
        p.doc.create("renderer2", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    }
    const std::string derived_dir = jage::platform::join(p.folder, "cache/derived");
    JAGE_CHECK(jage::platform::create_directories(derived_dir));
    ::chmod(derived_dir.c_str(), 0555);
    if (jage::platform::write_text(jage::platform::join(derived_dir, "probe"), "x")) {
        (void)jage::platform::remove_file(jage::platform::join(derived_dir, "probe"));
        ::chmod(derived_dir.c_str(), 0755);
        std::printf("    running as privileged user (dir stayed writable): skipped\n");
        jage::jobs::stop();
        return;
    }
    CapturedDiagnostics diag;
    Bind b(*dev, p);
    ::chmod(derived_dir.c_str(), 0755);
    const std::size_t warn_count = diag.count(jage::core::Severity::Warning, "not writable");
    const std::uint32_t total_encodes = b.stats.prederived + b.stats.derived;
    std::printf("    unwritable cache: ok=%d bound=%u prederived=%u derived=%u warnings=%zu\n", b.ok ? 1 : 0, b.stats.bound, b.stats.prederived, b.stats.derived, warn_count);
    JAGE_CHECK(b.ok && b.stats.bound == 2 && total_encodes == 2 && warn_count == 1);
    jage::jobs::stop();
#endif
}


namespace {

// a layout check, not a bound of the block formats' error: set above the fixture's measured values (largest 3, mean 1.31), well
// below what a swapped or missing channel errs by (about 100)
constexpr int kBlockMaxError = 8;
constexpr double kBlockMeanError = 2.0;
// the same for a BC5 normal, whose Z rebuilt from X and Y grows their error near the rim (measured: largest 11)
constexpr int kNormalMaxError = 16;

// A built client of a project, mounted read-only as the player mounts it, with its project, database and main scene.
struct Built {
    std::string mount_root;
    jage::build::BuildResult br;
    jage::build::Content content;
    jage::scene::Project project;
    std::unique_ptr<as::Database> db;
    jage::scene::Document doc;
    std::string error;
    bool ok = false;
    Built(Project& p, const char* tag, const char* family = "desktop", const char* profile = "desktop", const char* textures_by_path = nullptr) {
        std::vector<jage::scene::Issue> issues;
        if (!p.db->save() || !p.doc.save(jage::platform::join(p.folder, "scenes/main"), issues)) return;
        const jage::test::TempDir dir_tmp_11(tag, false);
        const std::string& dir = dir_tmp_11.path();
        const std::string runtime = jage::platform::join(dir, "runtime"), out = jage::platform::join(dir, "out");
        if (!make_stub_runtime(runtime, jage::build::host_platform(), family)) return;
        jage::build::BuildOptions bo;
        bo.project = p.folder;
        bo.platform = jage::build::host_platform();
        bo.out = out;
        bo.runtime = runtime;
        bo.profile = profile;
        if (textures_by_path != nullptr) bo.textures_by_path = std::string(textures_by_path);
        if (!listed_build(bo, br, error)) { std::printf("    build: %s\n", error.c_str()); return; }
        if (!content.open(out, jage::build::SigningKey::development().public_hex(), error)) return;
        mount_root = jage::platform::join(br.layout, "content-mounted");
        content.mount(mount_root);
        db = std::make_unique<as::Database>(mount_root);
        ok = project.open(mount_root, error) && db->open() && db->derivations().read_only() && doc.load(jage::platform::join(mount_root, "scenes/main"), issues);
    }
    ~Built() { if (!mount_root.empty()) jage::platform::unmount(mount_root); }
    Built(const Built&) = delete;
    Built& operator=(const Built&) = delete;
    // every file of the mounted build, for a copy into a memory mount
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files() const {
        std::vector<std::string> all;
        list_tree_recursive(mount_root, "", all);
        std::map<std::string, std::vector<std::uint8_t>, std::less<>> out;
        for (const std::string& f : all) (void)jage::platform::read_file(jage::platform::join(mount_root, f), out[f]);
        return out;
    }
};

void set_settings(Project& p, const char* path, const char* json) {
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    if (!jage::core::json::parse(json, v, pe)) return;
    if (const as::ManifestEntry* e = p.db->manifest().find_path(path)) if (as::ManifestEntry* m = p.db->manifest().find(e->id)) m->settings = std::move(v);
    (void)p.db->save();
    (void)p.reopen();
}

bool add_profile(Project& p, const char* name) {
    std::string text;
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    const std::string file = jage::platform::join(p.folder, "project.json");
    if (!jage::platform::read_text(file, text) || !jage::core::json::parse(text, v, pe) || v.type() != jage::core::json::Type::Object) return false;
    jage::core::json::Object prof;
    prof.emplace_back("name", jage::core::json::Value(name));
    prof.emplace_back("settings", jage::core::json::Value(jage::core::json::Object{}));
    jage::core::json::Object& o = v.as_object();
    std::erase_if(o, [](const auto& kv) { return kv.first == "profiles"; });
    o.emplace_back("profiles", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(std::move(prof))}));
    std::string error;
    return jage::platform::write_text(file, jage::core::json::write(v)) && p.project.open(p.folder, error);
}

// A second material of one Lit property and its renderer in the project's scene.
void add_material(Project& p, const char* material, const char* property, const char* texture) {
    rn::MaterialAsset m;
    m.shader = "Lit";
    m.textures[property] = texture;
    (void)jage::platform::write_text(jage::platform::join(p.folder, std::string("assets/") + material), jage::core::json::write(m.to_json()));
    (void)p.reopen();
    const auto rec = p.db->find_path(material);
    if (rec == nullptr) return;
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    jage::core::json::Object mr;
    mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
    p.doc.create(std::string("renderer-") + material, jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
}

// A 16-bit image of unit normals (x and y on smooth ramps), stored as n * 0.5 + 0.5.
as::Image normals16(std::uint32_t size) {
    as::Image img;
    img.width = img.height = size;
    img.format = as::PixelFormat::RGBA16;
    img.srgb = false;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 8);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const double nx = 0.6 * (static_cast<double>(x) / (size - 1) - 0.5), ny = 0.6 * (static_cast<double>(y) / (size - 1) - 0.5);
        const double v[4] = {nx, ny, std::sqrt(1 - nx * nx - ny * ny), 1};
        auto* q = reinterpret_cast<std::uint16_t*>(img.pixels.data() + (static_cast<std::size_t>(y) * size + x) * 8);
        for (int c = 0; c < 4; ++c) q[c] = static_cast<std::uint16_t>(std::lround((c < 3 ? v[c] * 0.5 + 0.5 : v[c]) * 65535.0));
    }
    return img;
}

// A 16-bit single-channel height ramp.
as::Image heights16(std::uint32_t size) {
    as::Image img;
    img.width = img.height = size;
    img.format = as::PixelFormat::RGBA16;
    img.srgb = false;
    img.channels = 1;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 8);
    for (std::uint32_t i = 0; i < size * size; ++i) {
        auto* q = reinterpret_cast<std::uint16_t*>(img.pixels.data() + static_cast<std::size_t>(i) * 8);
        q[0] = q[1] = q[2] = static_cast<std::uint16_t>(i * 65535ull / (size * size - 1));
        q[3] = 65535;
    }
    return img;
}

float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
    float v = exp == 0 ? std::ldexp(static_cast<float>(man), -24) : exp == 31 ? INFINITY : std::ldexp(static_cast<float>(man | 1024), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}

// The largest difference of the bound derivation's level 0 against the 16-bit source, over `channels` channels.
double level0_error(const as::TextureBlob& blob, const as::Image& source, std::size_t channels) {
    std::vector<double> got(static_cast<std::size_t>(blob.width) * blob.height * 4, 0.0);
    if (blob.format == jage::rhi::Format::RGBA16Float) {
        for (std::size_t i = 0; i < got.size(); ++i) { std::uint16_t h; std::memcpy(&h, blob.mips[0].bytes.data() + i * 2, 2); got[i] = static_cast<double>(half_to_float(h)); }
    } else if (blob.format == jage::rhi::Format::R16Unorm || blob.format == jage::rhi::Format::RG16Unorm || blob.format == jage::rhi::Format::RGBA16Unorm) {
        const std::size_t ch = blob.format == jage::rhi::Format::R16Unorm ? 1 : blob.format == jage::rhi::Format::RG16Unorm ? 2 : 4;
        for (std::size_t t = 0; t < got.size() / 4; ++t) {
            for (std::size_t c = 0; c < ch; ++c) {
                std::uint16_t v = 0;
                std::memcpy(&v, blob.mips[0].bytes.data() + (t * ch + c) * 2, 2);
                got[t * 4 + c] = static_cast<double>(v) / 65535.0;
            }
            if (ch < 4) got[t * 4 + 3] = 1.0;
        }
    } else {
        as::Image decoded;
        std::string error;
        if (!as::decode_texture(blob.format, blob.width, blob.height, blob.mips[0].bytes, decoded, error)) return 1;
        for (std::size_t i = 0; i < got.size(); ++i) got[i] = static_cast<double>(decoded.pixels[i]) / 255.0;
    }
    double worst = 0;
    const auto* src = reinterpret_cast<const std::uint16_t*>(source.pixels.data());
    for (std::size_t t = 0; t < got.size() / 4; ++t)
        for (std::size_t c = 0; c < channels; ++c) worst = std::max(worst, std::fabs(got[t * 4 + c] - static_cast<double>(src[t * 4 + c]) / 65535.0));
    return worst;
}

}  // namespace

// Acceptance: a desktop, a low and a mobile build bind every material texture in the player's bind path with their table's profile, 0 errors.
JAGE_TEST(derivedtextures, a_desktop_a_low_and_a_mobile_pack_bind_every_material_texture_with_their_tables_profile) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-profiles");
    JAGE_CHECK(p.ok && add_profile(p, "low"));
    struct Case { const char* tag; const char* family; const char* profile; const char* expected; };
    for (const Case& c : {Case{"derived-textures-desktop-out", "desktop", "desktop", "desktop"}, Case{"derived-textures-low-out", "desktop", "low", "low"}, Case{"derived-textures-mobile-out", "mobile", "desktop", "mobile-astc"}}) {
        Built b(p, c.tag, c.family, c.profile);
        JAGE_CHECK(b.ok);
        if (!b.ok) continue;
        const std::string expected = c.expected;
        const bool astc = expected == "mobile-astc";
        const std::uint32_t native = dev->supports_format(astc ? jage::rhi::Format::ASTC6x6Srgb : jage::rhi::Format::BC7Srgb, jage::rhi::TextureUsage::Sampled) ? 1u : 0u;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        CapturedDiagnostics diag;
        const bool bound = rn::bind_project_assets(renderer, b.project, *b.db, b.doc, error);
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        std::printf("    %s: table profile %s, bound=%d derived=%u native=%u errors=%zu\n", c.tag, rn::built_texture_profile(*b.db).c_str(), bound ? 1 : 0, ds.bound, ds.native, diag.count(jage::core::Severity::Error, ""));
        JAGE_CHECK(rn::built_texture_profile(*b.db) == expected && bound && renderer.textures().find("textures/base.png") != 0 && diag.count(jage::core::Severity::Error, "") == 0);
        JAGE_CHECK(ds.bound == 1 && ds.native == native && ds.decoded == 1 - native && ds.cache_hits == 1 && !jage::platform::exists(jage::platform::join(b.mount_root, "assets/textures/base.png")));
    }
    jage::jobs::stop();
}

// A reader that takes a normal map's x, y and z (shader graphs, decals, a load by path) gets blue in both mobile profiles, as BC7 gives it on desktop.
JAGE_TEST(derivedtextures, a_three_channel_normal_reader_keeps_z_in_both_mobile_profiles) {
    if (!jage::jobs::started()) jage::jobs::start();
    as::Image flat;
    flat.width = flat.height = 64;
    flat.format = as::PixelFormat::RGBA8;
    flat.pixels.assign(std::size_t{64} * 64 * 4, 0);
    for (std::size_t i = 0; i < flat.pixels.size(); i += 4) { flat.pixels[i] = 128; flat.pixels[i + 1] = 128; flat.pixels[i + 2] = 255; flat.pixels[i + 3] = 255; }
    Project p("derived-textures-rgb-normal", "textures/n.png", as::encode_png(flat));
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    for (const char* profile : {"mobile-astc", "mobile-etc2", "desktop"}) {
        for (const bool rgb : {true, false}) {
            rn::DerivedTexturePlan plan;
            JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/n.png", as::TextureRole::Normal, false, plan, rgb, profile));
            const rn::DerivedTexturePlan plans[] = {plan};
            JAGE_CHECK(rn::prederive_textures(p.db->derivations(), plans).failed == 0);
            std::vector<std::uint8_t> bytes;
            as::TextureBlob blob;
            as::Image back;
            std::string error;
            JAGE_CHECK(p.db->derivations().read(plan.key, bytes) && as::deserialize_texture(bytes, blob) && !blob.mips.empty());
            if (blob.mips.empty()) continue;
            JAGE_CHECK(as::decode_texture(blob.format, blob.mips[0].width, blob.mips[0].height, blob.mips[0].bytes, back, error));
            const std::uint8_t blue = back.pixels.size() >= 4 ? back.pixels[2] : 0;
            std::printf("    %s rgb_normal=%d: %.*s, blue %u\n", profile, rgb ? 1 : 0, static_cast<int>(jage::rhi::format_name(blob.format).size()), jage::rhi::format_name(blob.format).data(), blue);
            // a two-channel reader rebuilds z itself; a three-channel one reads it
            if (rgb) JAGE_CHECK(blue >= 250);
        }
    }
    jage::jobs::stop();
}

// An opaque image in ETC2 RGB8 serves every material that asks for four channels, as BC1 does: two materials, one upload.
JAGE_TEST(derivedtextures, an_opaque_etc2_texture_two_materials_share_uploads_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-shared", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    as::Image opaque = pattern(64, 0);
    for (std::size_t i = 3; i < opaque.pixels.size(); i += 4) opaque.pixels[i] = 255;
    Project p("derived-textures-shared", "textures/base.png", as::encode_png(opaque));
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    rn::MaterialAsset m2;
    m2.shader = "Lit";
    m2.textures["_BaseMap"] = "textures/base.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/m2.material.json"), jage::core::json::write(m2.to_json())) && p.reopen());
    const auto rec = p.db->find_path("materials/m2.material.json");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) { jage::jobs::stop(); return; }
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    jage::core::json::Object mr;
    mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
    p.doc.create("renderer-2", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    Built b(p, "derived-textures-shared-out", "mobile", "desktop");
    JAGE_CHECK(b.ok);
    if (b.ok && dev->supports_format(jage::rhi::Format::Etc2Rgb8Srgb, jage::rhi::TextureUsage::Sampled)) {
        as::set_active_texture_table("cache/textures/derived-etc2.json");
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        const bool bound = rn::bind_project_assets(renderer, b.project, *b.db, b.doc, error);
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        std::printf("    two materials, one opaque ETC2 texture: bound=%u native=%u, format %.*s, wide copy %s\n", ds.bound, ds.native, static_cast<int>(jage::rhi::format_name(renderer.textures().format("textures/base.png")).size()),
                    jage::rhi::format_name(renderer.textures().format("textures/base.png")).data(), renderer.textures().find("textures/base.png#rgba") != 0 ? "yes" : "no");
        JAGE_CHECK(bound && ds.bound == 1 && renderer.textures().format("textures/base.png") == jage::rhi::Format::Etc2Rgb8Srgb && renderer.textures().find("textures/base.png#rgba") == 0);
        as::set_active_texture_table("");
    }
    jage::jobs::stop();
}

// A list other than the default: ["etc2"] ships one pack whose table is derived.json; ["etc2", "astc"] puts ASTC's at derived-astc.json.
JAGE_TEST(derivedtextures, a_texture_list_other_than_the_default_builds_its_packs_in_its_order) {
    if (!jage::jobs::started()) jage::jobs::start();
    for (const char* list : {R"(["etc2"])", R"(["etc2", "astc"])"}) {
        Project p("derived-textures-list");
        JAGE_CHECK(p.ok);
        if (!p.ok) break;
        const std::string pj = jage::platform::join(p.folder, "project.json");
        std::string text;
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::platform::read_text(pj, text) && jage::core::json::parse(text, v, perr));
        jage::core::json::Value list_value;
        JAGE_CHECK(jage::core::json::parse(list, list_value, perr));
        const jage::core::json::Value* had = v.find("settings");
        jage::core::json::Value settings = had != nullptr ? *had : jage::core::json::Value(jage::core::json::Object{});
        const jage::core::json::Value* had_player = settings.find("player");
        jage::core::json::Value player = had_player != nullptr ? *had_player : jage::core::json::Value(jage::core::json::Object{});
        player.set("android_textures", list_value);
        settings.set("player", player);
        v.set("settings", settings);
        JAGE_CHECK(jage::platform::write_text(pj, jage::core::json::write(v)));
        Built b(p, "derived-textures-list-out", "mobile", "desktop");
        JAGE_CHECK(b.ok);
        if (!b.ok) continue;
        const bool alone = std::string_view(list) == R"(["etc2"])";
        std::printf("    list %s: %zu packs, first %s (%s), table %s\n", list, b.br.texture_packs.size(), b.br.texture_packs.empty() ? "-" : b.br.texture_packs[0].pack.c_str(),
                    b.br.texture_profile.c_str(), b.br.texture_packs.size() > 1 ? b.br.texture_packs[1].table.c_str() : "-");
        JAGE_CHECK(!b.br.texture_packs.empty() && b.br.texture_packs[0].pack == "jage.textures-etc2" && b.br.texture_packs[0].table == "cache/textures/derived.json" && b.br.texture_profile == "mobile-etc2");
        if (alone) JAGE_CHECK(b.br.texture_packs.size() == 1);
        else JAGE_CHECK(b.br.texture_packs.size() == 2 && b.br.texture_packs[1].pack == "jage.textures-astc" && b.br.texture_packs[1].table == "cache/textures/derived-astc.json" && b.br.texture_packs[1].blobs == b.br.texture_packs[0].blobs);
    }
    jage::jobs::stop();
}

// The start's pick: the first listed format the device samples, the next with it off, with both off the first table decoded.
JAGE_TEST(derivedtextures, a_start_with_a_format_turned_off_takes_the_other_pack_or_decodes) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-pick");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    Built b(p, "derived-textures-pick-out", "mobile", "desktop");
    JAGE_CHECK(b.ok && b.br.texture_packs.size() == 2);
    if (!b.ok) { jage::jobs::stop(); return; }
    as::TexturePacks packs;
    std::string error;
    JAGE_CHECK(as::read_texture_packs(b.project.settings(), packs, error) && packs.formats == std::vector<std::string>({"astc", "etc2"}));
    for (const std::uint32_t off : {0u, jage::rhi::kFormatFamilyAstc, jage::rhi::kFormatFamilyAstc | jage::rhi::kFormatFamilyEtc2}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-pick", true);
        if (!jage::test::require_graphics_device(dev, "derived texture rendering")) break;
        dev->turn_format_family_off(off);
        // what the device samples after the switch decides: Apple GPUs sample both formats, so here each step moves on
        std::string want;
        for (const std::string& f : packs.formats)
            if (dev->supports_format(as::texture_format_probe(f), jage::rhi::TextureUsage::Sampled)) { want = f; break; }
        const bool want_decodes = want.empty();
        if (want_decodes) want = packs.formats.front();
        const rn::TexturePackChoice pick = rn::choose_texture_pack(packs, *dev);
        JAGE_CHECK(pick.format == want && pick.decodes == want_decodes && pick.table == as::texture_format_table_path(packs, want));
        JAGE_CHECK(off != (jage::rhi::kFormatFamilyAstc | jage::rhi::kFormatFamilyEtc2) || pick.decodes);
        as::set_active_texture_table(pick.table);
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        if (pick.decodes) renderer.textures().set_mip_limit(1);
        CapturedDiagnostics diag;
        const bool bound = rn::bind_project_assets(renderer, b.project, *b.db, b.doc, error);
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        std::printf("    off 0x%x: pack %s table %s profile %s, bound=%u native=%u decoded=%u (%llu bytes) errors=%zu\n", off, pick.format.c_str(), pick.table.c_str(), rn::built_texture_profile(*b.db).c_str(),
                    ds.bound, ds.native, ds.decoded, static_cast<unsigned long long>(ds.decoded_bytes), diag.count(jage::core::Severity::Error, ""));
        JAGE_CHECK(bound && diag.count(jage::core::Severity::Error, "") == 0 && ds.bound == 1 && ds.cache_hits == 1 && rn::built_texture_profile(*b.db) == as::texture_format_profile(want));
        JAGE_CHECK(pick.decodes ? ds.decoded == 1 && ds.native == 0 && ds.decoded_bytes > 0 : ds.native == 1 && ds.decoded == 0);
    }
    as::set_active_texture_table("");
    jage::jobs::stop();
}

// Acceptance: a pack from before the table (no table, every source shipped) decodes its sources and says nothing.
JAGE_TEST(derivedtextures, a_pack_from_before_the_table_decodes_its_shipped_sources_without_an_error) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-before-table");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    { Built b(p, "derived-textures-before-table-out"); JAGE_CHECK(b.ok); if (b.ok) files = b.files(); }
    std::erase_if(files, [](const auto& kv) { return kv.first == as::kTextureTablePath || kv.first.starts_with("cache/derived/"); });
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(p.folder, "assets/textures/base.png"), files["assets/textures/base.png"]));
    auto tree = std::make_shared<MemoryMount>();
    tree->files = std::move(files);
    const jage::test::TempDir root_tmp_12("derived-textures-before-table-mount", false);
    const std::string& root = root_tmp_12.path();
    jage::platform::mount(root, tree);
    jage::scene::Project mp;
    std::string error;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(mp.open(root, error));
    as::Database mdb(root);
    JAGE_CHECK(mdb.open() && mdb.derivations().read_only());
    jage::scene::Document mdoc;
    JAGE_CHECK(mdoc.load(jage::platform::join(root, "scenes/main"), issues));
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    CapturedDiagnostics diag;
    const bool bound = rn::bind_project_assets(renderer, mp, mdb, mdoc, error);
    std::printf("    before the table: bound=%d derived=%u source_reads=%u errors=%zu\n", bound ? 1 : 0, renderer.textures().derived_stats().bound, tree->reads_of("assets/textures/base.png"), diag.count(jage::core::Severity::Error, ""));
    JAGE_CHECK(bound && renderer.textures().find("textures/base.png") != 0 && renderer.textures().derived_stats().bound == 0 && tree->reads_of("assets/textures/base.png") >= 1 && diag.count(jage::core::Severity::Error, "") == 0);
    jage::platform::unmount(root);
    jage::jobs::stop();
}

// Acceptance: a table that does not read is one Error naming it, and the textures it stripped fail with that error, never through a decode.
JAGE_TEST(derivedtextures, a_table_that_does_not_read_is_one_error_and_the_textures_it_stripped_fail_with_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-bad-table");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    { Built b(p, "derived-textures-bad-table-out"); JAGE_CHECK(b.ok); if (b.ok) files = b.files(); }
    JAGE_CHECK(files.contains(std::string(as::kTextureTablePath)) && !files.contains("assets/textures/base.png"));
    const std::string good(files[std::string(as::kTextureTablePath)].begin(), files[std::string(as::kTextureTablePath)].end());
    std::string other_path = good;
    if (const std::size_t at = other_path.find("textures/base.png"); at != std::string::npos) other_path.replace(at, 17, "textures/gone.png");
    const std::string tables[] = {"not json", "{\"format\": 1, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {}}", "{\"format\": 2, \"profile\": 3, \"textures\": {}, \"model_textures\": {}}", other_path};
    int mode = 0;
    for (const std::string& table : tables) {
        auto tree = std::make_shared<MemoryMount>();
        tree->files = files;
        tree->files[std::string(as::kTextureTablePath)].assign(table.begin(), table.end());
        const jage::test::TempDir root_tmp_13("derived-textures-bad-table-" + std::to_string(mode++), false);
        const std::string& root = root_tmp_13.path();
        jage::platform::mount(root, tree);
        jage::scene::Project mp;
        std::string error;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(mp.open(root, error));
        as::Database mdb(root);
        JAGE_CHECK(mdb.open());
        jage::scene::Document mdoc;
        JAGE_CHECK(mdoc.load(jage::platform::join(root, "scenes/main"), issues));
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        CapturedDiagnostics diag;
        const bool first = rn::bind_project_assets(renderer, mp, mdb, mdoc, error);
        const std::string first_error = error;
        error.clear();
        (void)rn::bind_project_assets(renderer, mp, mdb, mdoc, error);
        const std::size_t said = diag.count(jage::core::Severity::Error, std::string(as::kTextureTablePath));
        std::printf("    table %d: bound=%d errors naming it=%zu error=%s\n", mode, first ? 1 : 0, said, first_error.c_str());
        JAGE_CHECK(!first && said == 1 && first_error.find(std::string(as::kTextureTablePath)) != std::string::npos && renderer.textures().find("textures/base.png") == 0 && tree->reads_of("assets/textures/base.png") == 0);
        jage::platform::unmount(root);
    }
    jage::jobs::stop();
}

// Acceptance: a texture only materials use ships without its source, and a load by path binds the derivation of its import settings.
JAGE_TEST(derivedtextures, a_stripped_texture_loaded_by_path_binds_the_derivation_of_its_import_settings) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-by-path");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    // a height map only: the material reads it linear as a height, a load by path as sRGB colour, so it needs its own derivation
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/h.png"), as::encode_png(pattern(32, 9))));
    add_material(p, "materials/h.material.json", "_ParallaxMap", "textures/h.png");
    Built b(p, "derived-textures-by-path-out", "desktop", "desktop", "all");
    JAGE_CHECK(b.ok);
    if (!b.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(b.mount_root, "assets/textures/h.png")));
    const as::TextureTableView view = as::project_texture_table(b.db->root(), b.db->manifest());
    JAGE_CHECK(view.state == as::TextureTableState::Ready && view.table->textures.contains("textures/h.png"));
    if (view.state != as::TextureTableState::Ready || !view.table->textures.contains("textures/h.png")) { jage::jobs::stop(); return; }
    const as::TextureTableEntry& entry = view.table->textures.at("textures/h.png");
    JAGE_CHECK(!entry.source && entry.has_by_path && entry.keys.size() == 2);
    // the build counts the blob only the load by path reads
    std::printf("    by path: build counts %llu textures, %llu blobs, %llu stripped, %llu by-path blobs of %llu bytes\n", static_cast<unsigned long long>(b.br.material_textures),
                static_cast<unsigned long long>(b.br.texture_blobs), static_cast<unsigned long long>(b.br.textures_stripped), static_cast<unsigned long long>(b.br.by_path_blobs), static_cast<unsigned long long>(b.br.by_path_bytes));
    JAGE_CHECK(b.br.texture_profile == "desktop" && b.br.material_textures == 2 && b.br.texture_blobs == 3 && b.br.textures_stripped == 2 && b.br.by_path_blobs == 1 && b.br.by_path_bytes > 0);
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const auto rec = b.db->find_path("textures/h.png");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) { jage::jobs::stop(); return; }
    CapturedDiagnostics diag;
    const std::string reference = rn::bind_texture_asset(renderer, *b.db, rec->id.value, error);
    const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
    std::printf("    by path: reference=%s error=%s native=%u cache_hits=%u\n", reference.c_str(), error.c_str(), ds.native, ds.cache_hits);
    JAGE_CHECK(reference == "textures/h.png" && error.empty() && ds.native == bc_native(*dev) && ds.cache_hits == 1 && diag.count(jage::core::Severity::Error, "") == 0);
    jage::jobs::stop();
}

// A built pack's relaxed entry is keyed with its producer's configuration (identity.fp_config): the reader plans by it, never by its own.
JAGE_TEST(derivedtextures, a_built_packs_relaxed_entry_is_found_by_a_reader_with_the_manifest_configuration) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-fp-config");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    Built b(p, "derived-textures-fp-config-out");
    JAGE_CHECK(b.ok);
    if (!b.ok) { jage::jobs::stop(); return; }
    const jage::core::json::Value* identity = b.content.manifest().find("identity");
    const jage::core::json::Value* fp = identity != nullptr ? identity->find("fp_config") : nullptr;
    JAGE_CHECK(fp != nullptr && fp->as_string() == jage::core::fp_config_id());
    if (fp == nullptr) { jage::jobs::stop(); return; }
    const std::string producer = fp->as_string();
    JAGE_CHECK(b.db->derivations().manifest_fp_config() && b.db->derivations().fp_config() == producer);
    const as::TextureTableView view = as::project_texture_table(b.db->root(), b.db->manifest());
    JAGE_CHECK(view.state == as::TextureTableState::Ready && view.table->textures.contains("textures/base.png"));
    if (view.state != as::TextureTableState::Ready || !view.table->textures.contains("textures/base.png")) { jage::jobs::stop(); return; }
    const std::vector<jage::core::Sha256>& keys = view.table->textures.at("textures/base.png").keys;
    const auto listed = [&](const jage::core::Sha256& k) { return std::find(keys.begin(), keys.end(), k) != keys.end(); };
    rn::DerivedTexturePlan plan;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(rn::plan_derived_texture(*b.db, "textures/base.png", as::TextureRole::Color, true, plan, false, view.table->profile));
    std::printf("    pack configuration \"%s\": planned key %s listed %d, read %d\n", producer.c_str(), plan.key.hex().c_str(), listed(plan.key) ? 1 : 0, b.db->derivations().read(plan.key, bytes) ? 1 : 0);
    JAGE_CHECK(listed(plan.key) && b.db->derivations().read(plan.key, bytes) && !bytes.empty());
    // a reader that keyed by another configuration finds nothing in the pack
    as::set_pack_fp_config(b.mount_root, "another configuration");
    {
        as::Database other(b.mount_root);
        JAGE_CHECK(other.open() && other.derivations().fp_config() == "another configuration");
        rn::DerivedTexturePlan elsewhere;
        JAGE_CHECK(rn::plan_derived_texture(other, "textures/base.png", as::TextureRole::Color, true, elsewhere, false, view.table->profile));
        JAGE_CHECK(!(elsewhere.key == plan.key) && !listed(elsewhere.key) && !other.derivations().has(elsewhere.key));
    }
    as::set_pack_fp_config(b.mount_root, producer);
    jage::jobs::stop();
}

// Acceptance: keep_source and a build.loose folder keep a material-only texture's source; a keep_source that is not a boolean fails the build.
JAGE_TEST(derivedtextures, keep_source_and_a_build_loose_folder_keep_a_material_textures_source) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-keep");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "data")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "data/loose.png"), as::encode_png(pattern(32, 5))));
    add_material(p, "materials/loose.material.json", "_BaseMap", "data/loose.png");
    std::string text;
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(p.folder, "project.json"), text) && jage::core::json::parse(text, v, pe));
    jage::core::json::Object& root = v.as_object();
    auto section = std::find_if(root.begin(), root.end(), [](const auto& kv) { return kv.first == "settings"; });
    if (section == root.end()) { root.emplace_back("settings", jage::core::json::Value(jage::core::json::Object{})); section = root.end() - 1; }
    jage::core::json::Object& settings = section->second.as_object();
    auto build = std::find_if(settings.begin(), settings.end(), [](const auto& kv) { return kv.first == "build"; });
    if (build == settings.end()) { settings.emplace_back("build", jage::core::json::Value(jage::core::json::Object{})); build = settings.end() - 1; }
    build->second.as_object().emplace_back("loose", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value("assets/data")}));
    std::string error;
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "project.json"), jage::core::json::write(v)) && p.project.open(p.folder, error));
    set_settings(p, "textures/base.png", "{\"keep_source\": true}");
    {
        Built b(p, "derived-textures-keep-out");
        JAGE_CHECK(b.ok);
        if (b.ok) {
            const as::TextureTableView view = as::project_texture_table(b.db->root(), b.db->manifest());
            JAGE_CHECK(view.state == as::TextureTableState::Ready && view.table->textures.at("textures/base.png").source && view.table->textures.at("data/loose.png").source);
            JAGE_CHECK(jage::platform::exists(jage::platform::join(b.mount_root, "assets/textures/base.png")) && jage::platform::exists(jage::platform::join(b.mount_root, "assets/data/loose.png")));
        }
    }
    set_settings(p, "textures/base.png", "{\"keep_source\": \"yes\"}");
    Built bad(p, "derived-textures-keep-bad-out");
    std::printf("    keep_source \"yes\": built=%d error=%s\n", bad.ok ? 1 : 0, bad.error.c_str());
    JAGE_CHECK(!bad.ok && bad.error == "assets/textures/base.png: keep_source is not a boolean");
    jage::jobs::stop();
}

// Global shader-graph texture property defaults (declaration: global) keep their source while per-material defaults strip.
JAGE_TEST(derivedtextures, shader_graph_global_texture_default_keeps_its_source) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-sg-global");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "graphs")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/global_default.png"), as::encode_png(pattern(32, 11))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/local_default.png"), as::encode_png(pattern(32, 23))));
    add_material(p, "materials/global_user.material.json", "_BaseMap", "textures/global_default.png");
    add_material(p, "materials/local_user.material.json", "_BaseMap", "textures/local_default.png");

    jage::shadergraph::Graph g;
    g.name = "global-tex";
    jage::shadergraph::Property gp;
    gp.id = "p-global";
    gp.name = "GlobalTex";
    gp.reference = "_GlobalTex";
    gp.type = jage::shadergraph::PropertyType::Texture2D;
    gp.declaration = jage::shadergraph::Declaration::Global;
    gp.texture = "textures/global_default.png";
    g.properties.push_back(std::move(gp));
    jage::shadergraph::Property lp;
    lp.id = "p-local";
    lp.name = "LocalTex";
    lp.reference = "_LocalTex";
    lp.type = jage::shadergraph::PropertyType::Texture2D;
    lp.declaration = jage::shadergraph::Declaration::PerMaterial;
    lp.texture = "textures/local_default.png";
    g.properties.push_back(std::move(lp));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "graphs/global_tex.shadergraph.json"), jage::core::json::write(g.to_json())));

    Built b(p, "derived-textures-sg-global-out");
    JAGE_CHECK(b.ok);
    if (b.ok) {
        const as::TextureTableView view = as::project_texture_table(b.db->root(), b.db->manifest());
        JAGE_CHECK(view.state == as::TextureTableState::Ready && view.table != nullptr);
        if (view.table != nullptr) {
            const auto git = view.table->textures.find("textures/global_default.png");
            const auto lit = view.table->textures.find("textures/local_default.png");
            const bool g_source = git != view.table->textures.end() && git->second.source;
            const bool l_source = lit != view.table->textures.end() && lit->second.source;
            const bool g_file = jage::platform::exists(jage::platform::join(b.mount_root, "assets/textures/global_default.png"));
            const bool l_file = jage::platform::exists(jage::platform::join(b.mount_root, "assets/textures/local_default.png"));
            std::printf("    sg global default: table.source=%d file=%d; per_material default: table.source=%d file=%d\n",
                        g_source ? 1 : 0, g_file ? 1 : 0, l_source ? 1 : 0, l_file ? 1 : 0);
            JAGE_CHECK(g_source && g_file);
            JAGE_CHECK(!l_source && !l_file);
        }
    }
    jage::jobs::stop();
}

// Acceptance: a 16-bit normal map with block compression binds as BC5 within its error; without compression it keeps 11 significant bits.
JAGE_TEST(derivedtextures, a_16_bit_normal_map_binds_bc5_compressed_and_rgba16float_uncompressed) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-normal16");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const as::Image src = normals16(64);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/n16.png"), as::encode_png(src)));
    add_material(p, "materials/n16.material.json", "_BumpMap", "textures/n16.png");
    for (const char* settings : {"{\"role\": \"normal\"}", "{\"role\": \"normal\", \"compression\": \"none\"}"}) {
        set_settings(p, "textures/n16.png", settings);
        rn::DerivedTexturePlan plan;
        JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/n16.png", as::TextureRole::Normal, false, plan));
        const bool none = std::string_view(settings).find("none") != std::string_view::npos;
        Bind b(*dev, p);
        std::vector<std::uint8_t> bytes;
        as::TextureBlob blob;
        JAGE_CHECK(b.ok && p.db->derivations().read(plan.key, bytes) && as::deserialize_texture(bytes, blob));
        const double err = level0_error(blob, src, 2);
        std::printf("    16-bit normal %s: format %d, level 0 max error %.6f, %zu bytes\n", none ? "uncompressed" : "compressed", static_cast<int>(blob.format), err, bytes.size());
        JAGE_CHECK(blob.format == (none ? jage::rhi::Format::RG16Unorm : jage::rhi::Format::BC5Unorm) && b.stats.native + b.stats.decoded >= 1);
        JAGE_CHECK(none ? err == 0.0 : err <= 0.02);
    }
    jage::jobs::stop();
}

// Acceptance: a 16-bit single-channel height map derives as R16Unorm (bit-exact across all levels); its colour view takes BC7Unorm.
JAGE_TEST(derivedtextures, a_16_bit_height_map_keeps_its_precision_by_default) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-height16");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const as::Image src = heights16(64);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/h16.png"), as::encode_png(src)));
    add_material(p, "materials/h16.material.json", "_ParallaxMap", "textures/h16.png");
    rn::DerivedTexturePlan plan, colour;
    JAGE_CHECK(rn::plan_derived_texture(*p.db, "textures/h16.png", as::TextureRole::Height, false, plan) && rn::plan_derived_texture(*p.db, "textures/h16.png", as::TextureRole::Color, false, colour));
    Bind b(*dev, p);
    std::vector<std::uint8_t> bytes;
    as::TextureBlob blob;
    JAGE_CHECK(b.ok && p.db->derivations().read(plan.key, bytes) && as::deserialize_texture(bytes, blob));
    const double err = level0_error(blob, src, 1);
    std::printf("    16-bit height: format %d, level 0 max error %.6f, %zu bytes; as a colour map %d\n", static_cast<int>(blob.format), err, bytes.size(), static_cast<int>(colour.target.format));
    JAGE_CHECK(blob.format == jage::rhi::Format::R16Unorm && err == 0.0 && colour.target.format == jage::rhi::Format::BC7Unorm && !(plan.key == colour.key));
    jage::jobs::stop();
}

// Acceptance: a device without linear filtering for 16-bit UNORM formats falls back to RGBA16Float with one warning per format.
JAGE_TEST(derivedtextures, unfilterable_unorm16_device_falls_back_to_rgba16float_with_one_diagnostic) {
    namespace r = jage::rhi;
    struct UnfilterableUnorm16Device final : r::Device {
        explicit UnfilterableUnorm16Device(std::unique_ptr<r::Device> inner) : inner_(std::move(inner)) {}
        const r::Capabilities& capabilities() const noexcept override { return inner_->capabilities(); }
        bool validation() const noexcept override { return inner_->validation(); }
        bool supports_format(r::Format f, std::uint32_t u) const noexcept override {
            if ((u & r::TextureUsage::SampledLinear) != 0 && (f == r::Format::R16Unorm || f == r::Format::RG16Unorm || f == r::Format::RGBA16Unorm)) return false;
            return inner_->supports_format(f, u);
        }
        void begin_frame() override { inner_->begin_frame(); }
        void end_frame() override { inner_->end_frame(); }
        void reclaim_deferred() override { inner_->reclaim_deferred(); }
        std::uint64_t frame_index() const noexcept override { return inner_->frame_index(); }
        std::uint32_t frames_in_flight() const noexcept override { return inner_->frames_in_flight(); }
        r::FrameStats frame_stats() const noexcept override { return inner_->frame_stats(); }
        r::BufferHandle create_buffer(const r::BufferDesc& d, std::span<const std::uint8_t> i) override { return inner_->create_buffer(d, i); }
        r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> i) override { return inner_->create_texture(d, i); }
        r::SamplerHandle create_sampler(const r::SamplerDesc& d) override { return inner_->create_sampler(d); }
        std::unique_ptr<r::ShaderObject> create_shader(const r::ShaderDesc& d) override { return inner_->create_shader(d); }
        r::PipelineHandle create_graphics_pipeline(const r::GraphicsPipelineDesc& d) override { return inner_->create_graphics_pipeline(d); }
        r::PipelineHandle create_compute_pipeline(const r::ComputePipelineDesc& d) override { return inner_->create_compute_pipeline(d); }
        void keep_ahead(r::PipelineHandle h) override { inner_->keep_ahead(h); }
        void keep_ahead(const r::ShaderDesc& d, std::unique_ptr<r::ShaderObject> s) override { inner_->keep_ahead(d, std::move(s)); }
        std::size_t kept_ahead() const noexcept override { return inner_->kept_ahead(); }
        r::QueryPoolHandle create_query_pool(std::uint32_t n) override { return inner_->create_query_pool(n); }
        void destroy(r::BufferHandle h) override { inner_->destroy(h); }
        void destroy(r::TextureHandle h) override { inner_->destroy(h); }
        void destroy(r::SamplerHandle h) override { inner_->destroy(h); }
        void destroy(r::PipelineHandle h) override { inner_->destroy(h); }
        void destroy(r::QueryPoolHandle h) override { inner_->destroy(h); }
        bool alive(r::BufferHandle h) const noexcept override { return inner_->alive(h); }
        bool alive(r::TextureHandle h) const noexcept override { return inner_->alive(h); }
        bool alive(r::SamplerHandle h) const noexcept override { return inner_->alive(h); }
        bool alive(r::PipelineHandle h) const noexcept override { return inner_->alive(h); }
        std::uint32_t bindless_index(r::BufferHandle h) const noexcept override { return inner_->bindless_index(h); }
        std::uint32_t bindless_index(r::TextureHandle h) const noexcept override { return inner_->bindless_index(h); }
        std::uint32_t bindless_index(r::SamplerHandle h) const noexcept override { return inner_->bindless_index(h); }
        std::uint32_t bindless_alias(std::uint32_t idx, std::uint32_t w) override { return inner_->bindless_alias(idx, w); }
        std::uint32_t bindless_alias_again(std::uint32_t idx, std::uint32_t w) override { return inner_->bindless_alias_again(idx, w); }
        void bindless_unalias(std::uint32_t a) override { inner_->bindless_unalias(a); }
        void bindless_window_release(std::uint32_t w) override { inner_->bindless_window_release(w); }
        std::uint32_t bindless_free(std::uint32_t w) const noexcept override { return inner_->bindless_free(w); }
        bool rebind_bindless(std::uint32_t idx, r::TextureHandle to) override { return inner_->rebind_bindless(idx, to); }
        r::TextureDesc texture_desc(r::TextureHandle h) const noexcept override { return inner_->texture_desc(h); }
        std::uint64_t buffer_size(r::BufferHandle h) const noexcept override { return inner_->buffer_size(h); }
        void* map(r::BufferHandle h) override { return inner_->map(h); }
        void unmap(r::BufferHandle h) override { inner_->unmap(h); }
        r::CommandList* create_command_list(r::QueueType q, std::string_view n) override { return inner_->create_command_list(q, n); }
        void destroy_command_list(r::CommandList* l) override { inner_->destroy_command_list(l); }
        std::uint64_t submit(r::QueueType q, std::span<r::CommandList* const> l) override { return inner_->submit(q, l); }
        std::uint64_t completed_value(r::QueueType q) const noexcept override { return inner_->completed_value(q); }
        std::uint64_t submitted_value(r::QueueType q) const noexcept override { return inner_->submitted_value(q); }
        void wait(r::QueueType q, std::uint64_t v) override { inner_->wait(q, v); }
        void queue_wait(r::QueueType a, r::QueueType b, std::uint64_t v) override { inner_->queue_wait(a, b, v); }
        void wait_idle() override { inner_->wait_idle(); }
        std::uint64_t gpu_errors() const noexcept override { return inner_->gpu_errors(); }
        std::string lost_reason() const override { return inner_->lost_reason(); }
        std::uint64_t gpu_recovery_errors() const noexcept override { return inner_->gpu_recovery_errors(); }
        r::TimelineObjects timeline_objects() const override { return inner_->timeline_objects(); }
        std::vector<r::MemoryUse> memory_by_name() const override { return inner_->memory_by_name(); }
        bool resolve_timestamps(r::QueryPoolHandle p, std::span<std::uint64_t> o) override { return inner_->resolve_timestamps(p, o); }
        r::SwapchainHandle create_swapchain(const r::SwapchainDesc& d) override { return inner_->create_swapchain(d); }
        void resize_swapchain(r::SwapchainHandle s, std::uint32_t w, std::uint32_t h) override { inner_->resize_swapchain(s, w, h); }
        void set_vsync_count(r::SwapchainHandle s, std::uint32_t c) override { inner_->set_vsync_count(s, c); }
        std::uint32_t vsync_count(r::SwapchainHandle s) const noexcept override { return inner_->vsync_count(s); }
        void destroy_swapchain(r::SwapchainHandle s) override { inner_->destroy_swapchain(s); }
        r::TextureHandle acquire_image(r::SwapchainHandle s) override { return inner_->acquire_image(s); }
        std::uint32_t swapchain_quarter_turns(r::SwapchainHandle s) const noexcept override { return inner_->swapchain_quarter_turns(s); }
        void present(r::SwapchainHandle s) override { inner_->present(s); }
        std::string pipeline_cache_directory() const override { return inner_->pipeline_cache_directory(); }
        void pipeline_cache_flush() override { inner_->pipeline_cache_flush(); }
        std::unique_ptr<r::Device> inner_;
    };
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    UnfilterableUnorm16Device dev(r::create_device(dd));
    std::vector<std::string> warnings;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };
    rn::TextureStore store(dev);
    const as::Image h = heights16(8);
    as::Image n = normals16(8);
    n.channels = 2;
    const as::Image m = normals16(8);  // 4 channels
    as::TextureBlob hblob;
    hblob.format = r::Format::R16Unorm; hblob.width = hblob.height = 8;
    std::string err;
    as::TextureMip hmip{8, 8, {}};
    JAGE_CHECK(as::encode_texture(h, as::TextureRole::Height, r::Format::R16Unorm, 1, hmip.bytes, err));
    hblob.mips.push_back(std::move(hmip));
    jage::core::set_diagnostic_listener(on_diag, &warnings, nullptr);
    const std::uint32_t i_h1 = store.add_derived("fb/h1", hblob);
    const std::uint32_t i_h2 = store.add_mips("fb/h2", std::span<const as::Image>(&h, 1));
    const std::uint32_t i_n1 = store.add_mips("fb/n1", std::span<const as::Image>(&n, 1));
    const std::uint32_t i_n2 = store.add_array("fb/narr", std::span<const as::Image>(&n, 1), false, {}, as::TextureRole::Normal);
    const std::uint32_t i_m1 = store.add_staged("fb/m1", std::span<const as::Image>(&m, 1));
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(i_h1 != 0 && i_h2 != 0 && i_n1 != 0 && i_n2 != 0 && i_m1 != 0);
    JAGE_CHECK(store.format("fb/h1") == r::Format::RGBA16Float && store.format("fb/h2") == r::Format::RGBA16Float);
    JAGE_CHECK(store.format("fb/n1") == r::Format::RGBA16Float && store.format("fb/narr") == r::Format::RGBA16Float);
    JAGE_CHECK(store.format("fb/m1") == r::Format::RGBA16Float);
    std::size_t r16_w = 0, rg16_w = 0, rgba16_w = 0;
    for (const std::string& w : warnings) {
        if (w.find("r16-unorm") != std::string::npos) ++r16_w;
        if (w.find("rg16-unorm") != std::string::npos) ++rg16_w;
        if (w.find("rgba16-unorm") != std::string::npos) ++rgba16_w;
    }
    std::printf("    unorm16 fallback warnings: total=%zu (r16=%zu rg16=%zu rgba16=%zu)\n", warnings.size(), r16_w, rg16_w, rgba16_w);
    JAGE_CHECK(r16_w == 1 && rg16_w == 1 && rgba16_w == 1 && warnings.size() == 3);
    // upload_bytes_for counts the actually created format: RGBA16Float (8 B/texel) on fallback, 2/4/8 B/texel on a capable device
    JAGE_CHECK(store.upload_bytes_for(std::span<const as::Image>(&h, 1)) == 8u * 8u * 8u);
    JAGE_CHECK(store.upload_bytes_for(std::span<const as::Image>(&n, 1)) == 8u * 8u * 8u);
    JAGE_CHECK(store.upload_bytes_for(std::span<const as::Image>(&m, 1)) == 8u * 8u * 8u);
    std::unique_ptr<r::Device> capable = r::create_device(dd);
    rn::TextureStore capable_store(*capable);
    JAGE_CHECK(capable_store.upload_bytes_for(std::span<const as::Image>(&h, 1)) == 8u * 8u * 2u);
    JAGE_CHECK(capable_store.upload_bytes_for(std::span<const as::Image>(&n, 1)) == 8u * 8u * 4u);
    JAGE_CHECK(capable_store.upload_bytes_for(std::span<const as::Image>(&m, 1)) == 8u * 8u * 8u);
}

// Acceptance: 100 renderers of one material plan each of its textures once per bind, loose and in a pack, and the pack reads its table once.
JAGE_TEST(derivedtextures, instantiating_100_renderers_of_one_material_plans_each_texture_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-100");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    // ONE Lit material of four textures: base, normal, mask and occlusion
    rn::MaterialAsset m;
    m.shader = "Lit";
    const char* maps[4][2] = {{"_BaseMap", "textures/base.png"}, {"_BumpMap", "textures/n.png"}, {"_MetallicGlossMap", "textures/mask.png"}, {"_OcclusionMap", "textures/ao.png"}};
    for (int i = 1; i < 4; ++i) JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, std::string("assets/") + maps[i][1]), as::encode_png(pattern(64, static_cast<std::uint8_t>(i * 40)))));
    for (const auto& map : maps) m.textures[map[0]] = map[1];
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/m.material.json"), jage::core::json::write(m.to_json())) && p.reopen());
    set_settings(p, "textures/n.png", "{\"role\": \"normal\"}");
    const jage::core::json::Value mr = p.doc.find(p.doc.all().front())->components["MeshRenderer"];
    for (int i = 1; i < 100; ++i) p.doc.create("renderer" + std::to_string(i), jage::scene::LocalId{}).components["MeshRenderer"] = mr;
    auto measure = [&](const char* what, jage::scene::Project& project, as::Database& db, jage::scene::Document& doc) {
        for (int run = 0; run < 5; ++run) {
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error));
            const std::uint64_t calls = rn::derived_texture_plan_calls(), reads = as::texture_table_reads();
            const std::int64_t t0 = jage::platform::monotonic_ns();
            JAGE_CHECK(rn::bind_project_assets(renderer, project, db, doc, error));
            const double ms = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6;
            const std::uint64_t plan_calls = rn::derived_texture_plan_calls() - calls, table_reads = as::texture_table_reads() - reads;
            std::printf("    measure %s run %d: 100 renderers of one material of 4 textures, one bind: %.3f ms, plan_calls=%llu table_reads=%llu\n", what, run, ms,
                        static_cast<unsigned long long>(plan_calls), static_cast<unsigned long long>(table_reads));
            JAGE_CHECK(plan_calls == 4 && table_reads == 0);
        }
    };
    { Bind warm(*dev, p); JAGE_CHECK(warm.ok); }
    measure("loose", p.project, *p.db, p.doc);
    Built b(p, "derived-textures-100-out");
    JAGE_CHECK(b.ok);
    if (b.ok) {
        const std::uint64_t reads = as::texture_table_reads();
        { rn::Renderer first(*dev); std::string error; JAGE_CHECK(first.init(error) && rn::bind_project_assets(first, b.project, *b.db, b.doc, error)); }
        JAGE_CHECK(as::texture_table_reads() - reads == 1);
        measure("pack", b.project, *b.db, b.doc);
    }
    jage::jobs::stop();
}

// Acceptance: a 2 x 2 material texture has no derivation, so its build ships its source with no blob and no table entry.
JAGE_TEST(derivedtextures, a_material_texture_under_four_texels_ships_its_source_and_binds_it_directly) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-tiny");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/base.png"), as::encode_png(pattern(2, 1))));
    JAGE_CHECK(p.reopen());
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(!rn::plan_derived_texture(*p.db, "textures/base.png", as::TextureRole::Color, true, plan));
    {
        Bind b(*dev, p);
        JAGE_CHECK(b.ok && b.stats.bound == 0 && b.renderer->textures().find("textures/base.png") != 0 && b.renderer->textures().size("textures/base.png")[0] == 2);
    }
    Built built(p, "derived-textures-tiny-out");
    JAGE_CHECK(built.ok);
    if (built.ok) {
        std::size_t blobs = 0;
        for (const auto& [file, bytes] : built.files()) if (file.starts_with("cache/derived/")) ++blobs;
        const as::TextureTableView view = as::project_texture_table(built.db->root(), built.db->manifest());
        JAGE_CHECK(view.state == as::TextureTableState::Ready && !view.table->textures.contains("textures/base.png") && blobs == 0);
        JAGE_CHECK(jage::platform::exists(jage::platform::join(built.mount_root, "assets/textures/base.png")));
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && rn::bind_project_assets(renderer, built.project, *built.db, built.doc, error) && renderer.textures().find("textures/base.png") != 0);
    }
    jage::jobs::stop();
}

// Acceptance: a pack remounted at the same root with a changed table is read once again, and the bind's plans and errors follow the new tree.
JAGE_TEST(derivedtextures, a_pack_remounted_with_a_changed_table_binds_by_the_new_table) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-remount");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    { Built b(p, "derived-textures-remount-out"); JAGE_CHECK(b.ok); if (b.ok) files = b.files(); }
    const std::string table_path(as::kTextureTablePath);
    as::TextureTable built;
    std::string error;
    JAGE_CHECK(files.contains(table_path) && as::parse_texture_table(std::string(files[table_path].begin(), files[table_path].end()), built, error) && built.textures.contains("textures/base.png"));
    if (!built.textures.contains("textures/base.png")) { jage::jobs::stop(); return; }
    // stripped in a form no material reads: one Error per mount; kept with its source: its blob binds, no Error
    as::TextureTable broken = built, kept = built;
    broken.textures["textures/base.png"].keys = {jage::core::sha256(std::string_view("not this form"))};
    broken.textures["textures/base.png"].by_path = broken.textures["textures/base.png"].keys.front();
    kept.textures["textures/base.png"].source = true;
    std::vector<std::uint8_t> source;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(p.folder, "assets/textures/base.png"), source));
    const jage::test::TempDir root_tmp_14("derived-textures-remount-mount", false);
    const std::string& root = root_tmp_14.path();
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    CapturedDiagnostics diag;
    auto mount = [&](const as::TextureTable& table, bool with_source) {
        auto tree = std::make_shared<MemoryMount>();
        tree->files = files;
        const std::string text = as::texture_table_json(table);
        tree->files[table_path].assign(text.begin(), text.end());
        if (with_source) tree->files["assets/textures/base.png"] = source;
        jage::platform::unmount(root);
        jage::platform::mount(root, tree);
        return tree;
    };
    // the renderer's one texture store across the remounts: its derived source over each mount's database, asked twice
    using Status = rn::TextureStore::DerivedTextureStatus;
    auto ask = [&](const char* what) {
        as::Database mdb(root);
        JAGE_CHECK(mdb.open() && mdb.derivations().read_only());
        const std::uint64_t reads = as::texture_table_reads();
        const rn::TextureStore::DerivedSource source = rn::project_derived_source(mdb, renderer.textures());
        as::TextureBlob blob;
        std::string ask_error;
        const Status first_status = source("textures/base.png", as::TextureRole::Color, true, false, true, blob, ask_error);
        const Status second_status = source("textures/base.png", as::TextureRole::Color, true, false, true, blob, ask_error);
        const std::size_t said = diag.count(jage::core::Severity::Error, "the build derived it in no form");
        std::printf("    %s: status %d then %d, table_reads=%llu, errors so far=%zu\n", what, static_cast<int>(first_status), static_cast<int>(second_status), static_cast<unsigned long long>(as::texture_table_reads() - reads), said);
        return std::tuple{first_status, second_status, as::texture_table_reads() - reads, said};
    };
    (void)mount(broken, false);
    const auto [s1, s2, r1, e1] = ask("stripped");
    JAGE_CHECK(s1 == Status::PackMissing && s2 == Status::PackMissing && r1 == 1 && e1 == 1);
    (void)mount(broken, false);
    const auto [s3, s4, r2, e2] = ask("stripped, remounted");
    JAGE_CHECK(s3 == Status::PackMissing && s4 == Status::PackMissing && r2 == 1 && e2 == 2);
    (void)mount(kept, true);
    const auto [s5, s6, r3, e3] = ask("kept, remounted");
    JAGE_CHECK(s5 == Status::Bound && s6 == Status::Bound && r3 == 1 && e3 == 2);
    jage::platform::unmount(root);
    jage::jobs::stop();
}

// GPU hardware BC7 decode (Metal, Vulkan, D3D12) matches decode_bc7_block bit-for-bit across all 8 modes, all 64 partitions and encoder output; reserved mode 8 is CPU-only (manual 10).
JAGE_TEST(derivedtextures, bc7_gpu_decode_matches_cpu_decoder_across_all_modes_and_partitions) {
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-bc7-gpu-verify", true);
    if (!jage::test::require_graphics_device(dev, "BC7 GPU decode verification")) return;
    if (!dev->supports_format(r::Format::BC7Unorm, r::TextureUsage::Sampled)) {
        std::printf("    device has no native BC7Unorm sampling: skipped\n");
        return;
    }
    const std::string rhi_dir = jage::platform::join(sh::engine_library_path(), "rhi");
    sh::CompileRequest req;
    req.source_path = jage::platform::join(rhi_dir, "storage_read.slang");
    req.search_paths.push_back(rhi_dir);
    req.entry = "csRead";
    req.stage = sh::Stage::Compute;
    req.target = r::shader_target(*dev);
    const sh::CompileResult comp = sh::compile(req);
    JAGE_CHECK(comp.ok);
    if (!comp.ok) { std::printf("    storage_read.slang: %s\n", comp.diagnostics.c_str()); return; }
    std::vector<r::ShaderBinding> bindings;
    std::uint32_t uint_slot = 0, out_slot = 0;
    for (const sh::Binding& b : comp.bindings) {
        r::BindingKind k = r::BindingKind::StorageBuffer;
        if (b.kind == sh::BindingKind::ConstantBuffer) k = r::BindingKind::ConstantBuffer;
        else if (b.kind == sh::BindingKind::Texture) k = r::BindingKind::Texture;
        else if (b.kind == sh::BindingKind::Sampler) k = r::BindingKind::Sampler;
        else if (b.kind == sh::BindingKind::StorageTexture) k = r::BindingKind::StorageTexture;
        else if (b.kind == sh::BindingKind::PushConstant) k = r::BindingKind::PushConstants;
        bindings.push_back(r::ShaderBinding{b.name, k, b.set, b.slot, b.size, b.writable, b.texture});
        if (b.name == "gUint") uint_slot = b.slot;
        if (b.name == "gOut") out_slot = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = comp.code;
    sd.entry = "csRead";
    sd.bindings = bindings;
    if (comp.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = comp.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = comp.key;
    sd.name = "bc7-gpu-read";
    std::unique_ptr<r::ShaderObject> shader = dev->create_shader(sd);
    JAGE_CHECK(shader != nullptr);
    if (!shader) return;
    r::ComputePipelineDesc cpd;
    cpd.compute = shader.get();
    cpd.name = "bc7-gpu-read";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cpd);
    JAGE_CHECK(pipe.valid());
    if (!pipe.valid()) return;

    // 320 blocks (20 x 16 blocks = 80 x 64 texels): all 8 modes, all 64 2-subset and 3-subset partitions and encoder output.
    constexpr std::uint32_t kBw = 20, kBh = 16, kW = kBw * 4, kH = kBh * 4;
    std::vector<std::uint8_t> blocks;
    blocks.reserve(kBw * kBh * 16);
    auto push_seeded = [&](std::uint32_t seed, int mode, int header_bits, int header_val) {
        std::array<std::uint8_t, 16> blk{};
        std::uint32_t s = seed * 2654435761u + 0x9E3779B9u;
        for (int i = 0; i < 16; ++i) { s = s * 1664525u + 1013904223u; blk[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(s >> 24); }
        const int total_prefix = mode + 1 + header_bits;
        const std::uint32_t prefix = (1u << mode) | (static_cast<std::uint32_t>(header_val) << (mode + 1));
        for (int bit = 0; bit < total_prefix; ++bit) {
            const std::size_t byte_i = static_cast<std::size_t>(bit >> 3);
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (bit & 7));
            if ((prefix >> bit) & 1u) blk[byte_i] |= mask;
            else blk[byte_i] &= static_cast<std::uint8_t>(~mask);
        }
        blocks.insert(blocks.end(), blk.begin(), blk.end());
    };
    for (int p = 0; p < 16; ++p) push_seeded(100u + static_cast<std::uint32_t>(p), 0, 4, p);
    for (int p = 0; p < 64; ++p) push_seeded(200u + static_cast<std::uint32_t>(p), 1, 6, p);
    for (int p = 0; p < 64; ++p) push_seeded(300u + static_cast<std::uint32_t>(p), 2, 6, p);
    for (int p = 0; p < 64; ++p) push_seeded(400u + static_cast<std::uint32_t>(p), 3, 6, p);
    for (int i = 0; i < 8; ++i) push_seeded(500u + static_cast<std::uint32_t>(i), 4, 3, i);
    for (int rot = 0; rot < 4; ++rot) push_seeded(600u + static_cast<std::uint32_t>(rot), 5, 2, rot);
    for (int k = 0; k < 4; ++k) push_seeded(700u + static_cast<std::uint32_t>(k), 6, 0, 0);
    for (int p = 0; p < 64; ++p) push_seeded(800u + static_cast<std::uint32_t>(p), 7, 6, p);

    // Add real encoder output covering modes 1, 3, 5 (rotations 0..3), 6 and 7.
    std::array<bool, 8> modes_seen{};
    std::array<bool, 4> rot_seen{};
    auto push_encoded = [&](const std::uint8_t* rgba, int quality) {
        std::uint8_t enc[16];
        as::encode_bc7_block(rgba, enc, quality);
        int m = 0;
        while (m < 8 && ((enc[0] >> m) & 1u) == 0u) ++m;
        if (m < 8) modes_seen[static_cast<std::size_t>(m)] = true;
        if (m == 5) rot_seen[static_cast<std::size_t>((enc[0] >> 6) & 3u)] = true;
        blocks.insert(blocks.end(), enc, enc + 16);
    };
    std::uint8_t src[64];
    // Mode 6: smooth 4D RGBA ramp (16 distinct levels along one 4D line)
    for (int i = 0; i < 16; ++i) {
        src[i * 4] = static_cast<std::uint8_t>(10 + i * 15);
        src[i * 4 + 1] = static_cast<std::uint8_t>(240 - i * 14);
        src[i * 4 + 2] = static_cast<std::uint8_t>(30 + i * 12);
        src[i * 4 + 3] = static_cast<std::uint8_t>(15 + i * 16);
    }
    push_encoded(src, 2);
    // Mode 1: two-cluster opaque with crisp 1D colour ramps (top: teal -> lime, bottom: crimson -> gold)
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = src + (y * 4 + x) * 4;
        const int t = y < 2 ? (x + y) : (x + (y - 2));
        if (y < 2) { px[0] = static_cast<std::uint8_t>(16 + t * 20); px[1] = static_cast<std::uint8_t>(180 + t * 14); px[2] = static_cast<std::uint8_t>(190 - t * 28); }
        else { px[0] = static_cast<std::uint8_t>(210 + t * 8); px[1] = static_cast<std::uint8_t>(32 + t * 34); px[2] = static_cast<std::uint8_t>(24 + t * 6); }
        px[3] = 255;
    }
    push_encoded(src, 2);
    // Mode 3: two-cluster opaque needing 7+p endpoint precision across two distinct halves
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = src + (y * 4 + x) * 4;
        if (y < 2) { px[0] = static_cast<std::uint8_t>(30 + x * 20); px[1] = static_cast<std::uint8_t>(200 + y * 25); px[2] = static_cast<std::uint8_t>(30 + x * 10); }
        else { px[0] = static_cast<std::uint8_t>(210 + x * 12); px[1] = static_cast<std::uint8_t>(40 + (y - 2) * 30); px[2] = static_cast<std::uint8_t>(20 + x * 25); }
        px[3] = 255;
    }
    push_encoded(src, 2);
    // Mode 5 rotations 0..3: one channel varies vertically while the other three vary horizontally
    for (int rot = 0; rot < 4; ++rot) {
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            std::uint8_t vals[4] = {static_cast<std::uint8_t>(20 + x * 70), static_cast<std::uint8_t>(230 - x * 65), static_cast<std::uint8_t>(30 + x * 60), static_cast<std::uint8_t>(20 + y * 70)};
            if (rot == 1) std::swap(vals[0], vals[3]);
            else if (rot == 2) std::swap(vals[1], vals[3]);
            else if (rot == 3) std::swap(vals[2], vals[3]);
            std::memcpy(src + (y * 4 + x) * 4, vals, 4);
        }
        push_encoded(src, 2);
    }
    // Mode 7: two-cluster RGBA with varying alpha in both halves
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = src + (y * 4 + x) * 4;
        if (y < 2) { px[0] = static_cast<std::uint8_t>(220 - x * 12); px[1] = static_cast<std::uint8_t>(30 + x * 8); px[2] = static_cast<std::uint8_t>(20 + x * 6); px[3] = static_cast<std::uint8_t>(30 + x * 35); }
        else { px[0] = static_cast<std::uint8_t>(20 + x * 8); px[1] = static_cast<std::uint8_t>(210 - x * 14); px[2] = static_cast<std::uint8_t>(230 - x * 10); px[3] = static_cast<std::uint8_t>(240 - x * 35); }
    }
    push_encoded(src, 2);
    while (blocks.size() < kBw * kBh * 16) push_seeded(900u + static_cast<std::uint32_t>(blocks.size() / 16), 6, 0, 0);
    JAGE_CHECK(modes_seen[1] && modes_seen[3] && modes_seen[5] && modes_seen[6] && modes_seen[7]);
    JAGE_CHECK(rot_seen[0] && rot_seen[1] && rot_seen[2] && rot_seen[3]);

    r::TextureDesc td;
    td.format = r::Format::BC7Unorm;
    td.width = kW;
    td.height = kH;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.name = "bc7-gpu-verify-tex";
    const r::TextureHandle bc7_tex = dev->create_texture(td);
    r::TextureDesc ud;
    ud.format = r::Format::RGBA8Uint;
    ud.width = ud.height = 1;
    ud.usage = r::TextureUsage::Sampled;
    ud.name = "bc7-gpu-verify-uint";
    const r::TextureHandle dummy_uint = dev->create_texture(ud);
    const std::uint32_t pitch = r::texture_copy_pitch(kBw * 16);
    r::BufferDesc ub;
    ub.size = static_cast<std::uint64_t>(pitch) * kBh;
    ub.memory = r::MemoryKind::Upload;
    ub.usage = r::BufferUsage::CopySource;
    ub.name = "bc7-gpu-verify-upload";
    const r::BufferHandle up = dev->create_buffer(ub);
    if (auto* dst = static_cast<std::uint8_t*>(dev->map(up)); dst != nullptr) {
        for (std::uint32_t by = 0; by < kBh; ++by)
            std::memcpy(dst + static_cast<std::size_t>(by) * pitch, blocks.data() + static_cast<std::size_t>(by) * kBw * 16, kBw * 16);
        dev->unmap(up);
    }
    r::BufferDesc ob;
    ob.size = static_cast<std::uint64_t>(kW) * kH * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "bc7-gpu-verify-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "bc7-gpu-verify-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    JAGE_CHECK(bc7_tex.valid() && dummy_uint.valid() && up.valid() && out.valid() && back.valid());
    if (!bc7_tex.valid() || !dummy_uint.valid() || !up.valid() || !out.valid() || !back.valid()) return;

    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "bc7-gpu-verify");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{bc7_tex, r::ResourceState::Common, r::ResourceState::CopyDest}, {dummy_uint, r::ResourceState::Common, r::ResourceState::ShaderRead}};
    cl->barrier(to_copy, {});
    cl->copy_buffer_to_texture(up, 0, pitch, bc7_tex, r::TextureRegion{});
    const r::TextureBarrier to_read[] = {{bc7_tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
    const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier(to_read, to_write);
    const r::TextureHandle used[] = {bc7_tex};
    cl->use_resources(used, {});
    r::ComputePassDesc cp;
    cp.name = "bc7-gpu-verify";
    cl->begin_compute_pass(cp);
    cl->set_pipeline(pipe);
    const std::uint32_t pc[4] = {kW, kH, dev->bindless_index(bc7_tex), 0u};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
    cl->set_parameter_texture(r::BindingKind::Texture, uint_slot, dummy_uint, r::TextureRange{});
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, out_slot, out, 0);
    cl->dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_back[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_back);
    cl->copy_buffer(out, 0, back, 0, ob.size);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));

    std::vector<float> gpu(static_cast<std::size_t>(kW) * kH * 4);
    std::memcpy(gpu.data(), dev->map(back), ob.size);
    dev->unmap(back);
    as::Image cpu;
    std::string dec_err;
    JAGE_CHECK(as::decode_texture(r::Format::BC7Unorm, kW, kH, blocks, cpu, dec_err));
    std::uint32_t diff_texels = 0, first_diff = 0;
    std::vector<bool> block_reported(static_cast<std::size_t>(kBw) * kBh, false);
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) {
        const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
        bool bad = false;
        for (int c = 0; c < 4; ++c) {
            const int g = static_cast<int>(std::lround(gpu[idx + static_cast<std::size_t>(c)] * 255.0f));
            if (g != static_cast<int>(cpu.pixels[idx + static_cast<std::size_t>(c)])) bad = true;
        }
        if (bad) {
            if (diff_texels == 0) first_diff = y * kW + x;
            const std::uint32_t b = (y / 4) * kBw + (x / 4);
            if (!block_reported[b]) {
                block_reported[b] = true;
                const std::uint8_t* blk = blocks.data() + static_cast<std::size_t>(b) * 16;
                int m = 0;
                while (m < 8 && ((blk[0] >> m) & 1u) == 0u) ++m;
                std::printf("    GPU/CPU diff in block %u (mode %d) first at (%u,%u): gpu=(%ld,%ld,%ld,%ld) cpu=(%u,%u,%u,%u) bytes",
                            b, m, x, y, std::lround(gpu[idx] * 255.0f), std::lround(gpu[idx + 1] * 255.0f),
                            std::lround(gpu[idx + 2] * 255.0f), std::lround(gpu[idx + 3] * 255.0f),
                            cpu.pixels[idx], cpu.pixels[idx + 1], cpu.pixels[idx + 2], cpu.pixels[idx + 3]);
                for (int i = 0; i < 16; ++i) std::printf(" %02X", blk[i]);
                std::printf("\n");
            }
            ++diff_texels;
        }
    }
    std::printf("    BC7 GPU (%s) vs CPU decode across %u blocks (%u texels): %u differing texels (first=%u)\n",
                std::string(r::backend_name(dev->capabilities().backend)).c_str(), kBw * kBh, kW * kH, diff_texels, first_diff);
    JAGE_CHECK(diff_texels == 0);
    dev->destroy_command_list(cl);
    dev->destroy(back);
    dev->destroy(out);
    dev->destroy(up);
    dev->destroy(dummy_uint);
    dev->destroy(bc7_tex);
    dev->destroy(pipe);
    dev->wait_idle();
}

// Choke-point mip counter in assets::build_mips attributes every cause and catches unattributed Other calls.
JAGE_TEST(derivedtextures, choke_point_mip_counter_catches_every_cause) {
    const as::Image img = pattern(8, 1);
    const as::MipBuildStats base = as::mip_build_stats();
    (void)as::build_mips(img, as::TextureRole::Color, 0);
    { const as::MipBuildScope s(as::MipBuildCause::AssetBind); (void)as::build_mips(img, as::TextureRole::Color, 0); }
    { const as::MipBuildScope s(as::MipBuildCause::Derivation); (void)as::build_mips(img, as::TextureRole::Color, 0); }
    { const as::MipBuildScope s(as::MipBuildCause::RuntimeTexture); (void)as::build_mips(img, as::TextureRole::Color, 0); }
    { const as::MipBuildScope s(as::MipBuildCause::Terrain); (void)as::build_mips(img, as::TextureRole::Color, 0); }
    { const as::MipBuildScope s(as::MipBuildCause::Water); (void)as::build_mips(img, as::TextureRole::Color, 0); }
    const as::MipBuildStats d = as::mip_build_stats() - base;
    JAGE_CHECK(d.other == 1 && d.asset_bind == 1 && d.derivation == 1 && d.runtime_texture == 1 && d.terrain == 1 && d.water == 1 && d.engine_total() == 5 && d.total() == 6);
}

// Acceptance: a built client binds all 5 model material slots, inferred _BumpMap without manifest role, and ShaderGraph NormalMap default with 0 mips built.
JAGE_TEST(derivedtextures, model_material_inferred_normal_and_graph_maps_bind_derived_with_zero_mips_built) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-jage1403");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets_dir = jage::platform::join(p.folder, "assets");
    (void)jage::platform::create_directories(jage::platform::join(assets_dir, "models"));
    // 1. glTF model with embedded maps across all 5 model material slots (_BaseMap, _EmissionMap, _BumpMap, _OcclusionMap, _MetallicGlossMap)
    as::Model model;
    as::MeshPrimitive prim;
    prim.name = "hull";
    prim.positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    prim.normals.assign(4, as::Vec3{0, 0, 1});
    prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    prim.indices = {0, 1, 2, 0, 2, 3};
    prim.material = 0;
    prim.bounds_min = {-1, -1, 0}; prim.bounds_max = {1, 1, 0};
    as::generate_tangents(prim);
    model.meshes.push_back(as::MeshData{"hull", {prim}});
    model.nodes.push_back(as::NodeData{"hull", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    model.roots = {0};
    for (int i = 0; i < 5; ++i) {
        model.images.push_back("embedded:" + std::to_string(i));
        model.embedded_images.push_back(as::encode_png(pattern(32, static_cast<std::uint8_t>(i * 17 + 3))));
    }
    as::MaterialData md;
    md.name = "HullMat";
    md.base_color_texture.image = "embedded:0";
    md.emissive_texture.image = "embedded:1";
    md.normal_texture.image = "embedded:2";
    md.occlusion_texture.image = "embedded:3";
    md.metallic_roughness_texture.image = "embedded:4";
    md.metallic = 0.8f; md.roughness = 0.4f;
    model.materials.push_back(md);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "models/ship.glb"), as::save_glb(model)));
    // 2. Lit material with _BumpMap lacking explicit manifest role: "normal"
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/inferred_bump.png"), as::encode_png(pattern(32, 41))));
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.textures["_BaseMap"] = "textures/base.png";
    lit.textures["_BumpMap"] = "textures/inferred_bump.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets_dir, "materials/lit_bump.material.json"), jage::core::json::write(lit.to_json())));
    // 3. ShaderGraph material with TextureDefault::NormalMap and no manifest role: "normal"
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/graph_norm.png"), as::encode_png(pattern(32, 73))));
    std::string graph_text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets_dir, "materials/panel.shadergraph.json"), graph_text));
    const char* gmat_json = R"({"shader": "ShaderGraph", "graph": "materials/panel.shadergraph.json", "textures": {"_BaseNormal": "textures/graph_norm.png"}, "properties": {}})";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets_dir, "materials/graph_bump.material.json"), gmat_json));
    JAGE_CHECK(p.reopen());
    // Find model material sub-asset id and add renderers for all three materials
    std::string model_mat_id;
    const auto mrec = p.db->find_path("models/ship.glb");
    if (mrec != nullptr) for (const as::SubAsset& s : mrec->subassets) if (s.name == "material:HullMat") model_mat_id = s.id.str();
    const auto lrec = p.db->find_path("materials/lit_bump.material.json");
    const auto grec = p.db->find_path("materials/graph_bump.material.json");
    JAGE_CHECK(!model_mat_id.empty() && lrec != nullptr && grec != nullptr);
    if (model_mat_id.empty() || lrec == nullptr || grec == nullptr) { jage::jobs::stop(); return; }
    auto add_mr = [&](const char* name, const std::string& mat_id) {
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(mat_id));
        p.doc.create(name, jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    };
    add_mr("ship", model_mat_id);
    // the ship also draws its hull and carries an impostor over its model material
    std::string hull_mesh_id;
    if (mrec != nullptr) for (const as::SubAsset& s : mrec->subassets) if (s.name.rfind("mesh:", 0) == 0) hull_mesh_id = s.id.str();
    JAGE_CHECK(!hull_mesh_id.empty());
    for (const jage::scene::LocalId id : p.doc.all())
        if (jage::scene::Entity* e = p.doc.find(id); e != nullptr && e->name == "ship") {
            e->components["MeshRenderer"].as_object().emplace_back("mesh", jage::core::json::Value(hull_mesh_id));
            e->components["Impostor"] = jage::core::json::Value(jage::core::json::Object{});
        }
    add_mr("lit_bump", lrec->id.str());
    add_mr("graph_bump", grec->id.str());
    // Check editor/cold-play document_texture_plans includes model material sub-assets
    const std::vector<rn::DerivedTexturePlan> doc_plans = rn::document_texture_plans(*p.db, p.doc, "desktop");
    std::size_t model_plans = 0;
    for (const rn::DerivedTexturePlan& pl : doc_plans) if (pl.reference.find('#') != std::string::npos) ++model_plans;
    std::printf("    document_texture_plans: total=%zu model_plans=%zu\n", doc_plans.size(), model_plans);
    JAGE_CHECK(model_plans == 5);
    // MR and occlusion plan as linear colour in every block profile: a decodable format and never BC4, which decodes with G = 0 (the bake
    // reads occlusion from G: full occlusion)
    for (const char* profile : {"desktop", "low"}) {
        std::size_t data_plans = 0;
        for (const rn::DerivedTexturePlan& pl : rn::model_material_texture_plans(*p.db, *mrec, profile)) {
            if (pl.model_role != as::ModelTextureRole::MetallicRoughness && pl.model_role != as::ModelTextureRole::Occlusion) continue;
            ++data_plans;
            JAGE_CHECK(pl.target.format != jage::rhi::Format::BC4Unorm && as::texture_format_decodable(pl.target.format));
        }
        JAGE_CHECK(data_plans == 2);
    }
    // Build desktop client and bind in built read-only player path: must build 0 mips!
    Built built(p, "derived-textures-jage1403-out");
    JAGE_CHECK(built.ok);
    if (built.ok) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        CapturedDiagnostics diag;
        const as::MipBuildStats before = as::mip_build_stats();
        const bool bound = rn::bind_project_assets(renderer, built.project, *built.db, built.doc, error);
        const as::MipBuildStats delta = as::mip_build_stats() - before;
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        std::printf("    built bind: bound=%d mips_built=%llu (asset_bind=%llu deriv=%llu) derived_bound=%u native=%u errors=%zu err='%s'\n",
                    bound ? 1 : 0, static_cast<unsigned long long>(delta.engine_total()), static_cast<unsigned long long>(delta.asset_bind),
                    static_cast<unsigned long long>(delta.derivation), ds.bound, ds.native, diag.count(jage::core::Severity::Error, ""), error.c_str());
        JAGE_CHECK(bound && delta.engine_total() == 0 && diag.count(jage::core::Severity::Error, "") == 0 && ds.native + ds.decoded >= 8);
        // Embedded PNGs in the packed model intermediate were stripped while the model still loads its materials/meshes
        const as::TextureTableView tv = as::project_texture_table(built.db->root(), *built.db->manifest_snapshot());
        JAGE_CHECK(tv.state == as::TextureTableState::Ready && tv.table->model_textures.contains("models/ship.glb"));
        // the renderer's five blobs are the one form: no PNG map beside them; each loads by reference, its top mip decoded, and matches
        // the image the unbuilt project loads from the source within the block formats' error (BC7, BC5 with Z rebuilt)
        std::size_t blob_slots = 0, maps = 0, matched = 0;
        if (tv.state == as::TextureTableState::Ready && tv.table->model_textures.contains("models/ship.glb")) {
            for (const auto& [slot, key] : tv.table->model_textures.at("models/ship.glb")) {
                if (slot.starts_with("map-")) { ++maps; continue; }
                ++blob_slots;
                const std::size_t colon = slot.find(':');
                const std::string role_name = slot.substr(0, colon), image = slot.substr(colon + 1);
                const as::ModelTextureRole role = role_name == "normal" ? as::ModelTextureRole::Normal : role_name == "mr" ? as::ModelTextureRole::MetallicRoughness
                                                : role_name == "occlusion" ? as::ModelTextureRole::Occlusion : as::ModelTextureRole::Color;
                const std::string reference = as::model_texture_reference("models/ship.glb", role, image);
                as::Image decoded, source;
                std::string lerr, serr;
                const bool loaded = as::load_model_texture(*built.db, reference, decoded, lerr) && decoded.format == as::PixelFormat::RGBA8;
                const bool sourced = as::load_model_texture(*p.db, reference, source, serr);
                if (sourced && source.format != as::PixelFormat::RGBA8) { as::Image c; as::convert(source, as::PixelFormat::RGBA8, c); source = std::move(c); }
                int worst = 0;
                double sum = 0;
                const bool same_size = loaded && sourced && decoded.width == source.width && decoded.height == source.height;
                if (same_size) {
                    for (std::size_t i = 0; i < decoded.pixels.size(); ++i) {
                        if (i % 4 == 3) continue;
                        int want = source.pixels[i];
                        // a normal's Z is the one rebuilt from its X and Y, whatever the source held there
                        if (role == as::ModelTextureRole::Normal && i % 4 == 2) {
                            const float x = source.pixels[i - 2] / 127.5f - 1.0f, y = source.pixels[i - 1] / 127.5f - 1.0f;
                            want = static_cast<int>(std::round(std::sqrt(std::max(0.0f, 1.0f - x * x - y * y)) * 127.5f + 127.5f));
                        }
                        const int d = std::abs(static_cast<int>(decoded.pixels[i]) - want);
                        worst = std::max(worst, d);
                        sum += d;
                    }
                }
                const double mean = same_size ? sum / (static_cast<double>(decoded.pixels.size()) * 3 / 4) : 999;
                std::printf("    %s: built %s, source %s, %ux%u, largest channel error %d, mean %.2f\n", slot.c_str(), loaded ? "decoded" : lerr.c_str(), sourced ? "loaded" : serr.c_str(),
                            decoded.width, decoded.height, worst, mean);
                if (same_size && worst <= (role == as::ModelTextureRole::Normal ? kNormalMaxError : kBlockMaxError) && mean <= kBlockMeanError) ++matched;
            }
        }
        std::printf("    built table of models/ship.glb: %zu blob slots, %zu PNG maps, %zu decoded within the block error\n", blob_slots, maps, matched);
        JAGE_CHECK(blob_slots == 5 && maps == 0 && matched == blob_slots);
        // a texture of the model the build has no blob of: false, and one Warning naming it (a defect of the build)
        {
            CapturedDiagnostics missing;
            as::Image none;
            std::string merr;
            const std::string absent = as::model_texture_reference("models/ship.glb", as::ModelTextureRole::Color, "embedded:9");
            JAGE_CHECK(!as::load_model_texture(*built.db, absent, none, merr) && merr.find("is not in the build") != std::string::npos);
            JAGE_CHECK(!as::load_model_texture(*built.db, absent, none, merr));
            // asked again (a second bind, the bake's decode pass): still one Warning; the database opened again warns again
            JAGE_CHECK(missing.count(jage::core::Severity::Warning, absent) == 1);
            as::Database reopened(built.mount_root);
            JAGE_CHECK(reopened.open() && !as::load_model_texture(reopened, absent, none, merr) && missing.count(jage::core::Severity::Warning, absent) == 2);
        }
        // the model impostor is pre-baked as JAGEIMT2 for each distinct desktop tier grid (low 512x512, medium/high 1536x1536);
        // a built game that misses the packed entry draws the mesh and bakes nothing
        std::vector<rn::ProjectImpostor> built_impostors, built_low_impostors, source_impostors;
        std::string ierr, lerr, serr2;
        const std::uint64_t decoded_before_built = as::images_decoded();
        JAGE_CHECK(rn::derive_project_impostors(built.project, *built.db, built.doc, rn::RenderSettings{}, "desktop", built_impostors, ierr) && built_impostors.size() == 1);
        JAGE_CHECK(built_impostors.size() == 1 && built_impostors[0].packed_hit && !built_impostors[0].baked && !built_impostors[0].encoded);
        rn::RenderSettings low_rs;
        std::vector<std::string> lissues;
        rn::render_settings_from_json(rn::quality_preset("low"), low_rs, lissues);
        JAGE_CHECK(rn::derive_project_impostors(built.project, *built.db, built.doc, low_rs, "desktop", built_low_impostors, lerr) && built_low_impostors.size() == 1);
        JAGE_CHECK(built_low_impostors.size() == 1 && built_low_impostors[0].packed_hit && !built_low_impostors[0].baked && !built_low_impostors[0].encoded &&
                   built_low_impostors[0].blob.atlas_size == 512);
        JAGE_CHECK(as::images_decoded() == decoded_before_built);
        JAGE_CHECK(built.br.impostors.size() == 2 && built.br.impostor_bytes > 0);
        // verify only JAGEIMT2 was packed (no raw JAGEIMP2 in the mounted build's cache/derived)
        const std::string raw_rel = "cache/derived/" + built_impostors[0].derivation.hex().substr(0, 2) + "/" + built_impostors[0].derivation.hex();
        const std::string packed_rel = "cache/derived/" + built_impostors[0].packed_derivation.hex().substr(0, 2) + "/" + built_impostors[0].packed_derivation.hex();
        const auto built_files = built.files();
        JAGE_CHECK(built_files.contains(packed_rel) && !built_files.contains(raw_rel));
        JAGE_CHECK(built_files.at(packed_rel) == as::serialize_packed_impostor(as::PackedImpostor{as::impostor_header(built_impostors[0].blob), built_impostors[0].textures}));
        // the same game without the packed entry
        {
            const jage::test::TempDir fb_tmp("derived-textures-jage1604-fallback", false);
            const std::string& fb_root = fb_tmp.path();
            auto tree = std::make_shared<MemoryMount>();
            tree->files = built_files;
            const std::vector<std::uint8_t> packed_bytes = tree->files.at(packed_rel);
            tree->files.erase(packed_rel);
            jage::platform::mount(fb_root, tree);
            struct Unmount { std::string r; ~Unmount() { jage::platform::unmount(r); } } um{fb_root};
            jage::scene::Project fb_proj;
            as::Database fb_db(fb_root);
            jage::scene::Document fb_doc;
            std::vector<jage::scene::Issue> fb_issues;
            std::string fb_err;
            JAGE_CHECK(fb_proj.open(fb_root, fb_err) && fb_db.open() && fb_db.derivations().read_only() && fb_doc.load(jage::platform::join(fb_root, "scenes/main"), fb_issues));
            std::vector<rn::ProjectImpostor> fb_impostors;
            const std::uint64_t bakes = rn::impostor_bake_count();
            JAGE_CHECK(rn::derive_project_impostors(fb_proj, fb_db, fb_doc, rn::RenderSettings{}, "desktop", fb_impostors, fb_err));
            JAGE_CHECK(fb_impostors.empty() && fb_err.empty() && rn::impostor_bake_count() == bakes);
            // read-only mount with an unsupported packed form ("JAGEIMT5" or "JAGEIMT2") fails with a named error instead of silently re-baking
            for (const char ver : {'2', '5'}) {
                std::vector<std::uint8_t> bad_bytes = packed_bytes;
                bad_bytes[7] = static_cast<std::uint8_t>(ver);
                tree->files[packed_rel] = std::move(bad_bytes);
                std::vector<rn::ProjectImpostor> bad_impostors;
                std::string bad_err;
                const std::string tag = std::string("JAGEIMT") + ver;
                JAGE_CHECK(!rn::derive_project_impostors(fb_proj, fb_db, fb_doc, rn::RenderSettings{}, "desktop", bad_impostors, bad_err));
                JAGE_CHECK(bad_err.find(tag) != std::string::npos && bad_err.find("JAGEIMT4") != std::string::npos);
            }
        }
        JAGE_CHECK(rn::derive_project_impostors(p.project, *p.db, p.doc, rn::RenderSettings{}, "desktop", source_impostors, serr2, rn::ImpostorDerivation{.need_raw_atlases = true}) && source_impostors.size() == 1);
        if (built_impostors.size() == 1 && source_impostors.size() == 1) {
            as::Image ba, bn, bs;
            std::string derr;
            const auto decode_top = [&](const as::TextureBlob& tb, as::Image& out) {
                return !tb.mips.empty() && as::decode_texture(tb.format, tb.mips[0].width, tb.mips[0].height, tb.mips[0].bytes, out, derr);
            };
            JAGE_CHECK(decode_top(built_impostors[0].textures.albedo, ba) && decode_top(built_impostors[0].textures.normal, bn) && decode_top(built_impostors[0].textures.surface, bs));
            const as::ImpostorBlob& s = source_impostors[0].blob;
            auto compare = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y, int& worst, double& mean) {
                worst = 0;
                double sum = 0;
                for (std::size_t i = 0; i < std::min(x.size(), y.size()); ++i) { const int d = std::abs(int(x[i]) - int(y[i])); worst = std::max(worst, d); sum += d; }
                mean = x.empty() ? 0 : sum / static_cast<double>(x.size());
                return x.size() == y.size();
            };
            int aw = 0, nw = 0, sw = 0;
            double am = 0, nm = 0, sm = 0;
            const bool sizes = compare(ba.pixels, s.albedo, aw, am) && compare(bn.pixels, s.normal, nw, nm) && compare(bs.pixels, s.surface, sw, sm);
            std::printf("    impostor from packed blobs against from sources: albedo largest %d mean %.2f, normal largest %d mean %.2f, surface largest %d mean %.2f\n", aw, am, nw, nm, sw, sm);
            JAGE_CHECK(sizes && !ba.pixels.empty());
        } else {
            std::printf("    impostor bake: built '%s', source '%s'\n", ierr.c_str(), serr2.c_str());
        }
        const auto bm = built.db->find_path("models/ship.glb");
        std::string merr;
        const auto stripped_model = bm != nullptr ? as::read_model_cached(*bm, merr) : nullptr;
        bool any_embedded_bytes = false;
        if (stripped_model) for (const auto& eb : stripped_model->embedded_images) if (!eb.empty()) any_embedded_bytes = true;
        JAGE_CHECK(stripped_model != nullptr && !any_embedded_bytes);
    }
    // a mobile client packs the model's maps as ASTC blobs in its first table: the impostor over the model material is pre-baked from them
    Built mobile(p, "derived-textures-jage1567-mobile", "mobile", "mobile");
    JAGE_CHECK(mobile.ok);
    if (mobile.ok) {
        const as::TextureTableView mv = as::project_texture_table(mobile.db->root(), *mobile.db->manifest_snapshot());
        JAGE_CHECK(mv.state == as::TextureTableState::Ready && mv.table->profile == "mobile-astc" && mv.table->model_textures.contains("models/ship.glb"));
        std::vector<rn::ProjectImpostor> mobile_impostors;
        std::string merr;
        rn::RenderSettings mrs;
        std::vector<std::string> missues;
        rn::render_settings_from_json(rn::project_renderer_json(mobile.project.settings(), nullptr, "mobile", "mobile"), mrs, missues);
        JAGE_CHECK(rn::derive_project_impostors(mobile.project, *mobile.db, mobile.doc, mrs, "mobile-astc", mobile_impostors, merr) && mobile_impostors.size() == 1 &&
                   mobile_impostors[0].packed_hit && !mobile_impostors[0].baked && !mobile_impostors[0].textures.albedo.mips.empty());
        if (!merr.empty()) std::printf("    mobile impostor: %s\n", merr.c_str());
        // the ETC2 pack's impostor is keyed on the stripped model the client loads, as the ASTC pack's is
        as::set_active_texture_table("cache/textures/derived-etc2.json");
        const as::TextureTableView ev = as::project_texture_table(mobile.db->root(), *mobile.db->manifest_snapshot());
        JAGE_CHECK(ev.state == as::TextureTableState::Ready && ev.table->profile == "mobile-etc2" && ev.table->model_textures.contains("models/ship.glb"));
        std::vector<rn::ProjectImpostor> etc2_impostors;
        std::string eerr;
        JAGE_CHECK(rn::derive_project_impostors(mobile.project, *mobile.db, mobile.doc, mrs, "mobile-etc2", etc2_impostors, eerr) && etc2_impostors.size() == 1 &&
                   etc2_impostors[0].packed_hit && !etc2_impostors[0].baked);
        if (!eerr.empty()) std::printf("    mobile etc2 impostor: %s\n", eerr.c_str());
        as::set_active_texture_table("");
    }
    jage::jobs::stop();
}

// every format a block profile plans has a CPU decoder, so a built game's CPU readers (the impostor bake, the scene bind after a missing
// blob) read every blob; a new block format comes with its decoder
JAGE_TEST(derivedtextures, every_planned_format_decodes) {
    std::size_t rows = 0;
    for (const as::TextureFormatRule& r : as::texture_format_table()) {
        if (!rn::profile_has_block_format(r.profile)) continue;
        ++rows;
        for (const jage::rhi::Format f : {r.format, r.low_opaque, r.uncompressed}) {
            if (!as::texture_format_decodable(f)) std::printf("    %.*s row %d: %.*s has no CPU decoder\n", static_cast<int>(r.profile.size()), r.profile.data(), static_cast<int>(r.role),
                                                       static_cast<int>(jage::rhi::format_name(f).size()), jage::rhi::format_name(f).data());
            JAGE_CHECK(as::texture_format_decodable(f));
        }
    }
    // a linear colour row reads BC7Unorm, a float source BC6H, 16-bit data a UNORM16 format or RGBA16F
    for (const jage::rhi::Format f : {jage::rhi::Format::BC7Unorm, jage::rhi::Format::BC6HFloat, jage::rhi::Format::R16Unorm, jage::rhi::Format::RG16Unorm,
                                      jage::rhi::Format::RGBA16Unorm, jage::rhi::Format::RGBA16Float})
        JAGE_CHECK(as::texture_format_decodable(f));
    JAGE_CHECK(rows > 0);
}

// Built client pre-bakes standalone-material impostors whose texture source is stripped (by_path) and standalone prefab impostors,
// packs only JAGEIMT2 deterministically, and a built game without the packed entry keeps the mesh, warns once and bakes nothing.
JAGE_TEST(derivedtextures, stripped_standalone_and_prefab_impostors_pack_jagemt2_and_never_bake_on_a_miss) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-jage1604-standalone");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    // add a model mesh + a Lit material referencing the stripped standalone texture textures/base.png
    const std::string models_dir = jage::platform::join(p.folder, "assets/models");
    JAGE_CHECK(jage::platform::create_directories(models_dir));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(jage::platform::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && jage::platform::write_file(jage::platform::join(models_dir, f), bytes));
    }
    rn::MaterialAsset standalone_mat;
    standalone_mat.name = "stripped_impostor_mat";
    standalone_mat.shader = "Lit";
    standalone_mat.textures["_BaseMap"] = "textures/base.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/stripped_imp.material.json"), jage::core::json::write(standalone_mat.to_json()) + "\n"));
    p.db->scan();
    JAGE_CHECK(p.db->save());
    std::string mesh_id, mat_id;
    for (const as::AssetRecord& r : p.db->records()) {
        for (const as::SubAsset& s : r.subassets) if (s.name == "mesh:Cube") mesh_id = s.id.str();
        if (r.path == "materials/stripped_imp.material.json") mat_id = r.id.str();
    }
    JAGE_CHECK(!mesh_id.empty() && !mat_id.empty());
    // standalone prefab holding the impostor over the stripped standalone texture
    jage::scene::Document prefab_doc;
    jage::scene::Entity& pe = prefab_doc.create("StrippedProp", {});
    jage::core::json::Value mr, imp;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\" }", mr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    pe.components["MeshRenderer"] = mr;
    pe.components["Impostor"] = imp;
    std::vector<jage::scene::Issue> pissues;
    JAGE_CHECK(prefab_doc.save(jage::platform::join(p.folder, "prefabs/prop"), pissues));
    std::string perr_str;
    (void)p.project.add_document("prop", "prefab");
    JAGE_CHECK(p.project.save(perr_str));

    Built first(p, "derived-textures-jage1604-sa-1");
    Built second(p, "derived-textures-jage1604-sa-2");
    JAGE_CHECK(first.ok && second.ok);
    if (first.ok && second.ok) {
        const as::TextureTableView tv = as::project_texture_table(first.db->root(), *first.db->manifest_snapshot());
        JAGE_CHECK(tv.state == as::TextureTableState::Ready && tv.table->textures.contains("textures/base.png") && !tv.table->textures.at("textures/base.png").source &&
                   tv.table->textures.at("textures/base.png").has_by_path);
        JAGE_CHECK(first.br.impostors.size() == 1 && first.br.impostor_bytes > 0);
        jage::scene::Document built_prefab;
        std::vector<jage::scene::Issue> bissues;
        JAGE_CHECK(built_prefab.load(jage::platform::join(first.mount_root, "prefabs/prop"), bissues));
        std::vector<rn::ProjectImpostor> hit;
        std::string derr;
        JAGE_CHECK(rn::derive_project_impostors(first.project, *first.db, built_prefab, rn::RenderSettings{}, "desktop", hit, derr) && hit.size() == 1);
        if (hit.size() == 1) {
            JAGE_CHECK(hit[0].packed_hit && !hit[0].baked && !hit[0].encoded);
            const std::string packed_rel = "cache/derived/" + hit[0].packed_derivation.hex().substr(0, 2) + "/" + hit[0].packed_derivation.hex();
            const auto f1 = first.files(), f2 = second.files();
            JAGE_CHECK(f1.contains(packed_rel) && f2.contains(packed_rel) && f1.at(packed_rel) == f2.at(packed_rel));
            // the same game without the packed entry, asked twice by two entities
            const jage::test::TempDir fb_tmp("derived-textures-jage1604-sa-fb", false);
            const std::string& fb_root = fb_tmp.path();
            auto tree = std::make_shared<MemoryMount>();
            tree->files = f1;
            JAGE_CHECK(f1.at(packed_rel) == as::serialize_packed_impostor(as::PackedImpostor{as::impostor_header(hit[0].blob), hit[0].textures}));
            tree->files.erase(packed_rel);
            jage::platform::mount(fb_root, tree);
            struct Unmount { std::string r; ~Unmount() { jage::platform::unmount(r); } } um{fb_root};
            jage::scene::Project fb_proj;
            as::Database fb_db(fb_root);
            jage::scene::Document fb_doc;
            std::vector<jage::scene::Issue> fb_issues;
            std::string fb_err;
            JAGE_CHECK(fb_proj.open(fb_root, fb_err) && fb_db.open() && fb_db.derivations().read_only() && fb_doc.load(jage::platform::join(fb_root, "prefabs/prop"), fb_issues));
            std::vector<rn::ProjectImpostor> fb_imp;
            const auto prop_ids = fb_doc.all();
            JAGE_CHECK(prop_ids.size() == 1);
            if (prop_ids.empty()) return;
            const auto components = fb_doc.find(prop_ids.front())->components;
            fb_doc.create("SecondProp", {}).components = components;
            CapturedDiagnostics missing_atlas;
            const auto bakes_before_miss = rn::impostor_bake_count();
            JAGE_CHECK(rn::derive_project_impostors(fb_proj, fb_db, fb_doc, rn::RenderSettings{}, "desktop", fb_imp, fb_err));
            JAGE_CHECK(rn::derive_project_impostors(fb_proj, fb_db, fb_doc, rn::RenderSettings{}, "desktop", fb_imp, fb_err));
            JAGE_CHECK(missing_atlas.count(jage::core::Severity::Warning, "missing packed impostor") == 1);
            JAGE_CHECK(fb_imp.empty() && fb_err.empty() && rn::impostor_bake_count() == bakes_before_miss);
        }
    }
    jage::jobs::stop();
}

// TerrainLit arrays derive byte-for-byte equal to TextureStore::add_array on desktop and mobile with 0 mips built, and refuse missing blobs.
JAGE_TEST(derivedtextures, terrain_lit_arrays_match_add_array_byte_for_byte_with_zero_mips_built) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-terrain-lit-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived terrain lit rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto pattern16 = [](std::uint32_t size, std::uint16_t seed) {
        as::Image img;
        img.width = img.height = size;
        img.format = as::PixelFormat::RGBA16;
        img.channels = 4;
        img.pixels.resize(static_cast<std::size_t>(size) * size * 8);
        auto* dst = reinterpret_cast<std::uint16_t*>(img.pixels.data());
        for (std::uint32_t y = 0; y < size; ++y) {
            for (std::uint32_t x = 0; x < size; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * size + x) * 4;
                dst[i + 0] = static_cast<std::uint16_t>((x * 900u + seed) & 65535u);
                dst[i + 1] = static_cast<std::uint16_t>((y * 700u + seed) & 65535u);
                dst[i + 2] = 32768u;
                dst[i + 3] = 65535u;
            }
        }
        return img;
    };
    Project p("derived-terrain-lit");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets_dir = jage::platform::join(p.folder, "assets");
    // 4 layers: splat1 is 16x16 vs 32x32 (resampled to slice 0), mask1 is 16-bit (promotes mask array to RGBA16Unorm), plus control and holes.
    const as::Image splat0 = pattern(32, 11), splat1 = pattern(16, 23), splat2 = pattern(32, 37), splat3 = pattern(32, 51);
    const as::Image norm0 = pattern(32, 61), norm1 = pattern(32, 71);
    const as::Image mask0 = pattern(32, 81), mask1 = pattern16(32, 91);
    const as::Image ctrl0 = pattern(16, 101), holes0 = pattern(16, 111);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat0.png"), as::encode_png(splat0)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat1.png"), as::encode_png(splat1)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat2.png"), as::encode_png(splat2)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat3.png"), as::encode_png(splat3)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/norm0.png"), as::encode_png(norm0)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/norm1.png"), as::encode_png(norm1)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/mask0.png"), as::encode_png(mask0)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/mask1.png"), as::encode_png(mask1)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/ctrl0.png"), as::encode_png(ctrl0)));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/holes0.png"), as::encode_png(holes0)));
    rn::MaterialAsset tmat;
    tmat.shader = "TerrainLit";
    tmat.terrain.layers.resize(4);
    tmat.textures["_Splat0"] = "textures/splat0.png";
    tmat.textures["_Splat1"] = "textures/splat1.png";
    tmat.textures["_Splat2"] = "textures/splat2.png";
    tmat.textures["_Splat3"] = "textures/splat3.png";
    tmat.textures["_Normal0"] = "textures/norm0.png";
    tmat.textures["_Normal1"] = "textures/norm1.png";
    tmat.textures["_Mask0"] = "textures/mask0.png";
    tmat.textures["_Mask1"] = "textures/mask1.png";
    tmat.textures["_Control"] = "textures/ctrl0.png";
    tmat.textures["_TerrainHolesTexture"] = "textures/holes0.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets_dir, "materials/ground.material.json"), jage::core::json::write(tmat.to_json())));
    JAGE_CHECK(p.reopen());
    set_settings(p, "textures/mask1.png", R"({"compression": "none"})");
    JAGE_CHECK(p.reopen());
    const auto grec = p.db->find_path("materials/ground.material.json");
    JAGE_CHECK(grec != nullptr);
    if (grec == nullptr) { jage::jobs::stop(); return; }
    {
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(grec->id.str()));
        p.doc.create("ground", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    }
    // Check byte-for-byte parity of derived TerrainLit slices against direct TextureStore::build_array_slice_blob.
    for (const auto& [family, profile, tag] : {std::tuple{"desktop", "desktop", "derived-terrain-lit-desk"}, std::tuple{"mobile", "mobile", "derived-terrain-lit-mob"}}) {
        Built built(p, tag, family, profile);
        JAGE_CHECK(built.ok);
        if (!built.ok) continue;
        JAGE_CHECK(built.br.terrain_textures_derived + built.br.terrain_textures_cached >= 11);
        // Exclusive TerrainLit source PNGs are stripped on both desktop and mobile.
        JAGE_CHECK(!jage::platform::exists(jage::platform::join(built.mount_root, "assets/textures/splat0.png")));
        JAGE_CHECK(!jage::platform::exists(jage::platform::join(built.mount_root, "assets/textures/mask1.png")));
        JAGE_CHECK(!jage::platform::exists(jage::platform::join(built.mount_root, "assets/textures/ctrl0.png")));
        const as::TextureTableView tv = as::project_texture_table(built.db->root(), *built.db->manifest_snapshot());
        JAGE_CHECK(tv.state == as::TextureTableState::Ready && tv.table != nullptr);
        if (tv.table == nullptr) continue;
        const auto mit = tv.table->terrain_arrays.find("materials/ground.material.json");
        JAGE_CHECK(mit != tv.table->terrain_arrays.end());
        if (mit == tv.table->terrain_arrays.end()) continue;
        JAGE_CHECK(mit->second.contains("splat") && mit->second.contains("normal") && mit->second.contains("mask") && mit->second.contains("control"));
        JAGE_CHECK(mit->second.at("splat").format == jage::rhi::Format::RGBA8Srgb && mit->second.at("splat").width == 32 && mit->second.at("splat").keys.size() == 4);
        JAGE_CHECK(mit->second.at("normal").format == jage::rhi::Format::RGBA8Unorm && mit->second.at("normal").keys.size() == 4);
        JAGE_CHECK(mit->second.at("mask").format == jage::rhi::Format::RGBA16Unorm && mit->second.at("mask").keys.size() == 4);
        JAGE_CHECK(mit->second.at("control").format == jage::rhi::Format::RGBA8Unorm && mit->second.at("control").keys.size() == 1);
        // Compare derived splat slice 1 (resampled 16->32) and mask slice 1 (16-bit) byte for byte against reference builder.
        auto check_blob_eq = [&](const jage::core::Sha256& key, const as::TextureBlob& ref) {
            std::vector<std::uint8_t> raw;
            as::TextureBlob got;
            JAGE_CHECK(built.db->derivations().read(key, raw) && as::deserialize_texture(raw, got));
            JAGE_CHECK(got.format == ref.format && got.width == ref.width && got.height == ref.height && got.mips.size() == ref.mips.size());
            for (std::size_t m = 0; m < std::min(got.mips.size(), ref.mips.size()); ++m) {
                JAGE_CHECK(got.mips[m].bytes.size() == ref.mips[m].bytes.size() &&
                           std::memcmp(got.mips[m].bytes.data(), ref.mips[m].bytes.data(), ref.mips[m].bytes.size()) == 0);
            }
        };
        as::Image s1_ref = splat1; s1_ref.srgb = true;
        check_blob_eq(mit->second.at("splat").keys[1], rn::TextureStore::build_array_slice_blob(s1_ref, 32, 32, jage::rhi::Format::RGBA8Srgb, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::Derivation));
        as::Image m1_ref = mask1; m1_ref.srgb = false;
        check_blob_eq(mit->second.at("mask").keys[1], rn::TextureStore::build_array_slice_blob(m1_ref, 32, 32, jage::rhi::Format::RGBA16Unorm, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::Derivation));
        as::Image c0_ref = ctrl0; c0_ref.srgb = false;
        check_blob_eq(mit->second.at("control").keys[0], rn::TextureStore::build_array_slice_blob(c0_ref, 16, 16, jage::rhi::Format::RGBA8Unorm, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::Derivation));
        // Bind mounted built client: 0 engine mips built on desktop (mobile also 0 for TerrainLit; base.png Lit stays decoded on mobile).
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        CapturedDiagnostics diag;
        const as::MipBuildStats before = as::mip_build_stats();
        const bool bound = rn::bind_project_assets(renderer, built.project, *built.db, built.doc, error);
        const as::MipBuildStats delta = as::mip_build_stats() - before;
        const std::uint64_t terrain_mips_only = std::string_view(profile) == "desktop" ? delta.engine_total() : 0u;
        std::printf("    terrain_lit [%s]: bound=%d mips_built=%llu errors=%zu\n", profile, bound ? 1 : 0, static_cast<unsigned long long>(delta.engine_total()), diag.count(jage::core::Severity::Error, ""));
        JAGE_CHECK(bound && diag.count(jage::core::Severity::Error, "") == 0 && terrain_mips_only == 0);
        if (std::string_view(profile) == "mobile") {
            // Bind a TerrainLit-only document on mobile: must build 0 mips.
            jage::scene::Document tonly;
            jage::core::json::Object mr;
            mr.emplace_back("material", jage::core::json::Value(grec->id.str()));
            tonly.create("ground_only", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
            rn::Renderer r2(*dev);
            JAGE_CHECK(r2.init(error));
            const as::MipBuildStats b2 = as::mip_build_stats();
            JAGE_CHECK(rn::bind_project_assets(r2, built.project, *built.db, tonly, error));
            JAGE_CHECK((as::mip_build_stats() - b2).engine_total() == 0);
        }
        if (std::string_view(profile) == "desktop") {
            // Check the TerrainLit array formats RG16Unorm and RGBA16Float byte-for-byte against build_array_slice_blob; holes ship in the table.
            Project php("derived-terrain-lit-hp6");
            JAGE_CHECK(php.ok);
            if (php.ok) {
                const std::string hp_assets = jage::platform::join(php.folder, "assets");
                const as::Image n16 = normals16(32);
                const as::Image h16 = heights16(16);
                as::Image f32;
                f32.width = f32.height = 16;
                f32.format = as::PixelFormat::RGBA32F;
                f32.channels = 4;
                f32.pixels.resize(static_cast<std::size_t>(16) * 16 * 16);
                auto* fp = reinterpret_cast<float*>(f32.pixels.data());
                for (std::uint32_t y = 0; y < 16; ++y) {
                    for (std::uint32_t x = 0; x < 16; ++x) {
                        const std::size_t idx = (static_cast<std::size_t>(y) * 16 + x) * 4;
                        fp[idx + 0] = static_cast<float>(x) / 15.0f;
                        fp[idx + 1] = static_cast<float>(y) / 15.0f;
                        fp[idx + 2] = 0.5f;
                        fp[idx + 3] = 1.0f;
                    }
                }
                JAGE_CHECK(jage::platform::write_file(jage::platform::join(hp_assets, "textures/sp0.png"), as::encode_png(pattern(32, 7))));
                JAGE_CHECK(jage::platform::write_file(jage::platform::join(hp_assets, "textures/n16.png"), as::encode_png(n16)));
                JAGE_CHECK(jage::platform::write_file(jage::platform::join(hp_assets, "textures/h16.png"), as::encode_png(h16)));
                JAGE_CHECK(jage::platform::write_file(jage::platform::join(hp_assets, "textures/c8.png"), as::encode_png(pattern(16, 13))));
                JAGE_CHECK(jage::platform::write_file(jage::platform::join(hp_assets, "textures/mf32.exr"), as::encode_exr(f32)));
                rn::MaterialAsset hpmat;
                hpmat.shader = "TerrainLit";
                hpmat.terrain.layers.resize(1);
                hpmat.textures["_Splat0"] = "textures/sp0.png";
                hpmat.textures["_Normal0"] = "textures/n16.png";
                hpmat.textures["_Mask0"] = "textures/mf32.exr";
                hpmat.textures["_Control"] = "textures/c8.png";
                hpmat.textures["_TerrainHolesTexture"] = "textures/h16.png";
                JAGE_CHECK(jage::platform::write_text(jage::platform::join(hp_assets, "materials/hp.material.json"), jage::core::json::write(hpmat.to_json())));
                JAGE_CHECK(php.reopen());
                set_settings(php, "textures/n16.png", R"({"role": "normal", "compression": "none"})");
                set_settings(php, "textures/h16.png", R"({"role": "height", "compression": "none"})");
                set_settings(php, "textures/mf32.exr", R"({"compression": "none"})");
                JAGE_CHECK(php.reopen());
                const auto hprec = php.db->find_path("materials/hp.material.json");
                JAGE_CHECK(hprec != nullptr);
                if (hprec != nullptr) {
                    jage::core::json::Object mr;
                    mr.emplace_back("material", jage::core::json::Value(hprec->id.str()));
                    php.doc.create("hp_ground", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
                    Built hpb(php, "derived-terrain-lit-hp6-built", "mobile", "mobile");
                    JAGE_CHECK(hpb.ok);
                    if (hpb.ok) {
                        const as::TextureTableView htv = as::project_texture_table(hpb.db->root(), *hpb.db->manifest_snapshot());
                        JAGE_CHECK(htv.state == as::TextureTableState::Ready && htv.table != nullptr);
                        if (htv.table != nullptr) {
                            const auto hmit = htv.table->terrain_arrays.find("materials/hp.material.json");
                            JAGE_CHECK(hmit != htv.table->terrain_arrays.end());
                            if (hmit != htv.table->terrain_arrays.end()) {
                                JAGE_CHECK(hmit->second.at("normal").format == jage::rhi::Format::RG16Unorm);
                                // a block profile packs the holes texture as a texture of the table, not as an array
                                JAGE_CHECK(!hmit->second.contains("holes") && htv.table->textures.contains("textures/h16.png"));
                                JAGE_CHECK(hmit->second.at("mask").format == jage::rhi::Format::RGBA16Float);
                                auto check_hp_eq = [&](const jage::core::Sha256& key, const as::TextureBlob& ref) {
                                    std::vector<std::uint8_t> raw;
                                    as::TextureBlob got;
                                    JAGE_CHECK(hpb.db->derivations().read(key, raw) && as::deserialize_texture(raw, got));
                                    JAGE_CHECK(got.format == ref.format && got.width == ref.width && got.height == ref.height && got.mips.size() == ref.mips.size());
                                    for (std::size_t m = 0; m < std::min(got.mips.size(), ref.mips.size()); ++m) {
                                        JAGE_CHECK(got.mips[m].bytes.size() == ref.mips[m].bytes.size() &&
                                                   std::memcmp(got.mips[m].bytes.data(), ref.mips[m].bytes.data(), ref.mips[m].bytes.size()) == 0);
                                    }
                                };
                                as::Image n_ref, f_ref;
                                std::string derr;
                                JAGE_CHECK(as::decode_image(as::encode_png(n16), n_ref, derr));
                                JAGE_CHECK(as::decode_image(as::encode_exr(f32), f_ref, derr));
                                n_ref.srgb = false; f_ref.srgb = false;
                                check_hp_eq(hmit->second.at("normal").keys[0], rn::TextureStore::build_array_slice_blob(n_ref, 32, 32, jage::rhi::Format::RG16Unorm, as::MipSettings{}, as::TextureRole::Normal, as::MipBuildCause::Derivation));
                                check_hp_eq(hmit->second.at("mask").keys[0], rn::TextureStore::build_array_slice_blob(f_ref, 16, 16, jage::rhi::Format::RGBA16Float, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::Derivation));
                            }
                        }
                    }
                }
            }

            // Pack errors in TerrainLit bind (missing slice, and mixed NotPlanned + PackMissing) emit 1 Error, bind URP fallbacks and fill layers.
            auto verify_fallback_record = [&](rn::Renderer& r, const std::string& mat_key, const char* label) {
                const std::uint32_t mi = r.materials().find(mat_key);
                const rn::GpuMaterial* rec = r.materials().record(mi);
                JAGE_CHECK(mi != 0xFFFFFFFFu && rec != nullptr);
                if (rec == nullptr) return;
                const auto tlayers = r.materials().terrain_layers();
                std::printf("    terrain pack-error [%s]: splat=%u normal=%u mask=%u flags=0x%x control=%u ctrl_sz=%u layers=%u/%zu\n",
                            label, rec->splat_array, rec->normal_array, rec->mask_array, rec->flags, rec->control_array, rec->control_size, rec->terrain_layer_count, tlayers.size());
                JAGE_CHECK(rec->splat_array != 0 && rec->normal_array != 0 && rec->mask_array == 0 && (rec->flags & rn::kMaskMap) == 0 && rec->control_array != 0 && rec->control_size == 4);
                JAGE_CHECK(rec->terrain_layer_count == 4 && tlayers.size() >= rec->terrain_layer_first + 4);
                if (tlayers.size() >= rec->terrain_layer_first + 4) {
                    for (std::uint32_t i = 0; i < 4; ++i) JAGE_CHECK(tlayers[rec->terrain_layer_first + i].has_mask == 0.0f);
                }
            };
            std::vector<std::uint8_t> raw_png;
            JAGE_CHECK(jage::platform::read_file(jage::platform::join(assets_dir, "textures/splat0.png"), raw_png));
            const std::string bad_splat = "cache/derived/" + mit->second.at("splat").keys[0].hex().substr(0, 2) + "/" + mit->second.at("splat").keys[0].hex();
            const std::string bad_ctrl = "cache/derived/" + mit->second.at("control").keys[0].hex().substr(0, 2) + "/" + mit->second.at("control").keys[0].hex();
            // Case 1: missing splat slice on sync bind.
            {
                auto tree = std::make_shared<MemoryMount>();
                tree->files = built.files();
                tree->files.erase(bad_splat);
                tree->files["assets/textures/splat0.png"] = raw_png;
                const jage::test::TempDir mroot_tmp_15("derived-terrain-lit-corrupt-mount", false);
                const std::string& mroot = mroot_tmp_15.path();
                jage::platform::mount(mroot, tree);
                jage::scene::Project mp;
                as::Database mdb(mroot);
                jage::scene::Document mdoc;
                std::vector<jage::scene::Issue> issues;
                JAGE_CHECK(mp.open(mroot, error) && mdb.open() && mdoc.load(jage::platform::join(mroot, "scenes/main"), issues));
                rn::Renderer rbad(*dev);
                JAGE_CHECK(rbad.init(error));
                CapturedDiagnostics bdiag;
                std::string berr;
                const bool bok = rn::bind_project_assets(rbad, mp, mdb, mdoc, berr);
                const std::uint32_t sreads = tree->reads_of("assets/textures/splat0.png");
                jage::platform::unmount(mroot);
                JAGE_CHECK(!bok && bdiag.count(jage::core::Severity::Error, "ground.material.json") == 1 && sreads == 0);
                verify_fallback_record(rbad, grec->id.str(), "sync-missing-splat");
            }
            // Case 2: mixed NotPlanned (splat omitted from terrain_arrays) + PackMissing (control blob deleted) on sync bind.
            {
                auto tree = std::make_shared<MemoryMount>();
                tree->files = built.files();
                tree->files.erase(bad_ctrl);
                tree->files["assets/textures/splat0.png"] = raw_png;
                const auto tit = tree->files.find(std::string(as::kTextureTablePath));
                JAGE_CHECK(tit != tree->files.end());
                if (tit != tree->files.end()) {
                    as::TextureTable modified;
                    std::string terr;
                    JAGE_CHECK(as::parse_texture_table(std::string_view(reinterpret_cast<const char*>(tit->second.data()), tit->second.size()), modified, terr));
                    modified.terrain_arrays["materials/ground.material.json"].erase("splat");
                    const std::string mjson = as::texture_table_json(modified);
                    tit->second.assign(mjson.begin(), mjson.end());
                }
                const jage::test::TempDir mroot_tmp_16("derived-terrain-lit-mixed-mount", false);
                const std::string& mroot = mroot_tmp_16.path();
                jage::platform::mount(mroot, tree);
                jage::scene::Project mp;
                as::Database mdb(mroot);
                jage::scene::Document mdoc;
                std::vector<jage::scene::Issue> issues;
                JAGE_CHECK(mp.open(mroot, error) && mdb.open() && mdoc.load(jage::platform::join(mroot, "scenes/main"), issues));
                rn::Renderer rmix(*dev);
                JAGE_CHECK(rmix.init(error));
                CapturedDiagnostics mdiag;
                std::string merr;
                const bool mok = rn::bind_project_assets(rmix, mp, mdb, mdoc, merr);
                const std::uint32_t sreads = tree->reads_of("assets/textures/splat0.png");
                // Case 3: streamed bind on the same mixed corrupt mount (splat omitted, control missing).
                rn::Renderer rstream(*dev);
                JAGE_CHECK(rstream.init(error));
                CapturedDiagnostics sdiag;
                {
                    rn::StreamedAssets sa(rstream, mp);
                    std::string serr;
                    JAGE_CHECK(sa.start(serr));
                    const std::uint64_t ids[1] = {grec->id.value};
                    sa.want(0, ids);
                    sa.finish(0);
                }
                const std::uint32_t stream_reads = tree->reads_of("assets/textures/splat0.png");
                jage::platform::unmount(mroot);
                JAGE_CHECK(!mok && mdiag.count(jage::core::Severity::Error, "ground.material.json") == 1 && sreads == 0);
                verify_fallback_record(rmix, grec->id.str(), "sync-mixed-notplanned-packmissing");
                JAGE_CHECK(sdiag.count(jage::core::Severity::Error, "ground.material.json") == 1 && stream_reads == 0);
                verify_fallback_record(rstream, grec->id.str(), "streamed-mixed-notplanned-packmissing");
            }
            // Case 4: streamed bind with missing splat slice (all kinds planned).
            {
                auto tree = std::make_shared<MemoryMount>();
                tree->files = built.files();
                tree->files.erase(bad_splat);
                tree->files["assets/textures/splat0.png"] = raw_png;
                const jage::test::TempDir mroot_tmp_17("derived-terrain-lit-stream-corrupt-mount", false);
                const std::string& mroot = mroot_tmp_17.path();
                jage::platform::mount(mroot, tree);
                jage::scene::Project mp;
                JAGE_CHECK(mp.open(mroot, error));
                rn::Renderer rstream(*dev);
                JAGE_CHECK(rstream.init(error));
                CapturedDiagnostics sdiag;
                {
                    rn::StreamedAssets sa(rstream, mp);
                    std::string serr;
                    JAGE_CHECK(sa.start(serr));
                    const std::uint64_t ids[1] = {grec->id.value};
                    sa.want(0, ids);
                    sa.finish(0);
                }
                const std::uint32_t sreads = tree->reads_of("assets/textures/splat0.png");
                jage::platform::unmount(mroot);
                JAGE_CHECK(sdiag.count(jage::core::Severity::Error, "ground.material.json") == 1 && sreads == 0);
                verify_fallback_record(rstream, grec->id.str(), "streamed-missing-splat");
            }
        }
    }
    jage::jobs::stop();
}

// A project run plans a cached JPEG model texture from the image's header: no image decodes, and the plan has the image's size
JAGE_TEST(derivedtextures, a_cached_jpeg_model_texture_plans_without_decoding_its_image) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-jpeg-model");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets_dir = jage::platform::join(p.folder, "assets");
    (void)jage::platform::create_directories(jage::platform::join(assets_dir, "models"));
    as::Model model;
    as::MeshPrimitive prim;
    prim.name = "hull";
    prim.positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    prim.normals.assign(4, as::Vec3{0, 0, 1});
    prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    prim.indices = {0, 1, 2, 0, 2, 3};
    prim.material = 0;
    prim.bounds_min = {-1, -1, 0}; prim.bounds_max = {1, 1, 0};
    as::generate_tangents(prim);
    model.meshes.push_back(as::MeshData{"hull", {prim}});
    model.nodes.push_back(as::NodeData{"hull", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    model.roots = {0};
    const std::uint32_t sizes[4][2] = {{1024, 1024}, {1024, 512}, {512, 1024}, {1024, 1024}};
    for (int i = 0; i < 4; ++i) {
        as::Image img;
        img.width = sizes[i][0];
        img.height = sizes[i][1];
        img.pixels.resize(static_cast<std::size_t>(img.width) * img.height * 4);
        for (std::size_t k = 0; k < img.pixels.size(); ++k) img.pixels[k] = static_cast<std::uint8_t>((k * 7 + static_cast<std::size_t>(i) * 31) ^ (k >> 11));
        model.images.push_back("embedded:" + std::to_string(i));
        model.embedded_images.push_back(as::encode_jpeg(img));
    }
    as::MaterialData md;
    md.name = "HullMat";
    md.base_color_texture.image = "embedded:0";
    md.emissive_texture.image = "embedded:1";
    md.normal_texture.image = "embedded:2";
    md.occlusion_texture.image = "embedded:3";
    model.materials.push_back(md);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "models/ship.glb"), as::save_glb(model)));
    JAGE_CHECK(p.reopen());
    const auto mrec = p.db->find_path("models/ship.glb");
    JAGE_CHECK(mrec != nullptr && mrec->imported);
    if (mrec == nullptr) { jage::jobs::stop(); return; }
    const std::vector<rn::DerivedTexturePlan> cold = rn::model_material_texture_plans(*p.db, *mrec, "desktop");
    JAGE_CHECK(cold.size() == 4);
    const jage::test::TempDir cache_dir("derived-textures-jpeg-model-cache", false);
    as::DerivationCache cache(cache_dir.path());
    const rn::PrederiveResult derived = rn::prederive_textures(cache, cold);
    JAGE_CHECK(derived.derived == 4 && derived.failed == 0);
    const std::uint64_t decoded = as::images_decoded();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    const std::vector<rn::DerivedTexturePlan> warm = rn::model_material_texture_plans(*p.db, *mrec, "desktop");
    const double ms = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6;
    const std::uint64_t decodes = as::images_decoded() - decoded;
    std::printf("    planning 4 cached JPEG model textures (1024x1024, 1024x512, 512x1024, 1024x1024) decoded %llu images in %.2f ms\n", static_cast<unsigned long long>(decodes), ms);
    JAGE_CHECK(decodes == 0);
    JAGE_CHECK(warm.size() == 4);
    // each plan has the size its image decodes to
    for (const rn::DerivedTexturePlan& pl : warm) {
        as::Image decoded_image;
        std::string derr;
        JAGE_CHECK(cache.has(pl.key) && as::decode_model_texture_pixels(pl.assets_dir, pl.asset_path, *pl.model, pl.model_role, pl.model_image, decoded_image, derr));
        JAGE_CHECK(pl.width == decoded_image.width && pl.height == decoded_image.height);
    }
    // the warm scene bind on a device: planned, read from the cache, no image decoded
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (dev != nullptr) {
        std::string model_mat_id, mesh_id;
        for (const as::SubAsset& s : mrec->subassets) {
            if (s.name == "material:HullMat") model_mat_id = s.id.str();
            if (s.name.rfind("mesh:", 0) == 0) mesh_id = s.id.str();
        }
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(model_mat_id));
        mr.emplace_back("mesh", jage::core::json::Value(mesh_id));
        p.doc.create("ship", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        { Bind first(*dev, p); JAGE_CHECK(first.ok); }
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        const std::uint64_t bind_decoded = as::images_decoded();
        const std::int64_t b0 = jage::platform::monotonic_ns();
        const bool bound = rn::bind_project_assets(renderer, p.project, *p.db, p.doc, error);
        const double bind_ms = static_cast<double>(jage::platform::monotonic_ns() - b0) / 1e6;
        const std::uint64_t bind_decodes = as::images_decoded() - bind_decoded;
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        std::printf("    a warm scene bind over them decoded %llu images in %.2f ms (cache hits %u, bound %u)\n", static_cast<unsigned long long>(bind_decodes), bind_ms, ds.cache_hits, ds.bound);
        JAGE_CHECK(bound && bind_decodes == 0);
    }
    jage::jobs::stop();
}

// A loose project's terrain arrays are derived once: the next start reads them from the cache, builds no level and decodes no image. No device needed.
JAGE_TEST(derivedtextures, a_loose_projects_next_start_takes_its_terrain_arrays_from_the_cache) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-loose-terrain");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets_dir = jage::platform::join(p.folder, "assets");
    const as::Image half = pattern(16, 23);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat0.png"), as::encode_png(pattern(32, 11))) &&
               jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat1.png"), as::encode_png(half)) &&
               jage::platform::write_file(jage::platform::join(assets_dir, "textures/normal.png"), as::encode_png(pattern(32, 61))) &&
               jage::platform::write_file(jage::platform::join(assets_dir, "textures/control.png"), as::encode_png(pattern(16, 101))));
    rn::MaterialAsset ground;
    ground.shader = "TerrainLit";
    ground.terrain.layers.resize(2);
    ground.textures["_Splat0"] = "textures/splat0.png";
    ground.textures["_Splat1"] = "textures/splat1.png";
    ground.textures["_Normal1"] = "textures/normal.png";
    ground.textures["_Control"] = "textures/control.png";
    const std::string file = jage::platform::join(assets_dir, "materials/ground.material.json");
    JAGE_CHECK(jage::platform::write_text(file, jage::core::json::write(ground.to_json())));
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    const std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    struct Start { std::vector<as::TextureBlob> splat, normal, control; bool bound = false; std::uint64_t levels = 0, images = 0; std::uint32_t derived = 0; };
    const auto start = [&] {
        Start s;
        JAGE_CHECK(p.reopen());
        const auto rec = p.db->find_path("materials/ground.material.json");
        JAGE_CHECK(rec != nullptr);
        if (rec == nullptr) return s;
        rn::TextureStore store(*dev);
        const rn::TextureStore::TerrainArraySource source = rn::project_terrain_array_source(*p.db, store);
        const as::MipBuildStats built = as::mip_build_stats();
        const std::uint64_t decoded = as::images_decoded();
        std::string error;
        constexpr auto kBound = rn::TextureStore::DerivedTextureStatus::Bound;
        s.bound = source(rec->id.str(), "splat", s.splat, error) == kBound && source(rec->id.str(), "normal", s.normal, error) == kBound && source(rec->id.str(), "control", s.control, error) == kBound;
        s.levels = (as::mip_build_stats() - built).engine_total();
        s.images = as::images_decoded() - decoded;
        s.derived = store.derived_stats().prederived;
        return s;
    };
    // the first with no memory free: one slice after the other, and all of them
    const Start first = [&] { const jage::test::FreeMemory none(0); return start(); }();
    const Start next = start();
    std::printf("    slices derived: %u at the first start, %u at the next, which built %llu levels and decoded %llu images\n", first.derived, next.derived,
                static_cast<unsigned long long>(next.levels), static_cast<unsigned long long>(next.images));
    JAGE_CHECK(first.bound && first.derived == 5 && next.bound && next.derived == 0 && next.levels == 0 && next.images == 0);
    JAGE_CHECK(next.splat.size() == 2 && next.normal.size() == 2 && next.control.size() == 1);
    if (next.splat.size() == 2) {
        as::Image layer = half;
        layer.srgb = true;
        const as::TextureBlob want = rn::TextureStore::build_array_slice_blob(layer, 32, 32, jage::rhi::Format::RGBA8Srgb, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::AssetBind);
        const as::TextureBlob& got = next.splat[1];
        JAGE_CHECK(got.has_mean && got.format == want.format && got.width == 32 && got.mips.size() == want.mips.size() &&
                   std::equal(got.mips.begin(), got.mips.end(), want.mips.begin(), want.mips.end(), [](const as::TextureMip& a, const as::TextureMip& b) { return a.bytes == b.bytes; }));
    }
    // a changed layer is derived anew, alone
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/splat1.png"), as::encode_png(pattern(16, 29))));
    const Start changed = start();
    JAGE_CHECK(changed.bound && changed.derived == 1 && changed.splat.size() == 2 && next.splat.size() == 2 && changed.splat[1].mips[0].bytes != next.splat[1].mips[0].bytes &&
               changed.splat[0].mips[0].bytes == next.splat[0].mips[0].bytes);
    // a layer that is not there leaves the arrays to the binding, which names it
    ground.textures["_Splat1"] = "textures/none.png";
    JAGE_CHECK(jage::platform::write_text(file, jage::core::json::write(ground.to_json())));
    JAGE_CHECK(!start().bound);
    jage::jobs::stop();
}

// A terrain layer rewritten under its recorded size and stamp is read from its source and keyed by its new bytes.
JAGE_TEST(derivedtextures, a_terrain_layer_changed_under_an_equal_stamp_is_read_from_its_source) {
    Project p("derived-terrain-stale", "textures/layer.tga", uncompressed_tga(pattern(64, 0)));
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::MaterialAsset tmat;
    tmat.shader = "TerrainLit";
    tmat.terrain.layers.resize(1);
    tmat.textures["_Splat0"] = "textures/layer.tga";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/terrain.material.json"), jage::core::json::write(tmat.to_json())));
    const std::string file = jage::platform::join(p.folder, "assets/textures/layer.tga");
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(file, ahead) == ahead);
    p.db->scan();
    const auto slice_of = [&](rn::TerrainSlicePlan& out) {
        rn::TerrainMaterialPlan plan;
        std::string error;
        if (!rn::plan_terrain_material_arrays(*p.db, "materials/terrain.material.json", plan, error)) { std::printf("    terrain plan: %s\n", error.c_str()); return false; }
        for (const rn::TerrainArrayPlan& a : plan.arrays) for (const rn::TerrainSlicePlan& s : a.slices) if (s.asset_path == "textures/layer.tga") { out = s; return true; }
        return false;
    };
    rn::TerrainSlicePlan before, after;
    JAGE_CHECK(slice_of(before) && !before.from_source);
    JAGE_CHECK(jage::platform::write_file(file, uncompressed_tga(pattern(64, 9))) && force_stamp(file, ahead) == ahead);
    JAGE_CHECK(slice_of(after) && after.from_source && !(after.key == before.key));
}

// A terrain slice derived for the cache notes its work once a mip level, so a waiter sees it progress; the same chain built at bind does not.
JAGE_TEST(derivedtextures, a_terrain_slice_derivation_notes_its_work_and_a_bind_time_chain_does_not) {
    const as::Image layer = pattern(64, 3);
    const std::uint64_t before = as::derivation_work();
    const as::TextureBlob derived = rn::TextureStore::build_array_slice_blob(layer, 64, 64, jage::rhi::Format::RGBA8Srgb, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::Derivation);
    const std::uint64_t noted = as::derivation_work() - before;
    const std::uint64_t at_bind = as::derivation_work();
    const as::TextureBlob bound = rn::TextureStore::build_array_slice_blob(layer, 64, 64, jage::rhi::Format::RGBA8Srgb, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::AssetBind);
    std::printf("    slice of %zu levels: %llu work notes deriving, %llu at bind\n", derived.mips.size(), static_cast<unsigned long long>(noted), static_cast<unsigned long long>(as::derivation_work() - at_bind));
    JAGE_CHECK(derived.mips.size() == 7 && noted >= derived.mips.size() - 1 && as::derivation_work() == at_bind && bound.mips.size() == derived.mips.size());
}

// A container without a mean is bound with that of its top level.
JAGE_TEST(derivedtextures, a_container_without_a_mean_binds_with_the_mean_of_its_top_level) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    rn::TextureStore store(*dev);
    as::TextureBlob blob = rn::TextureStore::build_array_slice_blob(pattern(32, 40), 32, 32, jage::rhi::Format::RGBA8Srgb, as::MipSettings{}, as::TextureRole::Color, as::MipBuildCause::AssetBind);
    JAGE_CHECK(blob.has_mean);
    const rn::TextureMean cooked = store.mean(store.add_derived("with-a-mean", blob));
    blob.has_mean = false;
    blob.mean[0] = blob.mean[1] = blob.mean[2] = 0.75f;
    const rn::TextureMean decoded = store.mean(store.add_derived("without-a-mean", blob));
    std::printf("    mean %.4f %.4f %.4f, decoded %.4f %.4f %.4f\n", static_cast<double>(cooked.rgba[0]), static_cast<double>(cooked.rgba[1]), static_cast<double>(cooked.rgba[2]),
                static_cast<double>(decoded.rgba[0]), static_cast<double>(decoded.rgba[1]), static_cast<double>(decoded.rgba[2]));
    JAGE_CHECK(cooked.known && decoded.known);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(std::fabs(cooked.rgba[i] - decoded.rgba[i]) < 0.004f);
}

// Acceptance: a material texture imported as mask, roughness, metallic, emissive or data ships no source and binds the build's derivation,
// in a scene document and in a streamed prefab, with nothing decoded and no error.
JAGE_TEST(derivedtextures, a_material_texture_of_every_import_role_binds_its_derivation_without_a_source_in_a_scene_and_a_streamed_prefab) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-textures-tests", true);
    if (!jage::test::require_graphics_device(dev, "derived texture rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-textures-import-roles");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const char* const roles[] = {"mask", "roughness", "metallic", "emissive", "data"};
    jage::scene::Document prefab;
    std::uint8_t seed = 11;
    for (const char* role : roles) {
        const std::string texture = std::string("textures/") + role + ".png";
        const std::string material = std::string("materials/") + role + ".material.json";
        JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/" + texture), as::encode_png(pattern(32, seed++))));
        (void)p.reopen();
        set_settings(p, texture.c_str(), (std::string("{\"srgb\": false, \"role\": \"") + role + "\", \"compression\": \"high\"}").c_str());
        add_material(p, material.c_str(), "_BaseMap", texture.c_str());
        const auto rec = p.db->find_path(material);
        JAGE_CHECK(rec != nullptr);
        if (rec == nullptr) { jage::jobs::stop(); return; }
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
        prefab.create(std::string("prop-") + role, jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    }
    std::vector<jage::scene::Issue> issues;
    std::string error;
    JAGE_CHECK(p.project.add_document("prop", "prefab", false, false, &error) && p.project.save(error) && p.project.document("prop") != nullptr);
    if (p.project.document("prop") == nullptr) { std::printf("    prefab: %s\n", error.c_str()); jage::jobs::stop(); return; }
    const std::string prefab_dir = p.project.document("prop")->path;
    JAGE_CHECK(prefab.save(jage::platform::join(p.folder, prefab_dir), issues));
    Built b(p, "derived-textures-import-roles-out");
    JAGE_CHECK(b.ok);
    if (!b.ok) { jage::jobs::stop(); return; }
    const as::TextureTableView view = as::project_texture_table(b.db->root(), b.db->manifest());
    JAGE_CHECK(view.state == as::TextureTableState::Ready);
    if (view.state != as::TextureTableState::Ready) { jage::jobs::stop(); return; }
    for (const char* role : roles) {
        const std::string texture = std::string("textures/") + role + ".png";
        const auto it = view.table->textures.find(texture);
        JAGE_CHECK(it != view.table->textures.end() && !it->second.source && !it->second.keys.empty());
        JAGE_CHECK(!jage::platform::exists(jage::platform::join(b.mount_root, "assets/" + texture)));
    }
    {
        rn::Renderer renderer(*dev);
        const bool init = renderer.init(error);
        if (!init) std::printf("    renderer: %s\n", error.c_str());
        JAGE_CHECK(init);
        error.clear();
        CapturedDiagnostics diag;
        const std::uint64_t decoded_before = as::images_decoded();
        const bool bound = rn::bind_project_assets(renderer, b.project, *b.db, b.doc, error);
        const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
        const std::uint64_t decoded = as::images_decoded() - decoded_before;
        std::printf("    scene: bound=%d derived bound %u failed %u, images decoded %llu, errors %zu\n", bound ? 1 : 0, ds.bound, ds.failed, static_cast<unsigned long long>(decoded), diag.count(jage::core::Severity::Error, ""));
        JAGE_CHECK(bound && ds.bound == 6 && ds.failed == 0 && decoded == 0 && diag.count(jage::core::Severity::Error, "") == 0);
        for (const char* role : roles) JAGE_CHECK(renderer.textures().find(std::string("textures/") + role + ".png") != 0);
    }
    {
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        jage::scene::Document streamed;
        const bool loaded = streamed.load(jage::platform::join(b.mount_root, prefab_dir), issues);
        if (!loaded) std::printf("    prefab: %s\n", issues.empty() ? "no issue" : issues.front().message.c_str());
        JAGE_CHECK(loaded);
        rn::StreamedAssets sa(renderer, b.project);
        JAGE_CHECK(sa.start(error));
        CapturedDiagnostics diag;
        const std::uint64_t decoded_before = as::images_decoded();
        const bool queued = sa.want_prefab_document(1, "prop", streamed);
        bool drained = false;
        for (const jage::test::HangDeadline deadline; deadline.open();) {
            sa.upload();
            if (sa.prefabs_pending() == 0) { drained = true; break; }
            jage::platform::sleep_ns(200'000);
        }
        const std::uint64_t decoded = as::images_decoded() - decoded_before;
        const rn::StreamedAssetCounters c = sa.counters();
        std::printf("    streamed prefab: queued %d drained %d, materials %u, failed %llu, images decoded %llu, errors %zu\n", queued ? 1 : 0, drained ? 1 : 0, c.materials,
                    static_cast<unsigned long long>(c.failed), static_cast<unsigned long long>(decoded), diag.count(jage::core::Severity::Error, ""));
        JAGE_CHECK(queued && drained && c.failed == 0 && decoded == 0 && diag.count(jage::core::Severity::Error, "") == 0);
        for (const char* role : roles) {
            const std::uint32_t index = renderer.textures().find(std::string("textures/") + role + ".png");
            std::printf("      %s: texture %u\n", role, index);
            JAGE_CHECK(index != 0);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(derivedtextures, prederive_terrain_slices_hits_mark_cached_slices_used) {
    Project p("derived-terrain-slice-touch", "textures/layer0.tga", uncompressed_tga(pattern(64, 1)));
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(p.folder, "assets/textures/layer1.tga"), uncompressed_tga(pattern(64, 5))));
    rn::MaterialAsset tmat;
    tmat.shader = "TerrainLit";
    tmat.terrain.layers.resize(2);
    tmat.textures["_Splat0"] = "textures/layer0.tga";
    tmat.textures["_Splat1"] = "textures/layer1.tga";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/terrain.material.json"), jage::core::json::write(tmat.to_json())));
    p.db->scan();

    rn::TerrainMaterialPlan plan;
    std::string error;
    JAGE_CHECK(rn::plan_terrain_material_arrays(*p.db, "materials/terrain.material.json", plan, error));
    std::vector<rn::TerrainSlicePlan> slices;
    for (const rn::TerrainArrayPlan& a : plan.arrays) for (const rn::TerrainSlicePlan& sp : a.slices) slices.push_back(sp);
    JAGE_CHECK(slices.size() >= 2u);
    if (slices.size() < 2u) return;

    as::DerivationCache& cache = p.db->derivations();
    cache.set_max_bytes(0u);
    const rn::PrederiveResult first = rn::prederive_terrain_slices(cache, slices);
    JAGE_CHECK(first.missing == slices.size() && first.derived == slices.size() && first.failed == 0u);
    std::uint64_t slices_bytes = 0;
    for (const rn::TerrainSlicePlan& sp : slices) {
        jage::platform::FileInfo fi;
        JAGE_CHECK(jage::platform::stat(cache.path_of(sp.key), fi));
        slices_bytes += fi.size;
    }
    JAGE_CHECK(slices_bytes > 0u);

    // A strictly newer unused entry must be evicted before cached slices after a hit-only prederive pass.
    jage::platform::sleep_ns(25000000);
    const jage::core::Sha256 unused_key = jage::core::sha256("terrain-slice-unused");
    JAGE_CHECK(cache.write(unused_key, std::vector<std::uint8_t>(static_cast<std::size_t>(slices_bytes + 4096u), 0x2Au)));
    jage::platform::FileInfo ufi;
    JAGE_CHECK(jage::platform::stat(cache.path_of(unused_key), ufi));

    jage::platform::sleep_ns(25000000);
    const rn::PrederiveResult hit = rn::prederive_terrain_slices(cache, slices);
    JAGE_CHECK(hit.missing == 0u && hit.derived == 0u && hit.failed == 0u);
    cache.set_max_bytes(slices_bytes + 2048u);
    JAGE_CHECK(!cache.has(unused_key));
    for (const rn::TerrainSlicePlan& sp : slices) {
        jage::platform::FileInfo fi;
        JAGE_CHECK(jage::platform::stat(cache.path_of(sp.key), fi) && fi.modified_ns > ufi.modified_ns);
    }

    // With one slice missing and a strictly newer filler on disk, the batch touches cached hits, derives the miss and evicts only the filler.
    cache.set_max_bytes(0u);
    JAGE_CHECK(jage::platform::remove_file(cache.path_of(slices.back().key)));
    jage::platform::sleep_ns(25000000);
    const jage::core::Sha256 filler_key = jage::core::sha256("terrain-slice-batch-filler");
    JAGE_CHECK(cache.write(filler_key, std::vector<std::uint8_t>(static_cast<std::size_t>(slices_bytes + 4096u), 0x3Bu)));
    jage::platform::sleep_ns(25000000);
    as::DerivationCache bounded(jage::platform::join(p.folder, "cache/derived"), std::string_view{}, slices_bytes + 2048u);
    const rn::PrederiveResult mixed = rn::prederive_terrain_slices(bounded, slices);
    JAGE_CHECK(mixed.missing == 1u && mixed.derived == 1u && mixed.failed == 0u);
    JAGE_CHECK(!bounded.has(filler_key));
    for (const rn::TerrainSlicePlan& sp : slices) JAGE_CHECK(bounded.has(sp.key));
}

// A loose TerrainLit layer takes its imported intermediate with key and derived-blob parity to the from-source path,
// and falls back to the source when its import settings change before re-import.
JAGE_TEST(derivedtextures, a_loose_terrain_layer_uses_its_import_with_key_and_pixel_parity_to_its_source) {
    Project p("derived-terrain-import-parity", "textures/layer.tga", uncompressed_tga(pattern(64, 3)));
    JAGE_CHECK(p.ok);
    if (!p.ok) return;
    rn::MaterialAsset tmat;
    tmat.shader = "TerrainLit";
    tmat.terrain.layers.resize(1);
    tmat.textures["_Splat0"] = "textures/layer.tga";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(p.folder, "assets/materials/terrain.material.json"), jage::core::json::write(tmat.to_json())));
    p.db->scan();
    set_settings(p, "textures/layer.tga", R"({"alpha_source": "grayscale"})");
    p.db->scan();
    const auto rec = p.db->find_path("textures/layer.tga");
    JAGE_CHECK(rec != nullptr && rec->imported && !rec->intermediate_dir.empty() && !rec->intermediate_files.empty());
    if (rec == nullptr || !rec->imported || rec->intermediate_dir.empty() || rec->intermediate_files.empty()) return;
    const std::string inter = jage::platform::join(rec->intermediate_dir, rec->intermediate_files[0]);
    JAGE_CHECK(jage::platform::exists(inter));

    auto plan_slice = [&](rn::TerrainSlicePlan& out) {
        rn::TerrainMaterialPlan plan;
        std::string error;
        if (!rn::plan_terrain_material_arrays(*p.db, "materials/terrain.material.json", plan, error)) return false;
        for (const rn::TerrainArrayPlan& a : plan.arrays)
            for (const rn::TerrainSlicePlan& s : a.slices)
                if (s.asset_path == "textures/layer.tga") { out = s; return true; }
        return false;
    };

    rn::TerrainSlicePlan from_import;
    JAGE_CHECK(plan_slice(from_import));
    JAGE_CHECK(!from_import.from_source && from_import.image_path == inter);

    as::DerivationCache cache_imp(jage::platform::join(p.folder, "cache/test-imp"));
    as::DerivationCache cache_src(jage::platform::join(p.folder, "cache/test-src"));
    as::TextureBlob blob_imp, blob_src;
    std::string err;
    JAGE_CHECK(rn::derive_terrain_slice(cache_imp, from_import, blob_imp, err));

    // Edit alpha_source without re-importing: stale import settings fall back to source with a new key.
    auto apply_settings = [&](const char* js) {
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(js, v, pe));
        JAGE_CHECK(p.db->set_entry_settings(rec->id, std::move(v)));
    };
    apply_settings(R"({"alpha_source": "none"})");
    rn::TerrainSlicePlan changed_alpha;
    JAGE_CHECK(plan_slice(changed_alpha));
    JAGE_CHECK(changed_alpha.from_source && !(changed_alpha.key == from_import.key));

    // Restore settings and remove the intermediate to force the from-source path: key and derived bytes must match the import.
    apply_settings(R"({"alpha_source": "grayscale"})");
    JAGE_CHECK(jage::platform::remove_file(inter));
    rn::TerrainSlicePlan from_source;
    JAGE_CHECK(plan_slice(from_source));
    JAGE_CHECK(from_source.from_source);
    JAGE_CHECK(from_source.key == from_import.key);
    JAGE_CHECK(rn::derive_terrain_slice(cache_src, from_source, blob_src, err));
    JAGE_CHECK(as::serialize_texture(blob_imp) == as::serialize_texture(blob_src));
}

// Material textures named by 16-hex asset id (including aliases, sprite sub-asset ids, decals, terrain layers and prefabs)
// produce identical derived.json and derived blobs to the same project using paths, strip all sources, and bind with zero decodes.
JAGE_TEST(derivedtextures, material_textures_by_asset_id_match_paths_across_lit_decal_terrain_prefab_and_alias) {
    if (!jage::jobs::started()) jage::jobs::start();
    const auto build_variant = [](const char* tag, bool use_ids, std::string& derived_json, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& derived_blobs,
                                  std::vector<std::string>& shipped_pngs, jage::build::BuildResult& out_br, std::size_t& doc_plan_count, bool bind_check) -> bool {
        Project p(tag, "textures/albedo.png", as::encode_png(pattern(64, 1)));
        if (!p.ok) return false;
        const std::string assets = jage::platform::join(p.folder, "assets");
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/normal.png"), as::encode_png(pattern(64, 2)))) return false;
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/decal.png"), as::encode_png(pattern(64, 3)))) return false;
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/splat.tga"), uncompressed_tga(pattern(64, 4)))) return false;
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/prefab_albedo.png"), as::encode_png(pattern(64, 5)))) return false;
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/aliased.png"), as::encode_png(pattern(64, 6)))) return false;
        if (!jage::platform::write_file(jage::platform::join(assets, "textures/sheet.png"), as::encode_png(pattern(64, 7)))) return false;
        if (!p.reopen()) return false;

        set_settings(p, "textures/normal.png", "{\"role\": \"normal\"}");
        set_settings(p, "textures/sheet.png", "{\"sprite_mode\": \"multiple\", \"sprites\": [{\"name\": \"tile\", \"rect\": [0, 0, 32, 32]}]}");
        const auto rec_albedo = p.db->find_path("textures/albedo.png");
        const auto rec_normal = p.db->find_path("textures/normal.png");
        const auto rec_decal = p.db->find_path("textures/decal.png");
        const auto rec_splat = p.db->find_path("textures/splat.tga");
        const auto rec_prefab = p.db->find_path("textures/prefab_albedo.png");
        const auto rec_aliased = p.db->find_path("textures/aliased.png");
        const auto rec_sheet = p.db->find_path("textures/sheet.png");
        if (!rec_albedo || !rec_normal || !rec_decal || !rec_splat || !rec_prefab || !rec_aliased || !rec_sheet) return false;
        as::AssetId sprite_sub_id{};
        for (const as::SubAsset& sa : rec_sheet->subassets) if (sa.name == "sprite:tile") sprite_sub_id = sa.id;
        if (!sprite_sub_id.valid()) return false;

        const as::AssetId alias_id{0x123456789abcdef1ULL};
        if (!p.db->set_entry_import(rec_aliased->id, jage::core::json::Value(), {as::SubAssetAlias{"old_aliased", alias_id, ""}})) return false;
        if (!p.reopen()) return false;

        auto ref_for = [&](const std::string& path, as::AssetId id) { return use_ids ? id.str() : path; };
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        lit.textures["_BaseMap"] = ref_for("textures/albedo.png", rec_albedo->id);
        lit.textures["_BumpMap"] = ref_for("textures/normal.png", rec_normal->id);
        lit.textures["_EmissionMap"] = ref_for("textures/aliased.png", alias_id);
        lit.textures["_MetallicGlossMap"] = ref_for("textures/sheet.png", sprite_sub_id);
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(lit.to_json()))) return false;

        rn::MaterialAsset decal;
        decal.shader = "Decal";
        decal.textures["Base_Map"] = ref_for("textures/decal.png", rec_decal->id);
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/decal.material.json"), jage::core::json::write(decal.to_json()))) return false;

        rn::MaterialAsset terrain;
        terrain.shader = "TerrainLit";
        terrain.terrain.layers.resize(1);
        terrain.textures["_Splat0"] = ref_for("textures/splat.tga", rec_splat->id);
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/terrain.material.json"), jage::core::json::write(terrain.to_json()))) return false;

        rn::MaterialAsset pmat;
        pmat.shader = "Lit";
        pmat.textures["_BaseMap"] = ref_for("textures/prefab_albedo.png", rec_prefab->id);
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/prefab.material.json"), jage::core::json::write(pmat.to_json()))) return false;

        if (!p.reopen()) return false;
        const auto m_decal = p.db->find_path("materials/decal.material.json");
        const auto m_terrain = p.db->find_path("materials/terrain.material.json");
        const auto m_prefab = p.db->find_path("materials/prefab.material.json");
        if (!m_decal || !m_terrain || !m_prefab) return false;

        // Place decal, terrain, and a prefab referencing prefab.material.json.
        {
            jage::core::json::Object dp;
            dp.emplace_back("material", jage::core::json::Value(m_decal->id.str()));
            p.doc.create("decal", jage::scene::LocalId{}).components["DecalProjector"] = jage::core::json::Value(std::move(dp));
        }
        {
            jage::core::json::Object tm;
            tm.emplace_back("material", jage::core::json::Value(m_terrain->id.str()));
            p.doc.create("terrain_obj", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(tm));
        }
        {
            jage::scene::Document pref;
            jage::core::json::Object pmr;
            pmr.emplace_back("material", jage::core::json::Value(m_prefab->id.str()));
            const jage::scene::Entity& prop_ent = pref.create("prop", jage::scene::LocalId{});
            pref.find(prop_ent.id)->components["MeshRenderer"] = jage::core::json::Value(std::move(pmr));
            std::vector<jage::scene::Issue> pissues;
            const std::string pdir = jage::platform::join(p.folder, "prefabs/prop");
            if (!jage::platform::create_directories(pdir) || !pref.save(pdir, pissues)) return false;
            std::string perr;
            if (!p.project.add_document("prop", "prefab", false, false, &perr) || !p.project.save(perr)) return false;
            jage::scene::Entity& inst = p.doc.create("prop_inst", jage::scene::LocalId{});
            auto pi = std::make_unique<jage::scene::PrefabInstance>();
            pi->path = "prefabs/prop";
            pi->overrides.push_back({prop_ent.id.str() + "/MeshRenderer/material", jage::core::json::Value(m_prefab->id.str())});
            inst.prefab = std::move(pi);
        }

        doc_plan_count = rn::document_texture_plans(*p.db, p.doc, rn::kBindTextureProfile).size();

        Built b(p, use_ids ? "derived-ids-out" : "derived-paths-out");
        if (!b.ok) return false;
        out_br = b.br;
        const auto files = b.files();
        if (const auto it = files.find("cache/textures/derived.json"); it != files.end())
            derived_json.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
        for (const auto& [name, bytes] : files) {
            if (name.starts_with("cache/derived/")) derived_blobs[name] = bytes;
            if (name.starts_with("assets/textures/") && (name.ends_with(".png") || name.ends_with(".tga"))) shipped_pngs.push_back(name);
        }
        if (bind_check) {
            std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-id-bind", true);
            if (dev != nullptr) {
                rn::Renderer renderer(*dev);
                std::string berr;
                const std::uint64_t decoded_before = as::images_decoded();
                if (!renderer.init(berr) || !rn::bind_project_assets(renderer, b.project, *b.db, b.doc, berr)) {
                    std::printf("    bind_id: %s\n", berr.c_str());
                    return false;
                }
                const rn::TextureStore::DerivedStats ds = renderer.textures().derived_stats();
                if (ds.bound < 5 || ds.cache_hits < 5 || ds.derived != 0 || ds.failed != 0 || as::images_decoded() != decoded_before) {
                    std::printf("    bind stats: bound=%u hits=%u derived=%u failed=%u decoded=%llu\n",
                                ds.bound, ds.cache_hits, ds.derived, ds.failed, static_cast<unsigned long long>(as::images_decoded() - decoded_before));
                    return false;
                }
            }
        }
        return true;
    };

    std::string json_path, json_id;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> blobs_path, blobs_id;
    std::vector<std::string> pngs_path, pngs_id;
    jage::build::BuildResult br_path, br_id;
    std::size_t plans_path = 0, plans_id = 0;
    JAGE_CHECK(build_variant("derived-parity-path", false, json_path, blobs_path, pngs_path, br_path, plans_path, false));
    JAGE_CHECK(build_variant("derived-parity-id", true, json_id, blobs_id, pngs_id, br_id, plans_id, true));

    JAGE_CHECK(br_path.material_textures == 6 && br_id.material_textures == br_path.material_textures);
    JAGE_CHECK(br_id.textures_stripped == br_path.textures_stripped && br_id.textures_stripped == 6);
    JAGE_CHECK(!json_path.empty() && json_id == json_path);
    JAGE_CHECK(!blobs_path.empty() && blobs_id == blobs_path);
    JAGE_CHECK(pngs_path.empty() && pngs_id.empty());
    JAGE_CHECK(plans_id == plans_path && plans_id == 6);
    for (const std::string& w : br_id.warnings) {
        JAGE_CHECK(w.find("did not resolve for derivation") == std::string::npos);
        JAGE_CHECK(w.find("0 material textures") == std::string::npos);
    }
    jage::jobs::stop();
}

// Unresolved material texture references emit one build warning naming material and reference; zero derived textures beside shipped
// materials naming textures warns, while intentionally non-derived references (cubemap, .texture, <4x4, RenderTexture) stay quiet.
JAGE_TEST(derivedtextures, unresolved_material_texture_warns_and_zero_derived_warns) {
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-unresolved-warn", "textures/tiny.png", as::encode_png(pattern(2, 1)));
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/cube_src.png"), as::encode_png(pattern(64, 2))));
    as::TextureFile tf;
    tf.kind = as::TextureFile::Kind::Texture2D;
    tf.name = "flat";
    tf.width = tf.height = 4;
    tf.rgba8.assign(4 * 4 * 4, 200);
    std::vector<std::uint8_t> tf_bytes;
    std::string terr;
    JAGE_CHECK(as::serialize_texture_file(tf, tf_bytes, terr));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/flat.texture"), tf_bytes));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "textures/rt.rendertexture.json"), R"({"jage-render-texture": 1, "width": 64, "height": 64})"));
    JAGE_CHECK(p.reopen());

    set_settings(p, "textures/cube_src.png", R"({"cube_mapping": "equirectangular"})");
    const auto rec_tiny = p.db->find_path("textures/tiny.png");
    const auto rec_cube = p.db->find_path("textures/cube_src.png");
    const auto rec_tf = p.db->find_path("textures/flat.texture");
    const auto rec_rt = p.db->find_path("textures/rt.rendertexture.json");
    JAGE_CHECK(rec_tiny && rec_cube && rec_tf && rec_rt);
    if (!rec_tiny || !rec_cube || !rec_tf || !rec_rt) { jage::jobs::stop(); return; }

    rn::MaterialAsset broken;
    broken.shader = "Lit";
    broken.textures["_BaseMap"] = "deadbeef01234567";
    broken.textures["_BumpMap"] = "guid:0123456789abcdef0123456789abcdef";
    broken.textures["_EmissionMap"] = "textures/missing.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(broken.to_json())));

    rn::MaterialAsset tbroken;
    tbroken.shader = "TerrainLit";
    tbroken.terrain.layers.resize(1);
    tbroken.textures["_Splat0"] = "feedface89abcdef";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/tbroken.material.json"), jage::core::json::write(tbroken.to_json())));

    rn::MaterialAsset skipped;
    skipped.shader = "Lit";
    skipped.textures["_BaseMap"] = rec_tiny->id.str();
    skipped.textures["_BumpMap"] = rec_cube->id.str();
    skipped.textures["_MetallicGlossMap"] = rec_tf->id.str();
    skipped.textures["_EmissionMap"] = rec_rt->id.str();
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/skipped.material.json"), jage::core::json::write(skipped.to_json())));
    JAGE_CHECK(p.reopen());

    Built b(p, "derived-unresolved-out");
    JAGE_CHECK(b.ok);
    auto has_warn = [&](std::string_view a, std::string_view bsub = {}) {
        for (const std::string& w : b.br.warnings)
            if (w.find(a) != std::string::npos && (bsub.empty() || w.find(bsub) != std::string::npos)) return true;
        return false;
    };
    JAGE_CHECK(has_warn("assets/materials/m.material.json", "deadbeef01234567"));
    JAGE_CHECK(has_warn("assets/materials/m.material.json", "guid:0123456789abcdef0123456789abcdef"));
    JAGE_CHECK(has_warn("assets/materials/m.material.json", "textures/missing.png"));
    JAGE_CHECK(has_warn("assets/materials/tbroken.material.json", "feedface89abcdef"));
    JAGE_CHECK(has_warn("0 material textures derived while"));
    JAGE_CHECK(has_warn("0 terrain layer textures derived while"));
    JAGE_CHECK(!has_warn("assets/materials/skipped.material.json"));
    jage::jobs::stop();
}

// A 2D .texture file in a material and a VolumeProfile texture both resolve when named by 16-hex asset id.
JAGE_TEST(derivedtextures, volume_profile_and_texture_file_resolve_asset_ids) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-id-extras", true);
    if (!jage::test::require_graphics_device(dev, "derived texture id extras")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    Project p("derived-id-extras");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");

    as::TextureFile tf;
    tf.kind = as::TextureFile::Kind::Texture2D;
    tf.name = "chip";
    tf.width = tf.height = 4;
    tf.rgba8.assign(4 * 4 * 4, 180);
    std::vector<std::uint8_t> tf_bytes;
    std::string terr;
    JAGE_CHECK(as::serialize_texture_file(tf, tf_bytes, terr));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/chip.texture"), tf_bytes));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/dirt.png"), as::encode_png(pattern(16, 9))));
    JAGE_CHECK(p.reopen());

    const auto rec_tf = p.db->find_path("textures/chip.texture");
    const auto rec_dirt = p.db->find_path("textures/dirt.png");
    JAGE_CHECK(rec_tf && rec_dirt);
    if (!rec_tf || !rec_dirt) { jage::jobs::stop(); return; }

    rn::MaterialAsset m;
    m.shader = "Lit";
    m.textures["_BaseMap"] = rec_tf->id.str();
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(m.to_json())));

    rn::VolumeProfile vp;
    vp.settings.bloom.dirt_texture = {rec_dirt->id.str(), true};
    vp.settings.bloom.dirt_intensity = {1.0f, true};
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "post.volume.json"), jage::core::json::write(vp.to_json())));
    JAGE_CHECK(p.reopen());

    const auto rec_vp = p.db->find_path("post.volume.json");
    JAGE_CHECK(rec_vp != nullptr);
    if (rec_vp == nullptr) { jage::jobs::stop(); return; }

    jage::core::json::Object vol;
    vol.emplace_back("profile", jage::core::json::Value(rec_vp->id.str()));
    p.doc.create("vol", jage::scene::LocalId{}).components["Volume"] = jage::core::json::Value(std::move(vol));

    Bind b(*dev, p);
    JAGE_CHECK(b.ok);
    JAGE_CHECK(b.renderer->post_texture_binding(rec_dirt->id.str()) != nullptr);
    JAGE_CHECK(b.renderer->textures().find(rec_tf->id.str()) != 0);

    // 3D and Cube .texture files also bind cleanly when referenced by 16-hex asset id.
    as::TextureFile tf3d;
    tf3d.kind = as::TextureFile::Kind::Texture3D;
    tf3d.name = "vol";
    tf3d.width = tf3d.height = tf3d.depth = 4;
    tf3d.rgba8.assign(4 * 4 * 4 * 4, 140);
    as::TextureFile tfcube;
    tfcube.kind = as::TextureFile::Kind::Cube;
    tfcube.name = "cube";
    tfcube.width = tfcube.height = 4;
    tfcube.depth = 1;
    tfcube.rgba8.assign(4 * 4 * 6 * 4, 160);
    std::vector<std::uint8_t> bytes3d, bytescube;
    JAGE_CHECK(as::serialize_texture_file(tf3d, bytes3d, terr) && as::serialize_texture_file(tfcube, bytescube, terr));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/vol.texture"), bytes3d));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/cube.texture"), bytescube));
    JAGE_CHECK(p.reopen());
    const auto rec_3d = p.db->find_path("textures/vol.texture");
    const auto rec_cube = p.db->find_path("textures/cube.texture");
    JAGE_CHECK(rec_3d && rec_cube);
    if (rec_3d && rec_cube) {
        std::string berr;
        const std::string k3 = rn::bind_texture_asset(*b.renderer, *p.db, rec_3d->id.value, berr);
        JAGE_CHECK(!k3.empty() && berr.empty() && b.renderer->textures().find(k3) != 0);
        berr.clear();
        const std::string kc = rn::bind_texture_asset(*b.renderer, *p.db, rec_cube->id.value, berr);
        JAGE_CHECK(!kc.empty() && berr.empty() && b.renderer->textures().find(kc) != 0);
    }
    jage::jobs::stop();
}

// A ShaderGraph material referencing its texture by 16-hex asset id produces identical derived.json and blobs to a path reference.
JAGE_TEST(derivedtextures, shadergraph_material_textures_by_asset_id_match_paths_and_derive) {
    if (!jage::jobs::started()) jage::jobs::start();
    const auto run_variant = [](const char* tag, bool use_id, std::string& derived_json, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& blobs, bool bind_check) -> bool {
        Project p(tag, "textures/albedo.png", as::encode_png(pattern(64, 11)));
        if (!p.ok) return false;
        const std::string assets = jage::platform::join(p.folder, "assets");
        std::string graph_text;
        if (!jage::platform::read_text(jage::platform::join(JAGE_GRAPH_FIXTURES, "flash.shadergraph.json"), graph_text)) return false;
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/flash.shadergraph.json"), graph_text)) return false;
        if (!p.reopen()) return false;
        const auto rec_albedo = p.db->find_path("textures/albedo.png");
        if (!rec_albedo) return false;
        const std::string tex_ref = use_id ? rec_albedo->id.str() : std::string("textures/albedo.png");
        const std::string mat_json = "{\"shader\": \"ShaderGraph\", \"graph\": \"materials/flash.shadergraph.json\", \"textures\": {\"_MainTex\": \"" + tex_ref + "\"}, \"properties\": {}}";
        if (!jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), mat_json)) return false;
        if (!p.reopen()) return false;
        Built b(p, use_id ? "derived-sg-id-out" : "derived-sg-path-out");
        if (!b.ok || b.br.material_textures != 1 || b.br.textures_stripped != 1) return false;
        const auto files = b.files();
        if (const auto it = files.find("cache/textures/derived.json"); it != files.end())
            derived_json.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
        for (const auto& [name, bytes] : files) {
            if (name.starts_with("cache/derived/")) blobs[name] = bytes;
            if (name == "assets/textures/albedo.png") return false;
        }
        if (bind_check) {
            std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-sg-id", true);
            if (dev != nullptr) {
                rn::Renderer r(*dev);
                std::string err;
                const std::uint64_t decoded_before = as::images_decoded();
                if (!r.init(err) || !rn::bind_project_assets(r, b.project, *b.db, b.doc, err)) return false;
                const rn::TextureStore::DerivedStats ds = r.textures().derived_stats();
                if (ds.bound != 1 || ds.cache_hits != 1 || ds.derived != 0 || ds.failed != 0 || as::images_decoded() != decoded_before) return false;
            }
        }
        return true;
    };
    std::string jp, ji;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> bp, bi;
    JAGE_CHECK(run_variant("derived-sg-path", false, jp, bp, false));
    JAGE_CHECK(run_variant("derived-sg-id", true, ji, bi, true));
    JAGE_CHECK(!jp.empty() && ji == jp && !bp.empty() && bi == bp);
    jage::jobs::stop();
}

// build.textures_by_path: auto omits unused 2ch normal and height by-path blobs, keeps only literal texture loads, ignores dynamic non-texture lookups,
// keeps all on doubt ("not decided"), honours none/folders/CLI overrides, refuses left-out loads naming the texture and setting without white fallback, and is deterministic.
JAGE_TEST(derivedtextures, textures_by_path_auto_omits_unused_normal_map_and_keeps_only_loaded_texture) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-by-path-policy", true);
    if (!jage::test::require_graphics_device(dev, "textures_by_path policy")) return;
    if (!jage::jobs::started()) jage::jobs::start();

    Project p("derived-tbp-auto");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "textures/dyn")));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(p.folder, "scripts")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/normal_only.png"), as::encode_png(pattern(64, 1))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/dyn/height_loaded.png"), as::encode_png(pattern(64, 2))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/height_unused.png"), as::encode_png(pattern(64, 3))));
    JAGE_CHECK(p.reopen());
    set_settings(p, "textures/normal_only.png", "{\"role\": \"normal\"}");

    rn::MaterialAsset m;
    m.shader = "Lit";
    m.textures["_BaseMap"] = "textures/base.png";
    m.textures["_BumpMap"] = "textures/normal_only.png";
    m.textures["_ParallaxMap"] = "textures/dyn/height_loaded.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(m.to_json())));
    add_material(p, "materials/h2.material.json", "_ParallaxMap", "textures/height_unused.png");
    JAGE_CHECK(p.reopen());

    // 1) Auto with one literal texture load + dynamic non-texture lookups (must NOT cause doubt): ships exactly 1 extra by-path blob.
    const std::string cs_literal = R"(
using Jage;
using Jage.Rendering;
public class Game {
    public void Run(string clipName, string matName) {
        var clip = AudioClip.Load(Assets.FindPath(clipName));
        var mat = Material.FromAsset(Assets.FindPath("materials/" + matName + ".material.json"));
        var rt = new RuntimeTexture(4, 4);
        mat?.SetTexture("_BaseMap", rt);
        var loaded = Texture.FromAsset(Assets.FindPath("textures/dyn/height_loaded.png"));
    }
}
)";
    const std::string script_file = jage::platform::join(p.folder, "scripts/Game.cs");
    JAGE_CHECK(jage::platform::write_text(script_file, cs_literal));

    Built b_auto1(p, "tbp-auto-1");
    Built b_auto2(p, "tbp-auto-2");
    JAGE_CHECK(b_auto1.ok && b_auto2.ok);
    if (!b_auto1.ok || !b_auto2.ok) { jage::jobs::stop(); return; }
    JAGE_CHECK(b_auto1.br.by_path_mode == "auto" && b_auto1.br.by_path_blobs == 1 && b_auto1.br.by_path_save_bytes > 0);
    JAGE_CHECK(b_auto1.br.by_path_finding.find("1 literal") != std::string::npos);
    // Determinism: identical derived.json and blobs across two builds.
    const auto files1 = b_auto1.files(), files2 = b_auto2.files();
    JAGE_CHECK(files1.at("cache/textures/derived.json") == files2.at("cache/textures/derived.json"));

    const as::TextureTableView tv = as::project_texture_table(b_auto1.db->root(), *b_auto1.db->manifest_snapshot());
    JAGE_CHECK(tv.state == as::TextureTableState::Ready);
    if (tv.state == as::TextureTableState::Ready) {
        const auto& en = tv.table->textures.at("textures/normal_only.png");
        const auto& el = tv.table->textures.at("textures/dyn/height_loaded.png");
        const auto& eu = tv.table->textures.at("textures/height_unused.png");
        // Normal map only Lit reads (2ch BC5) ships 1 blob; unused height ships 1 blob; loaded height ships 2 blobs.
        JAGE_CHECK(!en.source && !en.has_by_path && en.keys.size() == 1);
        JAGE_CHECK(!eu.source && !eu.has_by_path && eu.keys.size() == 1);
        JAGE_CHECK(!el.source && el.has_by_path && el.keys.size() == 2);
    }
    bool saw_normal_report = false, saw_loaded_report = false;
    for (const auto& rep : b_auto1.br.by_path_textures) {
        if (rep.path == "textures/normal_only.png") {
            saw_normal_report = !rep.shipped && rep.material_forms.find("2ch") != std::string::npos && rep.import_form.find("3ch") != std::string::npos;
        }
        if (rep.path == "textures/dyn/height_loaded.png") {
            saw_loaded_report = rep.shipped && rep.bytes > 0 && rep.kept_by.find("scripts/Game.cs:") != std::string::npos;
        }
    }
    JAGE_CHECK(saw_normal_report && saw_loaded_report);

    // 2) Loading the kept texture by path succeeds; loading a left-out texture fails naming texture + build.textures_by_path, with nothing uploaded.
    {
        rn::Renderer renderer(*dev);
        std::string err;
        JAGE_CHECK(renderer.init(err));
        const auto rec_loaded = b_auto1.db->find_path("textures/dyn/height_loaded.png");
        const auto rec_normal = b_auto1.db->find_path("textures/normal_only.png");
        const auto rec_unused = b_auto1.db->find_path("textures/height_unused.png");
        JAGE_CHECK(rec_loaded && rec_normal && rec_unused);
        if (rec_loaded && rec_normal && rec_unused) {
            err.clear();
            const std::string ok_ref = rn::bind_texture_asset(renderer, *b_auto1.db, rec_loaded->id.value, err);
            JAGE_CHECK(ok_ref == "textures/dyn/height_loaded.png" && err.empty());

            CapturedDiagnostics diag;
            err.clear();
            const std::string bad_n = rn::bind_texture_asset(renderer, *b_auto1.db, rec_normal->id.value, err);
            JAGE_CHECK(bad_n.empty() && err.find("assets/textures/normal_only.png") != std::string::npos &&
                       err.find("build.textures_by_path") != std::string::npos &&
                       renderer.textures().find("textures/normal_only.png") == 0 &&
                       diag.count(jage::core::Severity::Error, "build.textures_by_path") >= 1);

            err.clear();
            const std::string bad_u = rn::bind_texture_asset(renderer, *b_auto1.db, rec_unused->id.value, err);
            JAGE_CHECK(bad_u.empty() && err.find("assets/textures/height_unused.png") != std::string::npos &&
                       err.find("build.textures_by_path") != std::string::npos &&
                       renderer.textures().find("textures/height_unused.png") == 0);
        }
    }

    // 3) CLI override "none" omits every extra by-path blob (including normal map and height_loaded).
    {
        Built b_none(p, "tbp-none", "desktop", "desktop", "none");
        JAGE_CHECK(b_none.ok && b_none.br.by_path_mode == "none" && b_none.br.by_path_blobs == 0 && b_none.br.by_path_save_bytes == 0);
        const as::TextureTableView tvn = as::project_texture_table(b_none.db->root(), *b_none.db->manifest_snapshot());
        JAGE_CHECK(tvn.state == as::TextureTableState::Ready && !tvn.table->textures.at("textures/normal_only.png").has_by_path &&
                   tvn.table->textures.at("textures/normal_only.png").keys.size() == 1);
    }

    // 4) CLI override "folders" keeps only textures under textures/dyn.
    {
        Built b_fld(p, "tbp-folders", "desktop", "desktop", "textures/dyn");
        JAGE_CHECK(b_fld.ok && b_fld.br.by_path_mode == "folders" && b_fld.br.by_path_blobs == 1);
        const as::TextureTableView tvf = as::project_texture_table(b_fld.db->root(), *b_fld.db->manifest_snapshot());
        JAGE_CHECK(tvf.state == as::TextureTableState::Ready && tvf.table->textures.at("textures/dyn/height_loaded.png").has_by_path &&
                   !tvf.table->textures.at("textures/normal_only.png").has_by_path &&
                   !tvf.table->textures.at("textures/height_unused.png").has_by_path);
    }

    // 5) Auto without any texture call (only non-texture dynamic lookups + runtime texture): normal map ships 1 blob, 0 extra by-path blobs.
    const std::string cs_no_tex = R"(
using Jage;
using Jage.Rendering;
public class Game {
    public void Run(string clipName, string matName) {
        var clip = AudioClip.Load(Assets.FindPath(clipName));
        var mat = Material.FromAsset(Assets.FindPath("materials/" + matName + ".material.json"));
        var rt = new RuntimeTexture(4, 4);
        mat?.SetTexture("_BaseMap", rt);
    }
}
)";
    JAGE_CHECK(jage::platform::write_text(script_file, cs_no_tex));
    {
        Built b_zero(p, "tbp-auto-zero");
        JAGE_CHECK(b_zero.ok && b_zero.br.by_path_mode == "auto" && b_zero.br.by_path_blobs == 0 && b_zero.br.by_path_save_bytes == 0);
        JAGE_CHECK(b_zero.br.by_path_finding == "no by-path texture loads found");
        const as::TextureTableView tvz = as::project_texture_table(b_zero.db->root(), *b_zero.db->manifest_snapshot());
        JAGE_CHECK(tvz.state == as::TextureTableState::Ready && !tvz.table->textures.at("textures/normal_only.png").has_by_path &&
                   tvz.table->textures.at("textures/normal_only.png").keys.size() == 1);
    }

    // 6) Doubt keeps all: dynamic Texture.FromAsset(Assets.FindPath(dynName)) reports "not decided" and ships all 3 extra by-path blobs.
    const std::string cs_dynamic = R"(
using Jage;
using Jage.Rendering;
public class Game {
    public Texture? LoadDyn(string dynName) => Texture.FromAsset(Assets.FindPath(dynName));
}
)";
    JAGE_CHECK(jage::platform::write_text(script_file, cs_dynamic));
    {
        Built b_dyn(p, "tbp-auto-dyn");
        JAGE_CHECK(b_dyn.ok && b_dyn.br.by_path_mode == "auto" && b_dyn.br.by_path_blobs == 3 && b_dyn.br.by_path_save_bytes > 0);
        JAGE_CHECK(b_dyn.br.by_path_finding.find("not decided") != std::string::npos &&
                   b_dyn.br.by_path_finding.find("scripts/Game.cs:") != std::string::npos);
    }

    // 7) Valid setting registers no unknown project.json keys; invalid profile or CLI setting fails naming the setting.
    {
        std::string serr;
        JAGE_CHECK(jage::build::set_textures_by_path_setting(p.project, "", jage::core::json::Value("none"), serr));
        JAGE_CHECK(p.project.unknown_keys().empty());
        Built b_cli_bad(p, "tbp-cli-bad", "desktop", "desktop", "../escape");
        JAGE_CHECK(!b_cli_bad.ok && b_cli_bad.error.find("--textures-by-path") != std::string::npos);
        p.project.settings().find("build")->set("textures_by_path", jage::core::json::Value("bogus"));
        JAGE_CHECK(p.project.save(serr));
        Built b_invalid(p, "tbp-invalid");
        JAGE_CHECK(!b_invalid.ok && b_invalid.error.find("build.textures_by_path") != std::string::npos);
    }

    jage::jobs::stop();
}

// Reassigned locals, parameter defaults, fields (set later or non-const), and same-named variables in other methods
// must never be treated as constant texture paths: auto returns "not decided" and ships every by-path blob.
JAGE_TEST(derivedtextures, textures_by_path_auto_doubt_on_reassigned_default_param_field_and_other_method) {
    if (!jage::jobs::started()) jage::jobs::start();

    Project p("derived-tbp-m2");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(p.folder, "scripts")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/a_n.png"), as::encode_png(pattern(64, 1))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/b_n.png"), as::encode_png(pattern(64, 2))));
    JAGE_CHECK(p.reopen());
    set_settings(p, "textures/a_n.png", "{\"role\": \"normal\"}");
    set_settings(p, "textures/b_n.png", "{\"role\": \"normal\"}");

    rn::MaterialAsset m;
    m.shader = "Lit";
    m.textures["_BaseMap"] = "textures/base.png";
    m.textures["_BumpMap"] = "textures/a_n.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(m.to_json())));
    add_material(p, "materials/m2.material.json", "_BumpMap", "textures/b_n.png");
    JAGE_CHECK(p.reopen());

    const std::string script_file = jage::platform::join(p.folder, "scripts/Game.cs");
    const struct Shape { const char* name; const char* code; } shapes[] = {
        {"reassigned-local", R"(
using Jage;
using Jage.Rendering;
public class Game {
    public void Run(Material mat, string? name) {
        string path = "textures/a_n.png";
        if (name != null) path = "textures/" + name + "_n.png";
        mat.SetTexture("_BumpMap", Texture.FromAsset(Assets.FindPath(path)));
    }
}
)"},
        {"param-default", R"(
using Jage;
using Jage.Rendering;
public class Game {
    public Texture? Load(string path = "textures/a_n.png", int unused = 0) => Texture.FromAsset(Assets.FindPath(path));
}
)"},
        {"field-set-later", R"(
using Jage;
using Jage.Rendering;
public class Game {
    string path = "textures/a_n.png";
    public void Choose(string name) { path = "textures/" + name + "_n.png"; }
    public Texture? Load() => Texture.FromAsset(Assets.FindPath(path));
}
)"},
        {"mutable-public-field", R"(
using Jage;
using Jage.Rendering;
public class Game {
    public string path = "textures/a_n.png";
    public Texture? Load() => Texture.FromAsset(Assets.FindPath(path));
}
)"},
        {"same-name-other-method", R"(
using Jage;
using Jage.Rendering;
public class Game {
    public string DefaultPath() {
        const string path = "textures/a_n.png";
        return path;
    }
    public Texture? Load(string path) => Texture.FromAsset(Assets.FindPath(path));
}
)"},
        {"out-reassigned", R"(
using Jage;
using Jage.Rendering;
public class Game {
    void Fill(out string p) { p = "textures/b_n.png"; }
    public Texture? Load() {
        string path = "textures/a_n.png";
        Fill(out path);
        return Texture.FromAsset(Assets.FindPath(path));
    }
}
)"},
    };
    for (const Shape& sh : shapes) {
        JAGE_CHECK(jage::platform::write_text(script_file, sh.code));
        Built b(p, (std::string("tbp-m2-") + sh.name).c_str());
        std::printf("    m2[%s]: finding=\"%s\" blobs=%llu\n", sh.name, b.br.by_path_finding.c_str(), static_cast<unsigned long long>(b.br.by_path_blobs));
        JAGE_CHECK(b.ok && b.br.by_path_mode == "auto" &&
                   b.br.by_path_finding.find("not decided") != std::string::npos &&
                   b.br.by_path_blobs == 2);
        if (b.ok) {
            const as::TextureTableView tv = as::project_texture_table(b.db->root(), *b.db->manifest_snapshot());
            JAGE_CHECK(tv.state == as::TextureTableState::Ready &&
                       tv.table->textures.at("textures/a_n.png").has_by_path &&
                       tv.table->textures.at("textures/b_n.png").has_by_path);
        }
    }

    // Positive control: a true const string keeps only a_n.png and omits b_n.png.
    const std::string cs_const = R"(
using Jage;
using Jage.Rendering;
public class Game {
    const string kPath = "textures/a_n.png";
    public Texture? Load() => Texture.FromAsset(Assets.FindPath(kPath));
}
)";
    JAGE_CHECK(jage::platform::write_text(script_file, cs_const));
    {
        Built b(p, "tbp-m2-const-ok");
        JAGE_CHECK(b.ok && b.br.by_path_mode == "auto" && b.br.by_path_blobs == 1 &&
                   b.br.by_path_finding.find("1 literal") != std::string::npos);
        if (b.ok) {
            const as::TextureTableView tv = as::project_texture_table(b.db->root(), *b.db->manifest_snapshot());
            JAGE_CHECK(tv.state == as::TextureTableState::Ready &&
                       tv.table->textures.at("textures/a_n.png").has_by_path &&
                       !tv.table->textures.at("textures/b_n.png").has_by_path);
        }
    }

    jage::jobs::stop();
}

// A project whose .csproj references code outside the project folder (../../shared) is "not decided" whether
// cache/code is empty or filled, and produces identical cache/textures/derived.json in both builds.
JAGE_TEST(derivedtextures, textures_by_path_auto_external_csproj_reference_is_not_decided_with_or_without_cache) {
    if (!jage::jobs::started()) jage::jobs::start();

    const jage::test::TempDir top("derived-tbp-m3", false);
    const std::string shared_dir = jage::platform::join(top.path(), "shared");
    const std::string game_dir = jage::platform::join(top.path(), "game");
    JAGE_CHECK(jage::platform::create_directories(shared_dir));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(shared_dir, "Shared.csproj"),
                                          "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                          "  <PropertyGroup><TargetFramework>net10.0</TargetFramework><AssemblyName>Shared</AssemblyName></PropertyGroup>\n"
                                          "</Project>\n"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(shared_dir, "Helper.cs"),
                                          "namespace Shared { public static class Helper { public static string Name() => \"a_n\"; } }\n"));

    std::string error;
    jage::scene::Project proj;
    JAGE_CHECK(jage::scene::Project::create(game_dir, "extref", error) && proj.open(game_dir, error));
    const std::string assets = jage::platform::join(game_dir, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "textures")));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "materials")));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(game_dir, "source")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/base.png"), as::encode_png(pattern(64, 0))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/a_n.png"), as::encode_png(pattern(64, 1))));
    rn::MaterialAsset m;
    m.shader = "Lit";
    m.textures["_BaseMap"] = "textures/base.png";
    m.textures["_BumpMap"] = "textures/a_n.png";
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "materials/m.material.json"), jage::core::json::write(m.to_json())));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/ExtRef.csproj"),
                                          "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                          "  <PropertyGroup><AssemblyName>ExtRef</AssemblyName></PropertyGroup>\n"
                                          "  <ItemGroup><ProjectReference Include=\"../../shared/Shared.csproj\" /></ItemGroup>\n"
                                          "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
                                          "</Project>\n"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.cs"),
                                          "public class Game { public static string Tag() => Shared.Helper.Name(); }\n"));
    {
        as::Database db(game_dir);
        JAGE_CHECK(db.open());
        db.scan();
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse("{\"role\": \"normal\"}", v, pe));
        if (const as::ManifestEntry* e = db.manifest().find_path("textures/a_n.png")) if (as::ManifestEntry* me = db.manifest().find(e->id)) me->settings = std::move(v); JAGE_CHECK(db.save()); db.scan(); JAGE_CHECK(db.save());
        const auto rec = db.find_path("materials/m.material.json");
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) {
            jage::scene::Document doc;
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
            jage::core::json::Object mr;
            mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
            doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(doc.save(jage::platform::join(game_dir, "scenes/main"), issues));
        }
    }

    const auto run_build = [&](const char* tag, jage::build::BuildResult& br, std::string& derived_json) -> bool {
        const jage::test::TempDir out_dir(tag, false);
        const std::string runtime = jage::platform::join(out_dir.path(), "runtime");
        const std::string out = jage::platform::join(out_dir.path(), "out");
        if (!make_stub_runtime(runtime, jage::build::host_platform(), "desktop")) return false;
        jage::build::BuildOptions bo;
        bo.project = game_dir;
        bo.platform = jage::build::host_platform();
        bo.out = out;
        bo.runtime = runtime;
        bo.profile = "desktop";
        bo.development = true;
        bo.coreclr = true;
        std::string berr;
        if (!listed_build(bo, br, berr)) { std::printf("    m3[%s] build error: %s\n", tag, berr.c_str()); return false; }
        jage::build::Content content;
        if (!content.open(out, jage::build::SigningKey::development().public_hex(), berr)) return false;
        std::vector<std::uint8_t> bytes;
        if (!content.read("cache/textures/derived.json", bytes, berr)) return false;
        derived_json.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return true;
    };

    // Build 1: cache/code is empty before build_project runs (also compiles C# and fills cache/code).
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(game_dir, "cache/code")));
    jage::build::BuildResult br_empty, br_filled;
    std::string dj_empty, dj_filled;
    JAGE_CHECK(run_build("tbp-m3-empty", br_empty, dj_empty));
    std::printf("    m3[empty]: finding=\"%s\" blobs=%llu\n", br_empty.by_path_finding.c_str(), static_cast<unsigned long long>(br_empty.by_path_blobs));
    JAGE_CHECK(br_empty.by_path_finding.find("not decided") != std::string::npos && br_empty.by_path_blobs == 1);

    // Build 2: cache/code is now populated with compiled inputs.
    JAGE_CHECK(jage::platform::exists(jage::platform::join(game_dir, "cache/code")));
    JAGE_CHECK(run_build("tbp-m3-filled", br_filled, dj_filled));
    std::printf("    m3[filled]: finding=\"%s\" blobs=%llu\n", br_filled.by_path_finding.c_str(), static_cast<unsigned long long>(br_filled.by_path_blobs));
    JAGE_CHECK(br_filled.by_path_finding.find("not decided") != std::string::npos && br_filled.by_path_blobs == 1);
    JAGE_CHECK(!dj_empty.empty() && dj_empty == dj_filled);

    // Also test external <Compile Include="../../shared/Helper.cs" /> without ProjectReference.
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/ExtRef.csproj"),
                                          "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                          "  <PropertyGroup><AssemblyName>ExtRef</AssemblyName></PropertyGroup>\n"
                                          "  <ItemGroup><Compile Include=\"../../shared/Helper.cs\" /></ItemGroup>\n"
                                          "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
                                          "</Project>\n"));
    jage::build::BuildResult br_compile;
    std::string dj_compile;
    JAGE_CHECK(run_build("tbp-m3-compile", br_compile, dj_compile));
    std::printf("    m3[compile]: finding=\"%s\" blobs=%llu\n", br_compile.by_path_finding.c_str(), static_cast<unsigned long long>(br_compile.by_path_blobs));
    JAGE_CHECK(br_compile.by_path_finding.find("not decided") != std::string::npos && br_compile.by_path_blobs == 1);

    jage::jobs::stop();
}

// When a stripped texture has multiple material forms and no by_path entry, impostor baking selects the blob matching
// each material slot instead of arbitrarily reading keys.front().
JAGE_TEST(derivedtextures, impostor_bake_reads_matching_form_when_texture_has_multiple_forms_without_by_path) {
    if (!jage::jobs::started()) jage::jobs::start();

    Project p("derived-impostor-multi");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    // Distinct color vs normal content: R=200, G=128, B=255 -> BC7 preserves color sRGB, BC5 stores RG and reconstructs Z.
    as::Image img;
    img.width = img.height = 64;
    img.pixels.resize(64u * 64u * 4u);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i + 0] = 200;
        img.pixels[i + 1] = 128;
        img.pixels[i + 2] = 20;
        img.pixels[i + 3] = 255;
    }
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/shared.png"), as::encode_png(img)));
    add_material(p, "materials/as_metal.material.json", "_MetallicGlossMap", "textures/shared.png");
    add_material(p, "materials/as_normal.material.json", "_BumpMap", "textures/shared.png");
    JAGE_CHECK(p.reopen());

    Built b(p, "impostor-multi-none", "desktop", "desktop", "none");
    JAGE_CHECK(b.ok);
    if (!b.ok) { jage::jobs::stop(); return; }
    const as::TextureTableView tv = as::project_texture_table(b.db->root(), *b.db->manifest_snapshot());
    JAGE_CHECK(tv.state == as::TextureTableState::Ready);
    if (tv.state == as::TextureTableState::Ready) {
        const auto& te = tv.table->textures.at("textures/shared.png");
        JAGE_CHECK(!te.source && !te.has_by_path && te.keys.size() == 2);

        rn::MaterialAsset mm, mn;
        mm.shader = mn.shader = "Lit";
        mm.textures["_MetallicGlossMap"] = "textures/shared.png";
        mn.textures["_BumpMap"] = "textures/shared.png";

        jage::core::Sha256Stream hm, hn;
        as::ImpostorSurface sm, sn;
        std::vector<std::string> issues;
        std::string err;
        JAGE_CHECK(rn::impostor_surface(mm, rn::bake_texture_loader(*b.db, hm, tv.table.get()), sm, issues, err, rn::bake_import_loader(*b.db, hm)));
        JAGE_CHECK(rn::impostor_surface(mn, rn::bake_texture_loader(*b.db, hn, tv.table.get()), sn, issues, err, rn::bake_import_loader(*b.db, hn)));
        // The metallic slot decodes linear BC7 (blue ~20); the normal slot decodes linear 2ch BC5 (reconstructed Z ~209).
        JAGE_CHECK(sm.metallic_gloss_map.width == 64 && !sm.metallic_gloss_map.srgb && sm.metallic_gloss_map.pixels[2] < 60);
        JAGE_CHECK(sn.normal_map.width == 64 && !sn.normal_map.srgb && sn.normal_map.pixels[2] > 180);
        JAGE_CHECK(hm.finish() != hn.finish());
        // capture_on_device loads materials through add_material_asset with bake_texture_loader; it must set BakeTextureSlot too.
        if (std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-derived-impostor-cap", true)) {
            jage::core::Sha256Stream unused;
            const rn::MaterialTextureLoader raw_load = rn::bake_texture_loader(*b.db, tv.table.get());
            const rn::MaterialTextureImportLoader cap_imp = rn::bake_import_loader(*b.db, unused);
            const auto check_capture_slot = [&](const char* label, const rn::MaterialAsset& mat, bool expect_high_blue) {
                rn::Renderer renderer(*dev);
                std::string rerr;
                JAGE_CHECK(renderer.init(rerr));
                int calls = 0;
                std::uint8_t blue = 128;
                const rn::MaterialTextureLoader wrapped = [&](const std::string& ref, as::Image& img) {
                    ++calls;
                    const bool ok = raw_load(ref, img);
                    if (ok && img.pixels.size() >= 3) blue = img.pixels[2];
                    return ok;
                };
                std::vector<std::string> cap_issues;
                const std::uint32_t idx = rn::add_material_asset(renderer.materials(), renderer.textures(), label, mat, wrapped, cap_issues, {}, cap_imp);
                for (const std::string& iss : cap_issues) std::printf("    cap[%s] issue: %s\n", label, iss.c_str());
                std::printf("    cap[%s]: calls=%d blue=%u issues=%zu\n", label, calls, static_cast<unsigned>(blue), cap_issues.size());
                JAGE_CHECK(idx != 0xFFFFFFFFu && calls == 1 && cap_issues.empty());
                if (expect_high_blue) JAGE_CHECK(blue > 180);
                else JAGE_CHECK(blue < 60);
            };
            check_capture_slot("cap-metal", mm, false);
            check_capture_slot("cap-normal", mn, true);
        }
    }

    jage::jobs::stop();
}

// Strict auto rule (r3): primary constructors, where constraints, tuple assignments, lambda/pattern shadows,
// duplicate consts, variable arguments to Texture.FromAsset, and custom Load wrappers must all report "not decided".
JAGE_TEST(derivedtextures, textures_by_path_auto_r3_strict_const_and_doubt_cases) {
    if (!jage::jobs::started()) jage::jobs::start();

    Project p("derived-tbp-r3-cs");
    JAGE_CHECK(p.ok);
    if (!p.ok) { jage::jobs::stop(); return; }
    const std::string assets = jage::platform::join(p.folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(p.folder, "scripts")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/a_n.png"), as::encode_png(pattern(64, 1))));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/b_n.png"), as::encode_png(pattern(64, 2))));
    JAGE_CHECK(p.reopen());
    set_settings(p, "textures/a_n.png", "{\"role\": \"normal\"}");
    set_settings(p, "textures/b_n.png", "{\"role\": \"normal\"}");
    add_material(p, "materials/m1.material.json", "_BumpMap", "textures/a_n.png");
    add_material(p, "materials/m2.material.json", "_BumpMap", "textures/b_n.png");
    JAGE_CHECK(p.reopen());

    const std::string file_a = jage::platform::join(p.folder, "scripts/A.cs");
    const std::string file_b = jage::platform::join(p.folder, "scripts/B.cs");
    struct Case { const char* name; const char* a; const char* b; };
    const Case cases[] = {
        {"primary-ctor",
         "using Jage; using Jage.Rendering;\n"
         "public class Skin(Material mat) {\n"
         "    public string Normal = \"textures/a_n.png\";\n"
         "    public void Apply() => mat.SetTexture(\"_BumpMap\", Texture.FromAsset(Assets.FindPath(Normal)));\n"
         "}\n",
         "public class Driver { void Set(Skin skin, string name) { skin.Normal = \"textures/\" + name + \"_n.png\"; } }\n"},
        {"generic-where-new",
         "using Jage; using Jage.Rendering;\n"
         "public class Box<T> where T : class, new() {\n"
         "    public string Normal = \"textures/a_n.png\";\n"
         "    public Texture? Load() => Texture.FromAsset(Assets.FindPath(Normal));\n"
         "}\n",
         ""},
        {"tuple-assign",
         "using Jage; using Jage.Rendering;\n"
         "public class Game {\n"
         "    (string, int) Pick(string n) => (\"textures/\" + n + \"_n.png\", 1);\n"
         "    public Texture? Run(string? name) {\n"
         "        string path = \"textures/a_n.png\";\n"
         "        if (name != null) (path, _) = Pick(name);\n"
         "        return Texture.FromAsset(Assets.FindPath(path));\n"
         "    }\n"
         "}\n",
         ""},
        {"lambda-shadow-readonly",
         "using System; using Jage; using Jage.Rendering;\n"
         "public class Game {\n"
         "    readonly string path = \"textures/a_n.png\";\n"
         "    public Func<string, int, Texture?> Make() => (path, i) => Texture.FromAsset(Assets.FindPath(path));\n"
         "}\n",
         ""},
        {"pattern-var-shadow-const",
         "using Jage; using Jage.Rendering;\n"
         "public class Row { public string? Normal; }\n"
         "public class Game {\n"
         "    const string path = \"textures/a_n.png\";\n"
         "    public Texture? Run(Row row) {\n"
         "        if (row.Normal is { } path) return Texture.FromAsset(Assets.FindPath(path));\n"
         "        return null;\n"
         "    }\n"
         "}\n",
         ""},
        {"duplicate-const-across-files",
         "using Jage; using Jage.Rendering;\n"
         "public class A { public const string kTex = \"textures/a_n.png\"; public Texture? Load() => Texture.FromAsset(Assets.FindPath(kTex)); }\n",
         "public class B { public const string kTex = \"textures/b_n.png\"; }\n"},
        {"json-findvar-and-custom-load",
         "using Jage; using Jage.Rendering;\n"
         "public class Skins {\n"
         "    public void Read() { var asset = Assets.FindPath(\"data/skins.json\"); }\n"
         "    public static Texture? Load(AssetRef asset) => Texture.FromAsset(asset);\n"
         "}\n",
         "using Jage; using Jage.Rendering;\n"
         "public class Game {\n"
         "    public Texture? Apply(string name) => Skins.Load(Assets.FindPath(\"textures/\" + name + \"_n.png\"));\n"
         "}\n"},
        {"asset-var-into-from-asset",
         "using Jage; using Jage.Rendering;\n"
         "public class Game {\n"
         "    public Texture? Apply() { var r = Assets.FindPath(\"textures/a_n.png\"); return Texture.FromAsset(r); }\n"
         "}\n",
         ""},
        {"nullable-param-shadow-const",
         "using Jage; using Jage.Rendering;\n"
         "public class Game {\n"
         "    const string kTex = \"textures/a_n.png\";\n"
         "    public Texture? Apply(string? kTex) => kTex != null ? Texture.FromAsset(Assets.FindPath(kTex)) : null;\n"
         "}\n",
         ""},
        {"other-object-member-same-name",
         "using Jage; using Jage.Rendering;\n"
         "public class Defaults { public const string Name = \"textures/a_n.png\"; }\n"
         "public class Game { public Texture? Apply(System.Reflection.MemberInfo info) => Texture.FromAsset(Assets.FindPath(info.Name)); }\n",
         ""},
    };
    for (const Case& c : cases) {
        JAGE_CHECK(jage::platform::write_text(file_a, c.a));
        if (c.b[0] != '\0') JAGE_CHECK(jage::platform::write_text(file_b, c.b));
        else (void)jage::platform::remove_file(file_b);
        Built b(p, (std::string("tbp-r3-") + c.name).c_str());
        std::printf("    r3[%s]: finding=\"%s\" blobs=%llu\n", c.name, b.br.by_path_finding.c_str(), static_cast<unsigned long long>(b.br.by_path_blobs));
        JAGE_CHECK(b.ok && b.br.by_path_mode == "auto" &&
                   b.br.by_path_finding.find("not decided") != std::string::npos &&
                   b.br.by_path_blobs == 2);
    }

    // Positive control: a unique const string never shadowed anywhere is decided (keeps only a_n.png).
    JAGE_CHECK(jage::platform::write_text(file_a,
                                          "using Jage; using Jage.Rendering;\n"
                                          "public class Paths { public const string kUniqueNormal = \"textures/a_n.png\"; }\n"));
    JAGE_CHECK(jage::platform::write_text(file_b,
                                          "using Jage; using Jage.Rendering;\n"
                                          "public class Game { public Texture? Load() => Texture.FromAsset(Assets.FindPath(Paths.kUniqueNormal)); }\n"));
    {
        Built b(p, "tbp-r3-unique-const");
        std::printf("    r3[unique-const]: finding=\"%s\" blobs=%llu\n", b.br.by_path_finding.c_str(), static_cast<unsigned long long>(b.br.by_path_blobs));
        JAGE_CHECK(b.ok && b.br.by_path_mode == "auto" && b.br.by_path_blobs == 1 &&
                   b.br.by_path_finding.find("1 literal") != std::string::npos);
    }

    jage::jobs::stop();
}
