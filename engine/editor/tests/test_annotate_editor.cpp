#include "jage/test/test.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/timing.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/geo/geo.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/components.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/bindings.hpp"
#include "jage/sim/sim.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace ann = jage::player::annotate;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

bool has_native_device() {
    jage::rhi::DeviceDesc dd;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    return dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
}

std::vector<std::uint8_t> make_test_png(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    jage::assets::Image img;
    img.width = w;
    img.height = h;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4u);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        img.pixels[i * 4 + 0] = r;
        img.pixels[i * 4 + 1] = g;
        img.pixels[i * 4 + 2] = b;
        img.pixels[i * 4 + 3] = 255;
    }
    return jage::assets::encode_png(img);
}

bool create_simple_project(const std::string& dir, const std::string& name, std::string& error) {
    if (!jage::scene::Project::create(dir, name, error)) return false;
    jage::scene::Project proj;
    if (!proj.open(dir, error)) return false;
    jage::scene::Document doc;
    jage::scene::Entity& cam = doc.create("Camera", {});
    {
        j::Object tr;
        tr.emplace_back("position", j::Value(j::Array{j::Value(0.0), j::Value(2.0), j::Value(6.0)}));
        cam.components["Transform"] = j::Value(std::move(tr));
        j::Object c;
        c.emplace_back("fov", j::Value(60.0));
        c.emplace_back("clear_flags", j::Value(static_cast<std::int64_t>(2)));
        c.emplace_back("clear_color", j::Value(j::Array{j::Value(0.15), j::Value(0.25), j::Value(0.45), j::Value(1.0)}));
        cam.components["Camera"] = j::Value(std::move(c));
    }
    jage::scene::Entity& box = doc.create("TestCube", {});
    {
        j::Object tr;
        tr.emplace_back("position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)}));
        box.components["Transform"] = j::Value(std::move(tr));
        j::Object mr;
        mr.emplace_back("primitive", j::Value("cube"));
        box.components["MeshRenderer"] = j::Value(std::move(mr));
    }
    std::vector<jage::scene::Issue> issues;
    if (!proj.save_document("main", doc, issues, error)) return false;
    (void)proj.add_document("main", "scene");
    return proj.save(error);
}

bool run_jage_cli(std::initializer_list<std::string> args, p::ProcessResult& res) {
    std::vector<std::string> storage(args);
    std::vector<std::string_view> views;
    views.reserve(storage.size());
    for (const std::string& s : storage) views.emplace_back(s);
    const std::pair<std::string, std::string> env[] = {{"JAGE_BATCH", "1"}};
    return p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, views, res, {}, env);
}

j::Value make_args(std::initializer_list<std::pair<const char*, j::Value>> kv) {
    j::Object o;
    for (const auto& [k, v] : kv) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// The editor without a window, driven as a person drives it: keys, clicks on named elements and the pointer over the Scene view.
struct MarkBench {
    std::unique_ptr<ed::Session> s = std::make_unique<ed::Session>();
    std::unique_ptr<ed::EditorApp> app;
    std::string error;
    explicit MarkBench(const std::string& project, std::uint32_t width = 1280, std::uint32_t height = 800) {
        s->autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(*s, true);
        JAGE_CHECK(app->init(error) && app->open_project(project, error));
        app->set_size(width, height);
        JAGE_CHECK(s->active() != nullptr);
        frames(3);
    }
    ~MarkBench() { app.reset(); s.reset(); }
    MarkBench(const MarkBench&) = delete;
    MarkBench& operator=(const MarkBench&) = delete;

    jage::ui::Document& doc() { return *app->main_window().doc; }
    jage::ui::Element* find(std::string_view name) { return doc().root().find(name); }
    bool on() { return find("viewport-annotate-bar") != nullptr; }
    // The last frame is painted too, as in a window: the Scene view learns its size there.
    void frames(int n) {
        for (int i = 0; i < n; ++i) JAGE_CHECK(app->frame(0.016f) && ed::scene_view(*s).render_now(error));
        std::vector<std::uint8_t> painted;
        JAGE_CHECK(app->screenshot(painted, error) && app->frame(0.016f));
    }
    void key(p::Key k, bool accel = false, bool shift = false) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = k;
#ifdef __APPLE__
        e.mods.super = accel;
#else
        e.mods.control = accel;
#endif
        e.mods.shift = shift;
        app->handle_event(e);
        e.type = p::EventType::KeyUp;
        app->handle_event(e);
        frames(1);
    }
    void type(std::string_view text) {
        for (const char c : text) {
            p::Event e;
            e.type = p::EventType::Text;
            e.codepoint = static_cast<std::uint32_t>(c);
            app->handle_event(e);
        }
        frames(1);
    }
    void send(p::EventType type, float x, float y) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        app->handle_event(e);
        frames(1);
    }
    bool click(std::string_view name) {
        const jage::ui::Element* e = find(name);
        if (e == nullptr) { std::printf("    no %.*s\n", static_cast<int>(name.size()), name.data()); return false; }
        const jage::ui::Rect r = e->box().world;
        if (jage::ui::pick(doc().root(), r.x + r.width / 2, r.y + r.height / 2) == nullptr || r.width < 2) { std::printf("    %.*s is not in sight\n", static_cast<int>(name.size()), name.data()); return false; }
        for (const p::EventType t : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) send(t, r.x + r.width / 2, r.y + r.height / 2);
        frames(1);
        return true;
    }
    jage::ui::Rect canvas() { return find("viewport-canvas")->box().world; }
    void over(p::EventType type, float u, float v) { const jage::ui::Rect c = canvas(); send(type, c.x + u * c.width, c.y + v * c.height); }
    void drag(float u0, float v0, float u1, float v1) {
        over(p::EventType::MouseDown, u0, v0);
        over(p::EventType::MouseMove, (u0 + u1) / 2, (v0 + v1) / 2);
        over(p::EventType::MouseMove, u1, v1);
        over(p::EventType::MouseUp, u1, v1);
    }
    void pin(float u, float v) { over(p::EventType::MouseDown, u, v); over(p::EventType::MouseUp, u, v); }

    struct Picture {
        std::vector<std::uint8_t> rgba;
        std::uint32_t width = 0, height = 0;
        [[nodiscard]] std::array<int, 3> at(float x, float y) const {
            const std::size_t i = (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * 4u;
            return i + 2 < rgba.size() ? std::array<int, 3>{rgba[i], rgba[i + 1], rgba[i + 2]} : std::array<int, 3>{-1, -1, -1};
        }
        [[nodiscard]] std::size_t red_in(const jage::ui::Rect& r) const {
            std::size_t n = 0;
            for (float y = r.y; y < r.y + r.height; ++y) for (float x = r.x; x < r.x + r.width; ++x) { const auto c = at(x, y); if (c[0] > 200 && c[1] < 130 && c[2] < 130) ++n; }
            return n;
        }
    };
    // `file` below JAGE_ANNOTATE_PICTURES keeps the picture for a person to look at.
    Picture picture(const char* file = nullptr) {
        Picture out;
        out.width = app->main_window().width;
        out.height = app->main_window().height;
        JAGE_CHECK(app->screenshot(out.rgba, error));
        if (std::string folder; file != nullptr && p::get_env("JAGE_ANNOTATE_PICTURES", folder) && !folder.empty()) {
            jage::assets::Image image;
            image.width = out.width;
            image.height = out.height;
            image.format = jage::assets::PixelFormat::RGBA8;
            image.pixels = out.rgba;
            JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, file), jage::assets::encode_png(image)));
        }
        return out;
    }
    std::vector<ann::Annotation> saved() {
        std::vector<ann::Annotation> out;
        for (const ann::InboxEntry& e : ann::list_inbox(s->project_folder(), "project")) out.push_back(e.annotation);
        return out;
    }
    // A left draft is read in the background, and the bar tells when it is there.
    void until_the_draft_is_back() {
        for (const jage::test::HangDeadline wait(20); wait.open() && on() && find("vp-ann-notice") != nullptr && find("vp-ann-notice")->text().empty();) frames(1);
    }
    // What the annotation in the making holds, read as a person gets it: saved.
    ann::Annotation save_and_read() {
        const std::size_t before = saved().size();
        JAGE_CHECK(click("vp-ann-save"));
        const std::vector<ann::Annotation> now = saved();
        JAGE_CHECK(now.size() == before + 1);
        for (const ann::Annotation& a : now) if (seen_.insert(a.id).second) return a;
        return {};
    }

private:
    std::set<std::string> seen_;
};

bool near_color(const std::array<int, 3>& c, int r, int g, int b, int within = 24) { return std::abs(c[0] - r) <= within && std::abs(c[1] - g) <= within && std::abs(c[2] - b) <= within; }

}  // namespace

JAGE_TEST(annotate, matcher_ranks_anchors_and_promote_attach_commit_stills_without_mp4) {
    const jage::test::TempDir tmp("editor-ann-match", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "MatchProj", err));
    const std::string root = ann::project_root(tmp.path());

    const auto png1 = make_test_png(32, 32, 200, 50, 50);
    const auto png2 = make_test_png(32, 32, 50, 200, 50);

    ann::Annotation a1;
    a1.project_id = ann::project_id_slug("MatchProj");
    a1.category = "look";
    a1.summary = "Cliff rock seam darkens";
    a1.image.width = 32;
    a1.image.height = 32;
    ann::Pin pin1;
    pin1.number = 1;
    pin1.position = {0.5f, 0.5f};
    pin1.note = "normal seam cliff";
    ann::Pick3D p3;
    p3.hit = true;
    p3.source = "mesh";
    p3.entity_stable_id = "000000004000001a";
    p3.asset_path = "models/rock_04.glb";
    p3.material_path = "materials/cliff.material.json";
    p3.shader_graph = "shaders/cliff.shadergraph.json";
    p3.world_pos = {10.0f, 2.0f, -5.0f};
    pin1.pick_3d = p3;
    a1.pins.push_back(pin1);

    std::string pkg1;
    JAGE_CHECK(ann::write_annotation(root, a1, png1, png2, pkg1, err));
    // Attach a fake clip.mp4 to inbox package to prove promote/attach NEVER copies MP4 into items/.
    const std::vector<std::uint8_t> fake_mp4 = {'f', 't', 'y', 'p', 'm', 'p', '4', '2'};
    JAGE_CHECK(p::write_file(p::join(pkg1, "clip.mp4"), fake_mp4));
    a1.files.clip = "clip.mp4";
    JAGE_CHECK(ann::rewrite_annotation_json(pkg1, a1, err));

    // Promote a1 -> committed item with PNG stills copied and NO clip.mp4 copied.
    ann::Item item1;
    JAGE_CHECK(ann::promote_annotation(tmp.path(), a1.id, "Cliff seam", "EXT-42", "", "2026-12-01T12:00:00Z", item1, err));
    JAGE_CHECK(item1.status == "open" && item1.external_id == "EXT-42");
    JAGE_CHECK(item1.evidence.size() == 1);
    JAGE_CHECK(item1.evidence[0].clip == "inbox/" + a1.id + "/clip.mp4");
    const std::string item_stills_dir = p::join(p::join(p::join(root, "items"), item1.id), a1.id);
    JAGE_CHECK(p::exists(p::join(item_stills_dir, "raw.png")));
    JAGE_CHECK(p::exists(p::join(item_stills_dir, "annotated.png")));
    JAGE_CHECK(!p::exists(p::join(item_stills_dir, "clip.mp4")));

    // Second unrelated item (UI only) to verify anchor ranking.
    ann::Annotation ui_ann;
    ui_ann.project_id = a1.project_id;
    ui_ann.category = "ui";
    ui_ann.summary = "Compass label offset";
    ui_ann.image.width = 32;
    ui_ann.image.height = 32;
    ann::Pin uipin;
    uipin.number = 1;
    uipin.position = {0.2f, 0.2f};
    ann::PickUI pu;
    pu.hit = true;
    pu.document = "ui/hud.uxml";
    pu.selector = "#hud > Label#compass";
    pu.loc_term = "hud.compass";
    uipin.pick_ui = pu;
    ui_ann.pins.push_back(uipin);
    std::string pkg_ui;
    JAGE_CHECK(ann::write_annotation(root, ui_ann, png1, png2, pkg_ui, err));
    ann::Item item_ui;
    JAGE_CHECK(ann::promote_annotation(tmp.path(), ui_ann.id, "Compass offset", "", "", "2026-12-01T12:01:00Z", item_ui, err));

    // Strong match (same entity_stable_id + asset + spatial) -> recommendation == "attach".
    ann::Annotation a2 = a1;
    a2.id.clear();
    a2.summary = "Same cliff rock seam";
    std::string pkg2;
    JAGE_CHECK(ann::write_annotation(root, a2, png1, png2, pkg2, err));
    const std::vector<ann::Item> all_items = ann::list_items(tmp.path(), "all");
    const ann::MatchResult strong = ann::match_inbox(a2, all_items, 5, false);
    JAGE_CHECK(strong.recommendation == "attach");
    JAGE_CHECK(!strong.candidates.empty() && strong.candidates[0].item_id == item1.id);
    JAGE_CHECK(strong.candidates[0].score_bp >= 450u && strong.candidates[0].s_entity == 400u);

    // Medium match (only spatial + category = 250 bp) -> recommendation == "review".
    ann::Annotation a_mid;
    a_mid.id = "ann-mid000000001";
    a_mid.category = "look";
    a_mid.summary = "unrelated wording";
    ann::Pin pmid;
    pmid.number = 1;
    ann::Pick3D p3m;
    p3m.hit = true;
    p3m.world_pos = {11.0f, 2.0f, -5.0f};  // <= 2m -> 120 bp + asset 100 bp + category 50 bp = 270 bp
    p3m.asset_path = "models/rock_04.glb";
    pmid.pick_3d = p3m;
    a_mid.pins.push_back(pmid);
    const ann::MatchResult review = ann::match_inbox(a_mid, all_items, 5, false);
    JAGE_CHECK(review.recommendation == "review" && review.candidates.size() == 1);
    JAGE_CHECK(review.candidates[0].score_bp >= 200u && review.candidates[0].score_bp < 450u);

    // No match -> recommendation == "promote".
    ann::Annotation a_none;
    a_none.id = "ann-none00000001";
    a_none.category = "audio";
    a_none.summary = "reverb crackle";
    const ann::MatchResult none = ann::match_inbox(a_none, all_items, 5, false);
    JAGE_CHECK(none.recommendation == "promote" && none.candidates.empty());

    // Attach a2 to item1, then resolve and reopen preserving external_id.
    ann::Item attached;
    JAGE_CHECK(ann::attach_annotation(tmp.path(), a2.id, item1.id, "2026-12-01T12:05:00Z", attached, err));
    JAGE_CHECK(attached.evidence.size() == 2);
    JAGE_CHECK(p::exists(p::join(p::join(p::join(p::join(root, "items"), item1.id), a2.id), "annotated.png")));

    ann::Item resolved;
    JAGE_CHECK(ann::resolve_item(tmp.path(), item1.id, false, "Fixed normal seam", std::nullopt, "2026-12-01T12:10:00Z", resolved, err));
    JAGE_CHECK(resolved.status == "resolved" && resolved.external_id == "EXT-42" && resolved.resolution == "Fixed normal seam");
    ann::Item reopened;
    JAGE_CHECK(ann::resolve_item(tmp.path(), item1.id, true, "", std::nullopt, "2026-12-01T12:11:00Z", reopened, err));
    JAGE_CHECK(reopened.status == "open" && reopened.external_id == "EXT-42");
}

JAGE_TEST(annotate, cli_and_mcp_roundtrip_and_channel_refusals) {
    const jage::test::TempDir tmp("editor-ann-mcp", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "McpProj", err));
    ed::set_annotate_cli_binary(JAGE_CLI_BINARY);

    // 1. CLI capture without telemetry vs with telemetry (when GPU device is available).
    const bool have_gpu = has_native_device();
    std::string ann_id;
    if (have_gpu) {
        p::ProcessResult r_plain;
        JAGE_CHECK(run_jage_cli({"annotate", "capture", "--project", tmp.path(), "--scene", "main", "--size", "160x90",
                                 "--category", "look", "--summary", "Plain capture", "--json"}, r_plain));
        JAGE_CHECK(r_plain.exit_code == 0);
        j::Value v_plain;
        j::ParseError perr;
        JAGE_CHECK(j::parse(r_plain.stdout_text, v_plain, perr));
        const j::Value* a_plain = v_plain.find("annotation");
        JAGE_CHECK(a_plain != nullptr);
        if (a_plain != nullptr) {
            ann_id = a_plain->find("id")->as_string();
            const j::Value* tel = a_plain->find("telemetry");
            JAGE_CHECK(tel != nullptr && tel->find("pass_times_us")->as_array().empty());
            JAGE_CHECK(tel->find("gpu_frame_ms")->as_double() == 0.0);
        }

        p::ProcessResult r_tel;
        JAGE_CHECK(run_jage_cli({"annotate", "capture", "--project", tmp.path(), "--scene", "main", "--size", "160x90",
                                 "--category", "look", "--summary", "Telemetry capture", "--with-telemetry", "--json"}, r_tel));
        JAGE_CHECK(r_tel.exit_code == 0);
        j::Value v_tel;
        JAGE_CHECK(j::parse(r_tel.stdout_text, v_tel, perr));
        const j::Value* a_tel = v_tel.find("annotation");
        JAGE_CHECK(a_tel != nullptr);
        if (a_tel != nullptr) {
            const j::Value* tel = a_tel->find("telemetry");
            JAGE_CHECK(tel != nullptr && !tel->find("pass_times_us")->as_array().empty());
        }
    } else {
        // Synthetic inbox package when no GPU device is present.
        ann::Annotation a;
        a.project_id = ann::project_id_slug("McpProj");
        a.category = "look";
        a.summary = "Fallback package";
        a.image.width = 32;
        a.image.height = 32;
        std::string pkg;
        const auto png = make_test_png(32, 32, 100, 120, 140);
        JAGE_CHECK(ann::write_annotation(ann::project_root(tmp.path()), a, png, png, pkg, err));
        ann_id = a.id;
    }

    // 2. CLI promote / list / show / match / resolve round-trip.
    p::ProcessResult r_prom;
    JAGE_CHECK(run_jage_cli({"annotate", "promote", ann_id, "--project", tmp.path(), "--title", "MCP item", "--json"}, r_prom));
    JAGE_CHECK(r_prom.exit_code == 0);
    j::Value v_item;
    j::ParseError perr;
    JAGE_CHECK(j::parse(r_prom.stdout_text, v_item, perr));
    const j::Value* item_id_v = v_item.find("id");
    JAGE_CHECK(item_id_v != nullptr && item_id_v->type() == j::Type::String);
    if (item_id_v == nullptr) return;
    const std::string item_id = item_id_v->as_string();
    JAGE_CHECK(item_id.starts_with("item-"));

    p::ProcessResult r_list;
    JAGE_CHECK(run_jage_cli({"annotate", "list", "--project", tmp.path(), "--kind", "all", "--json"}, r_list));
    JAGE_CHECK(r_list.exit_code == 0 && r_list.stdout_text.find(item_id) != std::string::npos);

    p::ProcessResult r_show;
    JAGE_CHECK(run_jage_cli({"annotate", "show", item_id, "--project", tmp.path(), "--json"}, r_show));
    JAGE_CHECK(r_show.exit_code == 0 && r_show.stdout_text.find("MCP item") != std::string::npos);

    p::ProcessResult r_res;
    JAGE_CHECK(run_jage_cli({"annotate", "resolve", item_id, "--project", tmp.path(), "--note", "Done", "--json"}, r_res));
    JAGE_CHECK(r_res.exit_code == 0 && r_res.stdout_text.find("\"resolved\"") != std::string::npos);

    // 3. MCP ToolSurface::Full vs ToolSurface::Channel refusals.
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.path(), err));

    ed::McpServer full_srv(s, ed::ToolSurface::Full);
    ed::McpServer chan_srv(s, ed::ToolSurface::Channel);
    const char* init_req = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})";
    (void)full_srv.handle(init_req);
    (void)chan_srv.handle(init_req);

    // Every Full-class annotate tool is refused on Channel and listed on Full.
    for (const char* tool : {"annotate.capture", "annotate.recapture", "annotate.import"}) {
        const std::string req = std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")") + tool + R"(","arguments":{}}})";
        const std::string rep = chan_srv.handle(req);
        JAGE_CHECK(rep.find("refused on this channel") != std::string::npos);
    }

    // Open-class tools are served on Channel.
    const std::string list_req = R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"annotate.list","arguments":{"kind":"all"}}})";
    const std::string list_rep = chan_srv.handle(list_req);
    JAGE_CHECK(list_rep.find("refused on this channel") == std::string::npos && list_rep.find(item_id) != std::string::npos);

    // Full tools/list exposes all 12 annotate.* commands.
    const std::string tools_list = full_srv.handle(R"({"jsonrpc":"2.0","id":4,"method":"tools/list","params":{}})");
    for (const char* tool : {"annotate.attach", "annotate.capture", "annotate.import", "annotate.jump_camera",
                             "annotate.list", "annotate.match", "annotate.open", "annotate.promote",
                             "annotate.recapture", "annotate.resolve", "annotate.share", "annotate.show"}) {
        JAGE_CHECK(tools_list.find(tool) != std::string::npos);
    }
}

JAGE_TEST(annotate, recapture_reproduces_streamed_world_terrain_cameraless_and_floating_origin) {
    if (!jage::test::require_graphics_device(has_native_device(), "the recapture of a streamed world")) return;
    const jage::test::TempDir tmp("editor-ann-recap", false);
    std::string err;

    // 1. Build a project with a streamed world + streaming.client.world + interest_radius requiring activate_radius >= 2.
    JAGE_CHECK(jage::scene::Project::create(tmp.path(), "StreamRecapProj", err));
    jage::scene::Project proj;
    JAGE_CHECK(proj.open(tmp.path(), err));
    {
        // Create a source scene for world conversion plus a camera-less standalone scene and an additive scene.
        std::vector<jage::scene::Issue> issues;
        jage::scene::Document src;
        jage::scene::Entity& cube = src.create("WorldCube", {});
        {
            j::Object tr;
            tr.emplace_back("position", j::Value(j::Array{j::Value(4.0), j::Value(0.5), j::Value(4.0)}));
            cube.components["Transform"] = j::Value(std::move(tr));
            j::Object mr;
            mr.emplace_back("primitive", j::Value("cube"));
            cube.components["MeshRenderer"] = j::Value(std::move(mr));
        }
        // Authored StreamingSource far away at (500, 0, 500) that recapture MUST strip.
        jage::scene::Entity& far_src = src.create("FarPlayerSource", {});
        {
            j::Object tr;
            tr.emplace_back("position", j::Value(j::Array{j::Value(500.0), j::Value(0.0), j::Value(500.0)}));
            far_src.components["Transform"] = j::Value(std::move(tr));
            j::Object ss;
            ss.emplace_back("activate_radius", j::Value(static_cast<std::int64_t>(1)));
            ss.emplace_back("load_radius", j::Value(static_cast<std::int64_t>(2)));
            far_src.components["StreamingSource"] = j::Value(std::move(ss));
        }
        JAGE_CHECK(proj.save_document("source", src, issues, err));
        (void)proj.add_document("source", "scene");

        // Standalone camera-less scene (NO Camera component!) to prove frame_settings.view guard & r6 M1.
        jage::scene::Document camless;
        jage::scene::Entity& marker = camless.create("CamlessBox", {});
        {
            j::Object tr;
            tr.emplace_back("position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)}));
            marker.components["Transform"] = j::Value(std::move(tr));
            j::Object mr;
            mr.emplace_back("primitive", j::Value("cube"));
            marker.components["MeshRenderer"] = j::Value(std::move(mr));
        }
        JAGE_CHECK(proj.save_document("camless", camless, issues, err));
        (void)proj.add_document("camless", "scene");

        // Configure streaming.client.world = "w" with activate_radius = 2, load_radius = 3, interest_radius = 32.
        j::Object client;
        client.emplace_back("world", j::Value("w"));
        client.emplace_back("activate_radius", j::Value(static_cast<std::int64_t>(2)));
        client.emplace_back("load_radius", j::Value(static_cast<std::int64_t>(3)));
        client.emplace_back("interest_radius", j::Value(32.0));
        j::Object streaming_obj;
        streaming_obj.emplace_back("client", j::Value(std::move(client)));
        proj.settings().set("streaming", j::Value(std::move(streaming_obj)));
        JAGE_CHECK(proj.save(err));

        jage::streaming::ConvertOptions co;
        co.world = "w";
        co.scenes = {"source"};
        co.cell = 32.0;
        co.grid_set = true;
        co.count_x = 4;
        co.count_z = 4;
        jage::streaming::ConvertResult cr;
        JAGE_CHECK(jage::streaming::convert_to_world(proj, co, cr, err));
        JAGE_CHECK(proj.open(tmp.path(), err));
    }

    // 2. Capture WITHOUT --stream and WITHOUT --scene: must resolve streaming.client.world ("w") up front.
    ann::CapturePoseRequest cap_req;
    cap_req.project_folder = tmp.path();
    cap_req.width = 160;
    cap_req.height = 90;
    ann::CameraPose cam;
    cam.eye = {4.0f, 3.0f, 10.0f};
    cam.forward = {0.0f, -0.25f, -0.968f};
    cam.up = {0.0f, 0.968f, -0.25f};
    cam.vfov = 60.0f;
    cap_req.camera = cam;
    cap_req.floating_origin_ecef = {6378137.0, 100.0, 0.0};
    cap_req.category = "look";
    cap_req.summary = "Streamed world pose";

    ann::CapturePoseResult cap_res;
    JAGE_CHECK(ann::render_camera_pose(cap_req, cap_res, err));
    JAGE_CHECK(cap_res.annotation.world.streamed_world == "w");

    // Promote to committed item, delete annotations/inbox/ completely, and recapture by item ID!
    ann::Item item;
    JAGE_CHECK(ann::promote_annotation(tmp.path(), cap_res.annotation.id, "Streamed item", "", "", "2026-12-01T12:00:00Z", item, err));
    const std::string inbox_dir = p::join(ann::project_root(tmp.path()), "inbox");
    JAGE_CHECK(p::remove_directory(inbox_dir));
    JAGE_CHECK(!p::exists(inbox_dir));

    ann::RecaptureRequest rec_req;
    rec_req.project_folder = tmp.path();
    rec_req.id = item.id;
    ann::RecaptureResult rec_res;
    JAGE_CHECK(ann::recapture_annotation(rec_req, rec_res, err));
    JAGE_CHECK(rec_res.compared && rec_res.mean_diff <= 1.0);
    JAGE_CHECK(rec_res.settle_frames < 240u);
    JAGE_CHECK(p::exists(p::join(p::join(p::join(p::join(ann::project_root(tmp.path()), "items"), item.id), cap_res.annotation.id), "after.png")));

    // 3. Standalone camera-less scene capture + recapture on that SAME project (streaming.client.world == "w" must NOT hijack it!).
    ann::CapturePoseRequest camless_req;
    camless_req.project_folder = tmp.path();
    camless_req.scene = "camless";
    camless_req.width = 160;
    camless_req.height = 90;
    ann::CameraPose cl_cam;
    cl_cam.eye = {0.0f, 1.5f, 4.5f};
    cl_cam.forward = {0.0f, -0.3f, -0.954f};
    cl_cam.up = {0.0f, 0.954f, -0.3f};
    cl_cam.vfov = 60.0f;
    camless_req.camera = cl_cam;
    camless_req.category = "look";
    camless_req.summary = "Camera-less standalone scene";
    ann::CapturePoseResult cl_res;
    JAGE_CHECK(ann::render_camera_pose(camless_req, cl_res, err));
    JAGE_CHECK(cl_res.annotation.world.streamed_world.empty());

    // Unchanged recapture -> mean_diff <= 1.0.
    ann::RecaptureRequest cl_rec;
    cl_rec.project_folder = tmp.path();
    cl_rec.id = cl_res.annotation.id;
    ann::RecaptureResult cl_rec_res;
    JAGE_CHECK(ann::recapture_annotation(cl_rec, cl_rec_res, err));
    JAGE_CHECK(cl_rec_res.compared && cl_rec_res.mean_diff <= 1.0);

    // Mutate camless scene: add a physical skybox Environment + Sun so the rendered frame shifts strongly (mean_diff > 5.0).
    {
        const std::string assets_dir = p::join(tmp.path(), "assets");
        JAGE_CHECK(p::create_directories(assets_dir));
        std::string sky_text;
        JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "templates/game/assets/materials/default-sky.skybox.json"), sky_text));
        JAGE_CHECK(p::write_text(p::join(assets_dir, "sky.skybox.json"), sky_text));
        jage::assets::Database db(proj.resolved_root());
        JAGE_CHECK(db.open());
        (void)db.scan();
        (void)db.save_manifest();
        const jage::assets::ManifestEntry* sky_e = db.manifest().find_path("sky.skybox.json");
        JAGE_CHECK(sky_e != nullptr);
        if (sky_e != nullptr) {
            std::vector<jage::scene::Issue> issues;
            jage::scene::Document mutated;
            j::Object eo;
            eo.emplace_back("skybox", j::Value(sky_e->id.str()));
            eo.emplace_back("ambient_mode", j::Value("Skybox"));
            eo.emplace_back("ambient_intensity", j::Value(4.0));
            mutated.singletons()["Environment"] = j::Value(std::move(eo));
            jage::scene::Entity& sun = mutated.create("Sun", {});
            j::Object tr;
            tr.emplace_back("position", j::Value(j::Array{j::Value(0.0), j::Value(10.0), j::Value(0.0)}));
            tr.emplace_back("rotation", j::Value(j::Array{j::Value(-0.366), j::Value(0.540), j::Value(0.281), j::Value(0.704)}));
            tr.emplace_back("scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)}));
            sun.components["Transform"] = j::Value(std::move(tr));
            j::Object lt;
            lt.emplace_back("kind", j::Value("Directional"));
            lt.emplace_back("color", j::Value(j::Array{j::Value(1.0), j::Value(0.95), j::Value(0.88), j::Value(1.0)}));
            lt.emplace_back("intensity", j::Value(100000.0));
            lt.emplace_back("unit", j::Value("Candela"));
            sun.components["Light"] = j::Value(std::move(lt));

            jage::scene::Entity& block = mutated.create("Block", {});
            j::Object btr;
            btr.emplace_back("position", j::Value(j::Array{j::Value(0.0), j::Value(0.5), j::Value(0.0)}));
            btr.emplace_back("rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)}));
            btr.emplace_back("scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)}));
            block.components["Transform"] = j::Value(std::move(btr));
            j::Object comb;
            comb.emplace_back("operation", j::Value("Add"));
            block.components["CsgCombine"] = j::Value(std::move(comb));
            jage::scene::Entity& brush = mutated.create("Box", block.id);
            j::Object br;
            br.emplace_back("shape", j::Value("Box"));
            br.emplace_back("operation", j::Value("Add"));
            br.emplace_back("size", j::Value(j::Array{j::Value(5.0), j::Value(5.0), j::Value(5.0)}));
            brush.components["CsgBrush"] = j::Value(std::move(br));
            JAGE_CHECK(proj.save_document("camless", mutated, issues, err));
        }
    }
    ann::RecaptureResult cl_mut_res;
    JAGE_CHECK(ann::recapture_annotation(cl_rec, cl_mut_res, err));
    JAGE_CHECK(cl_mut_res.compared && cl_mut_res.mean_diff > 5.0);
}

JAGE_TEST(annotate, editor_recapture_runs_in_child_process_leaving_globals_untouched) {
    if (!jage::test::require_graphics_device(has_native_device(), "the recapture in a child process")) return;
    const jage::test::TempDir tmp("editor-ann-child", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "ChildIsoProj", err));
    ed::set_annotate_cli_binary(JAGE_CLI_BINARY);

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.path(), err));

    // Set distinctive process-global state and a live UI document before calling editor commands.
    p::set_application_name("EditorIsolationSentinel");
    const std::string before_data = p::data_path();
    const std::string before_app = p::application_name();
    const std::uint64_t sentinel_doc = jage::scripting::api().ui_document_create(320.0f, 180.0f);
    JAGE_CHECK(sentinel_doc != 0);
    const std::string doc_name = "sentinel/editor.uxml";
    jage::scripting::api().ui_document_set_name(sentinel_doc, doc_name.c_str(), static_cast<std::uint32_t>(doc_name.size()));

    const ed::CommandResult cap = s.run("annotate.capture", make_args({
        {"scene", j::Value("main")}, {"size", j::Value("160x90")}, {"summary", j::Value("Child capture")},
    }));
    JAGE_CHECK(cap.ok);
    const std::string ann_id = cap.ok && cap.value.find("id") != nullptr ? cap.value.find("id")->as_string() : std::string{};
    JAGE_CHECK(!ann_id.empty());

    const ed::CommandResult rec = s.run("annotate.recapture", make_args({{"id", j::Value(ann_id)}}));
    JAGE_CHECK(rec.ok);

    // Globals and live UI document in the editor process must be completely untouched.
    JAGE_CHECK(p::data_path() == before_data);
    JAGE_CHECK(p::application_name() == before_app);
    jage::scripting::api().ui_document_destroy(sentinel_doc);
}

JAGE_TEST(annotate, attached_play_mode_host_handles_f9_and_abi_with_play_ui_pick) {
    if (!jage::test::require_graphics_device(has_native_device(), "the attached Play Mode host")) return;
    const jage::test::TempDir tmp("editor-ann-play", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "AttachedPlayProj", err));

    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0.0f, 2.0f, 6.0f};
    w.get<jage::renderer::Camera>(cam)->fov = 60.0f;

    jage::player::Options o;
    o.window = false;
    o.high_dpi = false;
    o.development = true;
    o.width = 320;
    o.height = 180;
    o.fixed_hz = 60;
    o.splash = jage::player::SplashMode::Off;

    jage::player::Host host(o);
    std::string saved_path;
    host.set_on_annotate_saved([&](const std::string& path) { saved_path = path; });
    JAGE_CHECK(host.attach(w, sim, tmp.path(), nullptr, err));

    // Create a screen UI document at play-window coordinates.
    jage::scripting::bindings::bind_window(0, 320, 180, 1.0f);
    const std::uint64_t doc = jage::scripting::api().ui_document_create(320.0f, 180.0f);
    JAGE_CHECK(doc != 0);
    const std::string dname = "ui/play_hud.uxml";
    jage::scripting::api().ui_document_set_name(doc, dname.c_str(), static_cast<std::uint32_t>(dname.size()));
    const std::string uxml = R"(<VisualElement name="root"><Label name="hud-title" loc="play.title" text="PLAY HUD" /></VisualElement>)";
    const std::string uss = R"(#root { width: 100%; height: 100%; } #hud-title { position: absolute; left: 40px; top: 20px; width: 120px; height: 30px; })";
    JAGE_CHECK(jage::scripting::api().ui_document_load(doc, uxml.c_str(), static_cast<std::uint32_t>(uxml.size())) != 0);
    JAGE_CHECK(jage::scripting::api().ui_document_add_style(doc, uss.c_str(), static_cast<std::uint32_t>(uss.size()), "play_hud.uss", 12) != 0);
    (void)jage::scripting::api().ui_document_sorting_order(doc, 1, 10);

    jage::scripting::bindings::frame(1.0f / 60.0f);
    host.present(1.0f / 60.0f);
    JAGE_CHECK(!host.annotate_overlay_open());

    // Trigger F9 via handle_event -> next present(dt) opens overlay outside any open GPU frame.
    p::Event f9{};
    f9.type = p::EventType::KeyDown;
    f9.window = host.window();
    f9.key = p::Key::F9;
    host.handle_event(f9);
    host.present(1.0f / 60.0f);
    JAGE_CHECK(host.annotate_overlay_open());
    JAGE_CHECK(host.report().play_gpu_waits == 0);

    // Close overlay with F9.
    host.handle_event(f9);
    jage::scripting::bindings::frame(1.0f / 60.0f);
    host.present(1.0f / 60.0f);
    JAGE_CHECK(!host.annotate_overlay_open());

    // Programmatic C++ ABI capture over the UI label at (80/320, 35/180) = (0.25, 0.194).
    const std::string req_json = R"({"category":"ui","summary":"Play HUD pin","pins":[{"position":[0.25,0.194],"note":"HUD label"}]})";
    JAGE_CHECK(jage::scripting::api().annotate_capture(req_json.c_str(), static_cast<std::uint32_t>(req_json.size()), JAGE_ANNOTATE_FLAG_SHARE) == static_cast<std::int32_t>(JAGE_ANNOTATE_OK));
    host.present(1.0f / 60.0f);
    JAGE_CHECK(!saved_path.empty());
    JAGE_CHECK(host.report().play_gpu_waits == 0);

    ann::Annotation saved;
    JAGE_CHECK(ann::read_annotation(saved_path, saved, err));
    JAGE_CHECK(saved.pins.size() == 1 && saved.pins[0].pick_ui.has_value() && saved.pins[0].pick_ui->hit);
    if (!saved.pins.empty() && saved.pins[0].pick_ui.has_value()) {
        JAGE_CHECK(saved.pins[0].pick_ui->document == "ui/play_hud.uxml");
        JAGE_CHECK(saved.pins[0].pick_ui->element_name == "hud-title");
        JAGE_CHECK(saved.pins[0].pick_ui->loc_term == "play.title");
    }

    jage::scripting::api().ui_document_destroy(doc);
}

// An annotation another program writes comes into the open panel while nobody touches the editor.
JAGE_TEST(annotate, an_annotation_another_program_writes_comes_into_the_open_panel) {
    const jage::test::TempDir tmp("editor-ann-foreign", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "ForeignProj", err));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(err) && app.open_project(tmp.path(), err) && app.show_panel("annotations"));
    s.watch_in_background = true;
    JAGE_CHECK(app.frame(1.0f / 60.0f) && app.frame(1.0f / 60.0f));
    ann::Annotation a;
    a.project_id = ann::project_id_slug("ForeignProj");
    a.category = "look";
    a.summary = "Written beside the editor";
    a.image.width = 32;
    a.image.height = 18;
    const auto png = make_test_png(32, 18, 220, 80, 60);
    std::string folder;
    JAGE_CHECK(ann::write_annotation(ann::project_root(tmp.path()), a, png, png, folder, err) && !a.id.empty());
    const auto row = [&] { return app.main_window().doc->root().find("ann-row-" + a.id); };
    const jage::test::HangDeadline wait(60);
    while (row() == nullptr && wait.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
    JAGE_CHECK(row() != nullptr);
}

JAGE_TEST(annotate, annotations_panel_dual_inbox_thumbnails_and_jump_camera) {
    const jage::test::TempDir tmp("editor-ann-panel", false);
    std::string err;
    JAGE_CHECK(create_simple_project(tmp.path(), "PanelProj", err));
    const std::string proj_root = ann::project_root(tmp.path());
    const std::string pkg_root = ann::packaged_root_for_project(tmp.path());

    const auto png_proj = make_test_png(32, 18, 220, 80, 60);
    const auto png_pkg = make_test_png(32, 18, 60, 140, 220);

    // Write one capture in project inbox with specific camera pose.
    ann::Annotation a_proj;
    a_proj.project_id = ann::project_id_slug("PanelProj");
    a_proj.category = "look";
    a_proj.summary = "Project inbox entry";
    a_proj.image.width = 32;
    a_proj.image.height = 18;
    a_proj.camera.eye = {12.5f, 4.25f, -9.0f};
    a_proj.camera.forward = {0.0f, 0.0f, -1.0f};
    a_proj.camera.up = {0.0f, 1.0f, 0.0f};
    a_proj.camera.vfov = 55.0f;
    std::string pdir1;
    JAGE_CHECK(ann::write_annotation(proj_root, a_proj, png_proj, png_proj, pdir1, err));

    // Write one capture in packaged inbox.
    ann::Annotation a_pkg;
    a_pkg.project_id = a_proj.project_id;
    a_pkg.category = "ui";
    a_pkg.summary = "Packaged inbox entry";
    a_pkg.image.width = 32;
    a_pkg.image.height = 18;
    std::string pdir2;
    JAGE_CHECK(ann::write_annotation(pkg_root, a_pkg, png_pkg, png_pkg, pdir2, err));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(err));
    JAGE_CHECK(app.open_project(tmp.path(), err));
    JAGE_CHECK(app.show_panel("annotations"));
    JAGE_CHECK(app.frame(1.0f / 60.0f));

    // Panel renders both project and packaged rows.
    jage::ui::Document& doc = *app.main_window().doc;
    JAGE_CHECK(doc.root().find("ann-row-" + a_proj.id) != nullptr);
    JAGE_CHECK(doc.root().find("ann-row-" + a_pkg.id) != nullptr);

    // EditorImageProvider resolves both annotation: and annotation-packaged: thumbnails.
    ed::EditorImageProvider provider(s);
    jage::ui::TextureRef t1, t2;
    JAGE_CHECK(provider.resolve("annotation:inbox/" + a_proj.id + "/annotated.png", t1, nullptr) && t1.key != 0);
    JAGE_CHECK(provider.resolve("annotation-packaged:inbox/" + a_pkg.id + "/annotated.png", t2, nullptr) && t2.key != 0);

    // Import packaged entry, promote project entry, and Jump to Camera.
    JAGE_CHECK(s.run("annotate.import", make_args({{"packaged", j::Value(true)}})).ok);
    const ed::CommandResult prom = s.run("annotate.promote", make_args({{"id", j::Value(a_proj.id)}, {"title", j::Value("Panel item")}}));
    JAGE_CHECK(prom.ok);
    const j::Value* pid = prom.value.find("id");
    JAGE_CHECK(pid != nullptr && pid->type() == j::Type::String);
    if (pid == nullptr) return;
    const std::string item_id = pid->as_string();
    JAGE_CHECK(s.run("annotate.jump_camera", make_args({{"id", j::Value(item_id)}})).ok);
    JAGE_CHECK(std::fabs(s.camera.x - 12.5f) < 1e-3f && std::fabs(s.camera.y - 4.25f) < 1e-3f && std::fabs(s.camera.z + 9.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(s.camera.fov - 55.0f) < 1e-3f);

    // Clean up packaged inbox dir we created under user data.
    (void)p::remove_directory(pkg_root);
}

// F9, a second click on the button, Escape and another scene leave the marks as a draft, which comes back with its picture and camera.
JAGE_TEST(annotate, leaving_the_mode_keeps_the_marks_until_they_are_discarded) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-draft", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "DraftProj", error));
    MarkBench b(tmp.path(), 2560, 1200);  // wide enough for the toolbar's button
    const auto leave = [&](const char* how) {
        if (std::string_view(how) == "F9") b.key(p::Key::F9);
        else if (std::string_view(how) == "Escape") b.key(p::Key::Escape);
        else if (std::string_view(how) == "button") JAGE_CHECK(b.click("viewport-annotate"));
        else JAGE_CHECK(b.click("vp-ann-cancel"));
        b.frames(2);
        JAGE_CHECK(!b.on());
    };
    for (const char* how : {"F9", "button", "Escape", "Close"}) {
        b.key(p::Key::F9);
        JAGE_CHECK(b.on());
        const float eye = b.s->camera.x;
        b.pin(0.4f, 0.4f);
        b.pin(0.6f, 0.6f);
        leave(how);
        JAGE_CHECK(b.s->run("view.camera", make_args({{"x", j::Value(40.0)}})).ok);
        b.frames(2);
        b.key(p::Key::F9);
        const bool same_view = std::abs(b.s->camera.x - eye) < 1e-4f;
        const ann::Annotation a = b.save_and_read();
        std::printf("    left by %s: %zu pins came back, camera %s\n", how, a.pins.size(), same_view ? "too" : "not");
        JAGE_CHECK(a.pins.size() == 2 && same_view && std::abs(a.camera.eye[0] - eye) < 1e-4f);
    }
    // another scene opened in between
    b.key(p::Key::F9);
    b.pin(0.5f, 0.5f);
    leave("F9");
    JAGE_CHECK(b.s->run("scene.new", make_args({{"name", j::Value("other")}})).ok);
    b.frames(2);
    b.key(p::Key::F9);
    const ann::Annotation a = b.save_and_read();
    std::printf("    after another scene: %zu pins, of scene %s\n", a.pins.size(), a.world.scene.c_str());
    JAGE_CHECK(a.pins.size() == 1 && a.world.scene == "main");
    // only Discard throws away, and undo brings that back
    b.key(p::Key::F9);
    b.pin(0.5f, 0.5f);
    b.pin(0.7f, 0.5f);
    JAGE_CHECK(b.click("vp-ann-discard"));
    b.key(p::Key::Z, true);
    JAGE_CHECK(b.save_and_read().pins.size() == 2);
}

JAGE_TEST(annotate, a_draft_survives_the_editor_that_ends) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-survive", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "SurviveProj", error));
    {
        MarkBench b(tmp.path());
        b.key(p::Key::F9);
        b.pin(0.3f, 0.6f);
        b.type("left behind");
        b.frames(2);
    }
    MarkBench b(tmp.path());
    b.key(p::Key::F9);
    b.until_the_draft_is_back();
    const ann::Annotation a = b.save_and_read();
    JAGE_CHECK(a.pins.size() == 1 && a.pins.front().note == "left behind");
    if (a.pins.size() == 1) JAGE_CHECK(std::abs(a.pins.front().position[0] - 0.3f) < 0.01f);
    // once saved it is no draft any more
    b.key(p::Key::F9);
    b.frames(20);
    JAGE_CHECK(b.save_and_read().pins.empty());
}

JAGE_TEST(annotate, a_draft_stays_in_the_project_it_was_made_in) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir one("editor-ann-project-a", false), two("editor-ann-project-b", false);
    std::string error;
    JAGE_CHECK(create_simple_project(one.path(), "ProjectOne", error) && create_simple_project(two.path(), "ProjectTwo", error));
    for (const bool open_at_the_change : {false, true}) {
        MarkBench b(one.path());
        b.key(p::Key::F9);
        b.pin(0.3f, 0.6f);
        b.type("of project one");
        if (!open_at_the_change) b.key(p::Key::F9);
        JAGE_CHECK(b.app->open_project(two.path(), b.error));
        b.frames(3);
        JAGE_CHECK(!b.on());
        b.key(p::Key::F9);
        b.frames(20);
        const ann::Annotation other = b.save_and_read();
        std::printf("    in the other project: %zu pins, project %s\n", other.pins.size(), other.project_id.c_str());
        JAGE_CHECK(other.pins.empty() && other.project_id == ann::project_id_slug("ProjectTwo"));
        JAGE_CHECK(b.app->open_project(one.path(), b.error));
        b.frames(3);
        JAGE_CHECK(b.saved().size() == (open_at_the_change ? 1u : 0u));
        b.key(p::Key::F9);
        b.until_the_draft_is_back();
        const ann::Annotation own = b.save_and_read();
        JAGE_CHECK(own.pins.size() == 1 && own.pins.front().note == "of project one" && own.project_id == ann::project_id_slug("ProjectOne"));
    }
}

JAGE_TEST(annotate, a_draft_that_cannot_be_read_stays_on_the_disk_and_is_named) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-unread", false);
    std::string error, text;
    JAGE_CHECK(create_simple_project(tmp.path(), "UnreadProj", error));
    {
        MarkBench b(tmp.path());
        b.key(p::Key::F9);
        b.pin(0.3f, 0.6f);
        b.type("left behind");
        b.frames(2);
    }
    const std::string root = tmp.child("cache/recovery/annotation");
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(root, left) && left.size() == 1);
    if (left.size() != 1) return;
    // one whose picture is away, one of a newer version, one cut short, one that is no draft at all
    const std::string own = p::join(root, left.front().name), later = p::join(root, "2-1"), broken = p::join(root, "3-1"), none = p::join(root, "1-1"), away = tmp.child("away.png");
    std::string picture;
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(own, files));
    for (const p::FileInfo& f : files) if (f.name.ends_with(".png")) picture = p::join(own, f.name);
    JAGE_CHECK(p::read_text(p::join(own, "draft.json"), text));
    const std::size_t at = text.find("\"version\"");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    const std::size_t digit = text.find_first_of("0123456789", at + 9);
    JAGE_CHECK(p::create_directories(later) && p::write_text(p::join(later, "draft.json"), text.substr(0, digit) + "99" + text.substr(text.find_first_not_of("0123456789", digit))));
    JAGE_CHECK(p::create_directories(broken) && p::write_text(p::join(broken, "draft.json"), text.substr(0, text.size() / 2)));
    JAGE_CHECK(p::create_directories(none) && p::write_text(p::join(none, "lock"), ""));
    JAGE_CHECK(p::replace_file(picture, away));

    MarkBench b(tmp.path());
    b.s->install_console_sink();
    b.key(p::Key::F9);
    for (const jage::test::HangDeadline wait(60); wait.open() && p::exists(none);) b.frames(1);
    JAGE_CHECK(!p::exists(none));
    for (const std::string& folder : {own, later, broken}) {
        const bool named = std::ranges::any_of(b.s->console(), [&](const ed::ConsoleEntry& e) { return e.severity == jage::core::Severity::Warning && e.message.find(p::file_name(folder)) != std::string::npos; });
        std::printf("    %s: %s, %s\n", std::string(p::file_name(folder)).c_str(), p::exists(p::join(folder, "draft.json")) ? "stays" : "gone", named ? "named" : "not named");
        JAGE_CHECK(p::exists(p::join(folder, "draft.json")) && named);
    }
    // with its picture back it is a draft again
    b.key(p::Key::F9);
    JAGE_CHECK(p::replace_file(away, picture));
    b.key(p::Key::F9);
    b.until_the_draft_is_back();
    const ann::Annotation a = b.save_and_read();
    JAGE_CHECK(a.pins.size() == 1 && a.pins.front().note == "left behind");
}

JAGE_TEST(annotate, a_mark_set_before_the_left_draft_was_read_costs_neither) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-fast", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "FastProj", error));
    {
        MarkBench b(tmp.path());
        b.key(p::Key::F9);
        b.pin(0.3f, 0.6f);
        b.type("left behind");
        b.frames(2);
    }
    {
        MarkBench b(tmp.path());
        JAGE_CHECK(ed::viewport_annotate_open(*b.s, error));
        ed::ViewportAnnotateState& st = ed::viewport_annotate_state(*b.s);
        (void)st.desk.draft.marks.press(0.7f, 0.2f, 1000, 1000, {});
        (void)st.desk.draft.marks.release(0.7f, 0.2f, 1000, 1000, {});
        b.frames(20);
        JAGE_CHECK(st.desk.draft.marks.pins().size() == 1);
    }
    MarkBench b(tmp.path());
    std::vector<std::string> back;
    for (int i = 0; i < 2; ++i) {
        b.key(p::Key::F9);
        b.until_the_draft_is_back();
        const ann::Annotation a = b.save_and_read();
        std::printf("    draft %d: %zu pins, \"%s\"\n", i + 1, a.pins.size(), a.pins.empty() ? "" : a.pins.front().note.c_str());
        JAGE_CHECK(a.pins.size() == 1);
        if (!a.pins.empty()) back.push_back(a.pins.front().note);
    }
    JAGE_CHECK((back == std::vector<std::string>{"", "left behind"}));
}

JAGE_TEST(annotate, a_pin_takes_no_object_of_a_scene_its_picture_does_not_show) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-scene", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "SceneProj", error));
    MarkBench b(tmp.path());
    const auto cube = [&] {
        JAGE_CHECK(b.s->run("object.create", make_args({{"kind", j::Value("cube")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}})).ok);
        b.frames(3);
    };
    cube();
    b.key(p::Key::F9);
    b.pin(0.5f, 0.5f);
    b.key(p::Key::F9);
    JAGE_CHECK(b.s->run("scene.new", make_args({{"name", j::Value("other")}})).ok);
    cube();
    b.key(p::Key::F9);
    // the picture's own scene comes to the front for its pin, and once it is closed a pin takes nothing
    JAGE_CHECK(b.s->active()->name == "main" && b.s->run("scene.activate", make_args({{"name", j::Value("other")}})).ok);
    b.frames(2);
    b.pin(0.5f, 0.44f);
    JAGE_CHECK(b.s->active()->name == "main" && b.s->run("scene.close", make_args({{"name", j::Value("main")}, {"discard", j::Value(true)}})).ok);
    b.frames(2);
    b.pin(0.5f, 0.56f);
    const ann::Annotation a = b.save_and_read();
    const auto picked = [&](std::size_t i) { return i < a.pins.size() && a.pins[i].pick_3d.has_value() && a.pins[i].pick_3d->hit; };
    std::printf("    the picture of %s: the first pin has %s, the one set over another scene %s, the one after the scene closed %s\n", a.world.scene.c_str(), picked(0) ? "an object" : "none", picked(1) ? a.pins[1].pick_3d->scene.c_str() : "none", picked(2) ? "one" : "none");
    JAGE_CHECK(a.pins.size() == 3 && a.world.scene == "main" && picked(0) && picked(1) && a.pins[1].pick_3d->scene == "main" && !picked(2));
    // over a picture of the scene that is open it has the cube
    b.key(p::Key::F9);
    b.pin(0.5f, 0.44f);
    const ann::Annotation same = b.save_and_read();
    JAGE_CHECK(same.world.scene == "other" && same.pins.size() == 1 && same.pins.front().pick_3d.has_value());
}

namespace {
// The Scene view's draft of a session, and a disk that counts as full with a folder at the draft's name, so its write fails.
struct DraftOnDisk {
    ed::Session& s;
    const std::string folder = p::resolved_path(s.project_folder());  // the spelling a message names
    const std::string root = p::join(folder, "cache/recovery/annotation"), aside = p::join(folder, "aside.json");
    std::string file;

    explicit DraftOnDisk(ed::Session& of) : s(of) {}
    void pin(float u) {
        jage::player::annotate::Marks& marks = ed::viewport_annotate_state(s).desk.draft.marks;
        (void)marks.press(u, 0.5f, 1000, 1000, {});
        (void)marks.release(u, 0.5f, 1000, 1000, {});
        ed::viewport_annotate_tick(s, 0.016f);
    }
    [[nodiscard]] std::size_t pins() { return ed::viewport_annotate_state(s).desk.draft.marks.pins().size(); }
    void fill() {
        std::vector<p::FileInfo> own;
        for (const jage::test::HangDeadline wait(20); wait.open() && (file.empty() || !p::exists(file)); p::sleep_ns(1'000'000))
            if (p::list_directory(root, own) && own.size() == 1) file = p::join(p::join(root, own.front().name), "draft.json");
        JAGE_CHECK(!file.empty() && p::replace_file(file, aside) && p::create_directories(file) && p::write_text(p::join(file, "taken"), "x"));
        p::detail::set_free_disk_bytes(300'000);
    }
    void free_again() {
        p::detail::set_free_disk_bytes(-1);
        JAGE_CHECK(p::remove_directory(file));
    }
    // The draft an ended project left comes back into the open mode.
    void until_back(std::size_t count) {
        for (const jage::test::HangDeadline wait(20); wait.open() && pins() == 0; p::sleep_ns(1'000'000)) ed::viewport_annotate_tick(s, 0.016f);
        JAGE_CHECK(pins() == count);
    }
};
}  // namespace

JAGE_TEST(annotate, a_draft_a_full_disk_refuses_lets_no_other_project_open) {
    const jage::test::TempDir tmp("editor-ann-full-open", false);
    const std::string one = tmp.child("one"), two = tmp.child("two");
    std::string error;
    JAGE_CHECK(create_simple_project(one, "One", error) && create_simple_project(two, "Two", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(one, error) && s.open_scene("main", error) != nullptr && ed::viewport_annotate_open(s, error));
    DraftOnDisk d(s);
    d.pin(0.25f);
    d.fill();
    d.pin(0.75f);
    JAGE_CHECK(s.unsaved_in(ed::UnsavedScope::Project, {}).empty());
    const auto refused = [&](const char* how, bool ok, const std::string& why) {
        std::printf("    %s: %s, %s\n", how, ok ? "opened" : "refused", why.c_str());
        return !ok && why.find(d.file + ": its disk is full, 0.3 MB free") != std::string::npos && s.has_project() && s.project()->name() == "One" && d.pins() == 2;
    };
    const j::Value to_two = make_args({{"folder", j::Value(two)}});
    const ed::CommandResult asked = s.run("project.open", to_two);
    JAGE_CHECK(refused("project.open", asked.ok, asked.error));
    // no command asks for it: a project that opens anew after its rename, or after its update
    const bool opened = s.open_project_beside(two, error);
    JAGE_CHECK(refused("an opening of the editor's own", opened, error));
    d.free_again();
    JAGE_CHECK(s.run("project.open", to_two).ok && s.project()->name() == "Two" && d.pins() == 0);
    JAGE_CHECK(s.run("project.open", make_args({{"folder", j::Value(one)}})).ok && s.open_scene("main", error) != nullptr && ed::viewport_annotate_open(s, error));
    d.until_back(2);
}

JAGE_TEST(annotate, a_draft_a_full_disk_refuses_keeps_its_project_open_and_names_the_file) {
    const jage::test::TempDir tmp("editor-ann-full", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "FullProj", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
    s.install_console_sink();
    DraftOnDisk d(s);
    const auto told = [&](std::string_view text) { return std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.severity == jage::core::Severity::Error && e.subsystem == "annotate" && e.message.find(d.file) != std::string::npos && e.message.find(text) != std::string::npos; }); };
    JAGE_CHECK(ed::viewport_annotate_open(s, error));
    d.pin(0.25f);
    d.fill();
    d.pin(0.75f);
    const ed::CommandResult closed = s.run("project.close", make_args({{"discard", j::Value(true)}}));
    std::printf("    project.close: %s, %s\n", closed.ok ? "closed" : "refused", closed.error.c_str());
    JAGE_CHECK(!closed.ok && closed.error.find(d.file + ": its disk is full, 0.3 MB free") != std::string::npos && s.has_project() && d.pins() == 2);
    // with room again it closes, and the draft waits whole
    d.free_again();
    JAGE_CHECK(s.run("project.close", make_args({{"discard", j::Value(true)}})).ok && !s.has_project());
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr && ed::viewport_annotate_open(s, error));
    d.until_back(2);
    // an editor that ends without asking says what is lost
    const std::string before = std::exchange(d.file, {});
    for (const jage::test::HangDeadline wait(20); wait.open() && d.file.empty(); p::sleep_ns(1'000'000)) {
        std::vector<p::FileInfo> own;
        ed::viewport_annotate_tick(s, 0.016f);
        if (!p::list_directory(d.root, own) || own.size() != 1) continue;
        if (const std::string at = p::join(p::join(d.root, own.front().name), "draft.json"); at != before && p::exists(at)) d.file = at;
    }
    s.clear_console();
    d.fill();
    d.pin(0.5f);
    s.close_project();
    std::printf("    the end: %s\n", s.console().empty() ? "nothing said" : s.console().back().message.c_str());
    JAGE_CHECK(told("its disk is full, 0.3 MB free") && told("lost"));
    d.free_again();
    jage::core::set_diagnostic_sink(nullptr, nullptr);
}

JAGE_TEST(annotate, a_draft_goes_to_the_scene_it_was_drawn_in) {
    const jage::test::TempDir tmp("editor-ann-two-scenes", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "TwoScenes", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr && s.run("scene.new", make_args({{"name", j::Value("other")}})).ok);
    JAGE_CHECK(s.document("main") != nullptr && s.document("other") != nullptr);
    const auto tick = [&](int n) { for (int i = 0; i < n; ++i) ed::viewport_annotate_tick(s, 0.016f); };
    const auto pin = [&] {
        jage::player::annotate::Marks& marks = ed::viewport_annotate_state(s).desk.draft.marks;
        (void)marks.press(0.5f, 0.5f, 1000, 1000, {});
        (void)marks.release(0.5f, 0.5f, 1000, 1000, {});
        tick(1);
    };
    const auto saved_scene = [&]() -> std::string {
        const ed::CommandResult r = s.run("annotate.save");
        const j::Value* at = r.value.find("package");
        ann::Annotation a;
        return r.ok && at != nullptr && ann::read_annotation(at->as_string(), a, error) && a.pins.size() == 1 && a.world.scenes == std::vector<std::string>{a.world.scene} ? a.world.scene : "nothing";
    };
    // the mode is open and has no mark yet when the other scene comes to the front
    JAGE_CHECK(s.active()->name == "other" && ed::viewport_annotate_open(s, error));
    s.set_active("main");
    tick(2);
    pin();
    const std::string first = saved_scene();
    // a draft of main is opened again while the other scene is in front, which keeps its camera
    JAGE_CHECK(ed::viewport_annotate_open(s, error));
    s.camera.x = 11.0f;
    ed::viewport_annotate_state(s).camera = s.camera;
    pin();
    ed::viewport_annotate_close(s);
    s.set_active("other");
    s.camera.x = 33.0f;
    JAGE_CHECK(ed::viewport_annotate_open(s, error));
    const std::string front = s.active()->name;
    const float shown = s.camera.x;
    const std::string second = saved_scene();
    s.set_active("other");
    std::printf("    drawn over main: saved for %s; opened again: %s in front, its camera at %.0f, saved for %s, the other scene's camera at %.0f\n", first.c_str(), front.c_str(), static_cast<double>(shown), second.c_str(), static_cast<double>(s.camera.x));
    JAGE_CHECK(first == "main" && front == "main" && shown == 11.0f && second == "main" && s.camera.x == 33.0f);
}

JAGE_TEST(annotate, a_draft_of_the_running_game_survives_its_host) {
    if (!has_native_device() || !jage::player::annotate_overlay_built()) return;
    const jage::test::TempDir tmp("editor-ann-game", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "GameDraftProj", error));
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0.0f, 2.0f, 6.0f};
    jage::player::Options o;
    o.window = false;
    o.high_dpi = false;
    o.development = true;
    o.width = 640;
    o.height = 360;
    o.fixed_hz = 60;
    o.splash = jage::player::SplashMode::Off;
    const auto send = [](jage::player::Host& host, p::EventType type, float x, float y, p::Key key = p::Key::Unknown) {
        p::Event e{};
        e.type = type;
        e.window = host.window();
        e.key = key;
        e.x = x;
        e.y = y;
        host.handle_event(e);
        host.present(1.0f / 60.0f);
    };
    // the host ends with the overlay open, or closed again
    for (const bool closed : {false, true}) {
        {
            jage::player::Host host(o);
            JAGE_CHECK(host.attach(w, sim, tmp.path(), nullptr, error));
            host.present(1.0f / 60.0f);
            send(host, p::EventType::KeyDown, 0, 0, p::Key::F9);
            JAGE_CHECK(host.annotate_overlay_open());
            for (const p::EventType t : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) send(host, t, 160.0f, 270.0f);
            JAGE_CHECK(host.annotate_draft_pins().size() == 1);
            if (closed) send(host, p::EventType::KeyDown, 0, 0, p::Key::F9);
        }
        jage::player::Host host(o);
        std::string folder;
        host.set_on_annotate_saved([&](const std::string& at) { folder = at; });
        JAGE_CHECK(host.attach(w, sim, tmp.path(), nullptr, error));
        host.present(1.0f / 60.0f);
        send(host, p::EventType::KeyDown, 0, 0, p::Key::F9);
        for (const jage::test::HangDeadline wait(20); wait.open() && host.annotate_draft_pins().empty();) host.present(1.0f / 60.0f);
        const std::vector<std::array<float, 2>> pins = host.annotate_draft_pins();
        std::printf("    the host ended with the overlay %s: %zu pins came back\n", closed ? "closed" : "open", pins.size());
        JAGE_CHECK(pins.size() == 1 && std::abs(pins.front()[0] - 0.25f) < 0.01f && std::abs(pins.front()[1] - 0.75f) < 0.01f);
        p::Event save{};
        save.type = p::EventType::KeyDown;
        save.window = host.window();
        save.key = p::Key::Enter;
        save.mods.control = true;
        host.handle_event(save);
        host.present(1.0f / 60.0f);
        ann::Annotation a;
        JAGE_CHECK(!folder.empty() && ann::read_annotation(folder, a, error) && a.pins.size() == 1);
    }
    // a saved one does not come back
    jage::player::Host host(o);
    JAGE_CHECK(host.attach(w, sim, tmp.path(), nullptr, error));
    host.present(1.0f / 60.0f);
    send(host, p::EventType::KeyDown, 0, 0, p::Key::F9);
    for (int i = 0; i < 30; ++i) host.present(1.0f / 60.0f);
    JAGE_CHECK(host.annotate_overlay_open() && host.annotate_draft_pins().empty());
}

JAGE_TEST(annotate, undo_in_the_mode_takes_marks_back_and_never_the_scene) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-undo", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "UndoProj", error));
    MarkBench b(tmp.path());
    JAGE_CHECK(b.s->run("entity.create", make_args({{"name", j::Value("Kept")}})).ok);
    const std::size_t entities = b.s->active()->doc->all().size();
    const auto scene_stands = [&] { return b.s->active()->doc->all().size() == entities; };
    b.key(p::Key::F9);
    b.pin(0.3f, 0.3f);
    b.pin(0.6f, 0.3f);
    b.key(p::Key::Z, true);
    JAGE_CHECK(scene_stands());
    b.key(p::Key::Z, true);
    b.key(p::Key::Z, true);  // nothing left: still not the scene's
    JAGE_CHECK(b.click("toolbar-undo"));
    std::printf("    %zu of %zu entities after four undos in the mode\n", b.s->active()->doc->all().size(), entities);
    JAGE_CHECK(scene_stands());
    b.key(p::Key::Z, true, true);
    JAGE_CHECK(scene_stands());
    JAGE_CHECK(b.save_and_read().pins.size() == 1);
    // out of the mode the scene's undo works again
    b.key(p::Key::Z, true);
    JAGE_CHECK(b.s->active()->doc->all().size() == entities - 1);
}

JAGE_TEST(annotate, a_stroke_shows_while_it_is_drawn) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-live", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "LiveProj", error));
    MarkBench b(tmp.path());
    b.key(p::Key::F9);
    b.frames(2);
    for (const char* tool : {"vp-ann-arrow", "vp-ann-rect", "vp-ann-freehand"}) {
        JAGE_CHECK(b.click(tool));
        const jage::ui::Rect c = b.canvas();
        const std::size_t before = b.picture().red_in(c);
        b.over(p::EventType::MouseDown, 0.2f, 0.2f);
        b.over(p::EventType::MouseMove, 0.3f, 0.3f);
        b.over(p::EventType::MouseMove, 0.4f, 0.4f);
        const std::size_t live = b.picture(tool == std::string_view("vp-ann-arrow") ? "stroke-while-drawn.png" : nullptr).red_in(c);
        b.over(p::EventType::MouseUp, 0.4f, 0.4f);
        std::printf("    %s: %zu red pixels before, %zu with the button down\n", tool, before, live);
        JAGE_CHECK(live > before + 100);
        b.key(p::Key::Z, true);
    }
}

JAGE_TEST(annotate, a_click_selects_a_mark_a_drag_moves_it_and_backspace_deletes_it) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-select", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "SelectProj", error));
    MarkBench b(tmp.path());
    JAGE_CHECK(b.s->run("entity.create", make_args({{"name", j::Value("Selected")}})).ok);
    const std::size_t entities = b.s->active()->doc->all().size();
    b.key(p::Key::F9);
    b.frames(2);
    b.pin(0.2f, 0.2f);
    b.pin(0.5f, 0.2f);
    b.drag(0.2f, 0.2f, 0.3f, 0.5f);  // the first pin
    b.key(p::Key::Escape);           // the note field had the keys
    b.key(p::Key::F9);
    b.pin(0.5f, 0.2f);
    b.key(p::Key::Backspace);
    JAGE_CHECK(b.s->active()->doc->all().size() == entities);
    b.key(p::Key::D3);  // the rectangle by its key
    b.drag(0.6f, 0.6f, 0.8f, 0.8f);
    JAGE_CHECK(b.click("vp-ann-note"));
    b.type("review rectangle");
    b.drag(0.6f, 0.7f, 0.5f, 0.7f);  // its left side takes it along
    const ann::Annotation a = b.save_and_read();
    std::printf("    %zu pins and %zu strokes left\n", a.pins.size(), a.strokes.size());
    JAGE_CHECK(a.pins.size() == 1 && a.strokes.size() == 1);
    if (a.pins.size() != 1 || a.strokes.size() != 1) return;
    std::printf("    the pin at (%.3f, %.3f), a %s from (%.3f, %.3f) to (%.3f, %.3f)\n", static_cast<double>(a.pins[0].position[0]), static_cast<double>(a.pins[0].position[1]), a.strokes[0].kind.c_str(),
                static_cast<double>(a.strokes[0].min_pt[0]), static_cast<double>(a.strokes[0].min_pt[1]), static_cast<double>(a.strokes[0].max_pt[0]), static_cast<double>(a.strokes[0].max_pt[1]));
    JAGE_CHECK(a.pins[0].number == 1 && std::abs(a.pins[0].position[0] - 0.3f) < 0.01f && std::abs(a.pins[0].position[1] - 0.5f) < 0.01f);
    JAGE_CHECK(jage::core::json::write(ann::to_json(a)).contains("review rectangle"));
    JAGE_CHECK(a.strokes[0].kind == "rect" && std::abs(a.strokes[0].min_pt[0] - 0.5f) < 0.01f && std::abs(a.strokes[0].max_pt[0] - 0.7f) < 0.01f);
}

JAGE_TEST(annotate, a_pin_shows_its_number_and_keeps_its_note) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-note", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "NoteProj", error));
    MarkBench b(tmp.path());
    b.key(p::Key::F9);
    b.frames(2);
    b.pin(0.25f, 0.3f);
    b.type("too dark 1");
    b.pin(0.75f, 0.3f);
    b.type("stands in the wall");
    const MarkBench::Picture shown = b.picture("pins-with-notes.png");
    const jage::ui::Rect c = b.canvas();
    const auto white = [&](float u, float v) {
        std::size_t n = 0;
        for (float y = -6; y <= 6; ++y) for (float x = -6; x <= 6; ++x) { const auto px = shown.at(c.x + u * c.width + x, c.y + v * c.height + y); if (px[0] > 220 && px[1] > 220 && px[2] > 220) ++n; }
        return n;
    };
    std::printf("    white pixels of the numbers: %zu and %zu\n", white(0.25f, 0.3f), white(0.75f, 0.3f));
    JAGE_CHECK(white(0.25f, 0.3f) >= 4 && white(0.75f, 0.3f) > white(0.25f, 0.3f));
    const ann::Annotation a = b.save_and_read();
    JAGE_CHECK(a.pins.size() == 2);
    if (a.pins.size() == 2) JAGE_CHECK(a.pins[0].note == "too dark 1" && a.pins[1].note == "stands in the wall");
}

JAGE_TEST(annotate, a_save_says_so_and_a_failed_one_keeps_the_marks) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-says", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "SaysProj", error));
    MarkBench b(tmp.path());
    const auto text = [&](const char* name) { const jage::ui::Element* e = b.find(name); return e != nullptr ? e->text() : std::string(); };
    // a file where the inbox belongs
    const std::string inbox = p::join(ann::project_root(tmp.path()), "inbox");
    JAGE_CHECK(p::create_directories(p::parent_path(inbox)) && p::write_text(inbox, "in the way"));
    b.key(p::Key::F9);
    b.frames(2);
    b.pin(0.5f, 0.5f);
    JAGE_CHECK(b.click("vp-ann-save"));
    b.frames(1);
    std::printf("    failure in the bar: %s\n", text("vp-ann-error").c_str());
    JAGE_CHECK(b.on() && text("vp-ann-error").find("Not saved") != std::string::npos);
    (void)b.picture("save-failed.png");
    JAGE_CHECK(p::remove_file(inbox));
    const ann::Annotation a = b.save_and_read();
    JAGE_CHECK(a.pins.size() == 1);
    const ed::ConsoleEntry* said = b.s->last_said();
    std::printf("    status line: %s; bar: %s\n", said != nullptr ? said->message.c_str() : "nothing", text("vp-ann-notice").c_str());
    JAGE_CHECK(said != nullptr && said->message.find(a.id) != std::string::npos && !b.on() && text("vp-ann-notice").find(a.id) != std::string::npos);
    (void)b.picture("saved.png");
    JAGE_CHECK(b.click("vp-ann-show"));
    b.frames(2);
    const jage::ui::Element* row = b.find("ann-row-" + a.id);
    JAGE_CHECK(row != nullptr && row->has_class("jage-row--selected"));
}

JAGE_TEST(annotate, the_active_tool_and_the_mode_stay_plain_under_the_pointer) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-plain", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "PlainProj", error));
    MarkBench b(tmp.path());
    (void)b.picture("bar-off.png");
    b.key(p::Key::F9);
    b.frames(2);
    for (const char* tool : {"vp-ann-pin", "vp-ann-freehand"}) {
        JAGE_CHECK(b.click(tool));
        for (const bool under : {true, false}) {
            if (!under) b.over(p::EventType::MouseMove, 0.5f, 0.5f);
            b.frames(30);  // the button's colours take a moment
            const MarkBench::Picture shown = b.picture((std::string(tool) + (under ? "-under-pointer.png" : "-pointer-away.png")).c_str());
            const jage::ui::Rect r = b.find(tool)->box().world;
            const std::array<int, 3> fill = shown.at(r.x + r.width - 4, r.y + r.height / 2);
            const jage::ui::Rect c = b.canvas();
            const std::array<int, 3> frame = shown.at(c.x + c.width / 2, c.y);
            std::printf("    %s, pointer %s: button (%d %d %d), frame of the view (%d %d %d)\n", tool, under ? "over it" : "away", fill[0], fill[1], fill[2], frame[0], frame[1], frame[2]);
            JAGE_CHECK(near_color(fill, 0x4d, 0x9f, 0xff) && near_color(frame, 0x4d, 0x9f, 0xff));
        }
    }
}

JAGE_TEST(annotate, the_pointer_shows_the_tool) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-cursor", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "CursorProj", error));
    MarkBench b(tmp.path());
    b.key(p::Key::F9);
    b.frames(2);
    std::set<int> shapes;
    for (const char* tool : {"vp-ann-pin", "vp-ann-arrow", "vp-ann-freehand"}) {
        JAGE_CHECK(b.click(tool));
        JAGE_CHECK(b.doc().cursor_shape() == p::CursorShape::Arrow || b.doc().cursor_shape() == p::CursorShape::Hand);
        b.over(p::EventType::MouseMove, 0.5f, 0.5f);
        b.over(p::EventType::MouseMove, 0.52f, 0.5f);
        JAGE_CHECK(b.doc().cursor_shape() != p::CursorShape::Arrow);
        shapes.insert(static_cast<int>(b.doc().cursor_shape()));
    }
    std::printf("    %zu shapes for pin, arrow and freehand\n", shapes.size());
    JAGE_CHECK(shapes.size() == 3);
    b.key(p::Key::F9);
    b.over(p::EventType::MouseMove, 0.5f, 0.5f);
    JAGE_CHECK(b.doc().cursor_shape() == p::CursorShape::Arrow);
}

JAGE_TEST(annotate, a_pin_lands_where_it_was_clicked_after_the_view_changed_its_size) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("editor-ann-size", false);
    std::string error;
    JAGE_CHECK(create_simple_project(tmp.path(), "SizeProj", error));
    MarkBench b(tmp.path());
    const float corner[3] = {0.5f, 0.5f, 0.5f};
    // where the picture saved with an annotation shows the cube's corner, 0 to 1
    const auto in_picture = [&](std::uint32_t w, std::uint32_t h) {
        float x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(b.s->camera, static_cast<float>(w), static_cast<float>(h), corner, x, y, depth));
        return std::array<float, 2>{x / static_cast<float>(w), y / static_cast<float>(h)};
    };
    b.key(p::Key::F9);
    b.app->set_size(900, 860);
    b.frames(4);
    jage::ui::Rect c = b.canvas();
    std::array<float, 2> at = in_picture(static_cast<std::uint32_t>(c.width), static_cast<std::uint32_t>(c.height));
    b.pin(at[0], at[1]);
    // with a mark the picture stays and stands in the middle of a view of another shape
    b.app->set_size(1400, 700);
    b.frames(4);
    ann::Annotation a = b.save_and_read();
    const std::array<float, 2> want = in_picture(a.image.width, a.image.height);
    JAGE_CHECK(a.pins.size() == 1);
    if (a.pins.size() == 1) {
        std::printf("    pin at (%.4f, %.4f), the corner in the picture at (%.4f, %.4f)\n", static_cast<double>(a.pins[0].position[0]), static_cast<double>(a.pins[0].position[1]), static_cast<double>(want[0]), static_cast<double>(want[1]));
        JAGE_CHECK(std::abs(a.pins[0].position[0] - want[0]) < 0.004f && std::abs(a.pins[0].position[1] - want[1]) < 0.004f);
    }
}
